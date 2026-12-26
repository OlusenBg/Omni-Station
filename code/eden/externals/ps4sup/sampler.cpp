// SPDX-FileCopyrightText: Copyright 2026 DolphinPS4 (port/ps4_sampler.cpp), adapted for Eden
// SPDX-License-Identifier: GPL-2.0-or-later

// Sampling profiler for PS4 test builds.
//
// PS4 has no perf/Razor access for homebrew, so the app samples itself: a helper thread sends
// SIGPROF to each registered thread every millisecond, and the handler records the interrupted
// instruction pointer. Every 10 seconds the samples are aggregated and appended to
// /data/switch-emu/logs/samples.log: per thread, how much time went to JIT code (the recompiled guest),
// eboot code and system modules, then the busiest eboot addresses (ELF virtual addresses,
// symbolize with `llvm-symbolizer --obj=<elf> 0x...` against that version's eden-cli) and JIT
// addresses (16-byte buckets).
//
// Threads register themselves through Common::SetCurrentThreadName (every named Eden thread);
// sampling starts with ps4_sampler_start() (the start menu's Profiler option).

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/select.h>
#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>

extern "C" char __text_start[]; // defined by the OpenOrbis link.x at the start of .text
extern "C" void ps4_boot_trace(const char* stage);
extern "C" void ps4_sampler_register_thread(const char* name);
extern "C" int32_t sceKernelQueryMemoryProtection(void* address, void** start, void** end, uint32_t* prot);
extern "C" void* scePthreadSelf();
extern "C" int scePthreadGetprio(void* thread, int* priority);
// 0.4.0 watchdog guards (agent R): the GPU's progress (Mesa's PS4 winsys), free direct memory
// (stub.cpp), the pad (read directly: the main loop may be the thing that is stuck), and the
// crash-safe way back to the launcher (ps4_menu.cpp: system calls only).
extern "C" __attribute__((weak)) void ac_ps4_get_stats(uint64_t* submitted, uint64_t* completed, uint64_t* bo_bytes,
                                                       uint64_t* bo_count);
extern "C" unsigned long long ps4_direct_memory_free();
extern "C" int32_t sceUserServiceGetInitialUser(int32_t* user);
extern "C" int32_t scePadGetHandle(int32_t user, int32_t type, int32_t index);
extern "C" int32_t scePadReadState(int32_t handle, void* data);
extern "C" void ps4_menu_after_crash();
extern "C" int32_t sceKernelAvailableFlexibleMemorySize(size_t* size);
// 1.1.0 (agent AG) frame profile (logs/frametime.log, see FrameProfile below). All weak: a missing
// piece leaves its field out (or -1) instead of breaking the link.
// sceKernelGetCurrentCpu is a libkernel export the OpenOrbis link stubs may lack: looked up at run
// time (as Mesa's winsys does for such exports), null if not found.
extern "C" int sceKernelGetModuleList(int* handles, size_t num, size_t* actual);
extern "C" int sceKernelDlsym(int handle, const char* symbol, void** address);
using GetCurrentCpuFn = int32_t (*)();
static GetCurrentCpuFn g_get_current_cpu = nullptr; // (set by the sampler thread before its first signal)
extern "C" __attribute__((weak)) void ac_ps4_get_gpu_busy(uint64_t* busy_ticks, uint64_t* span_ticks); // Mesa winsys
extern "C" __attribute__((weak)) unsigned long long ps4_gpu_wait_us();                                 // vk_swapchain.cpp
extern "C" __attribute__((weak)) void ps4_profile_jit_counters(unsigned long long* out, int n);         // stub.cpp
extern "C" __attribute__((weak)) void ps4_svc_counts(unsigned long long* all, unsigned long long* ipc); // kernel/svc.cpp
extern "C" __attribute__((weak)) const char* ps4_running_version();                                     // ps4_dev.cpp
extern "C" __attribute__((weak)) const char* ps4_menu_game_path();                                      // ps4_menu.cpp
extern "C" int scePthreadGetaffinity(void* thread, unsigned long long* mask);
extern "C" int sceKernelUsleep(unsigned int microseconds);
extern "C" int usleep(unsigned microseconds); // (musl hides it without _GNU_SOURCE / _BSD_SOURCE)
extern "C" int sceKernelWaitEqueue(void* queue, void* events, int count, int* out, void* timeout);

namespace {

constexpr int kSigProf = 27; // FreeBSD value
constexpr int kSaSiginfo = 0x40, kSaRestart = 0x0002;
constexpr int kMcontextOffset = 0x40; // measured on hardware (see crashlog.cpp)
constexpr int kRipIndex = 20;
constexpr int kRbpIndex = 9; // FreeBSD mcontext: onstack, rdi rsi rdx rcx r8 r9 rax rbx rbp (9) ... rip (20) ... rsp (23)
constexpr uint64_t kSystemLibs = 0x800000000ULL, kSysTag = 1ULL << 62, kJitTag = 1ULL << 63;
constexpr uint64_t kCallerTag = 1ULL << 61; // a system-library sample, recorded as its eboot caller
constexpr uintptr_t kTextWindow = 0x4000000;
constexpr int kMaxThreads = 32;
constexpr int kMaxSamples = 16384; // per thread and window (10 s at 1 kHz fits)

// 0.3.0: for system-library samples (locks, waits, syscalls) the call chain above the eboot
// caller, by walking the frame-pointer chain (the eboot and Mesa are built with frame pointers):
// "mtx_lock" or "condition_variable::wait" alone doesn't say which lock or wait it was.
// Every kChainEvery-th sys sample, up to kMaxChains per window; reported as "chain" lines.
// Opt-out: /data/switch-emu/profile-no-chains.
constexpr int kChainDepth = 10;
constexpr int kMaxChains = 2048;
constexpr int kChainEvery = 2;
struct Chain {
    uint32_t pc[kChainDepth]; // eboot offsets, [0] = the verified PLT caller; 0 = unused
};
bool g_chains_on = false;

// 0.5.0 (agent U): guest-PC attribution of JIT samples (research/guest-functions-0.5.0.md). With the
// profile flag (and no profile-no-guest), dynarmic puts a 16-byte marker - kGuestMarkerMagic and the
// guest PC - right before every A64 block's entry point (dynarmic common/ps4_codegen_flags.h) and
// registers its code caches and JitStates here. The handler walks back from a JIT sample to the
// nearest marker, which names the guest block even after the ring cache reused the code, and reads
// the guest LR (X30) from the JitState in r15 (as of the block's last write-back: exact for leaf
// functions such as memcpy, which never write X30). Reports map guest PCs to guest functions
// through a resolver that Eden registers (core/arm/dynarmic/arm_dynarmic_64.cpp: module symbols and
// BL targets) and print "gfn" lines per game core.
constexpr uint64_t kGuestMarkerMagic = 0x4350473453500EEBull; // EB 0E 'P' 'S' '4' 'G' 'P' 'C' (= jmp +14)
constexpr uintptr_t kMaxBlockScan = 64u << 10;
constexpr int kMaxJitRegions = 16, kMaxJitStates = 16;
constexpr int kR15Index = 15; // FreeBSD mcontext: ... r14 (14), r15 (15)
struct JitRegion {
    std::atomic<uintptr_t> begin{0}, end{0};
};
JitRegion g_jit_regions[kMaxJitRegions];
std::atomic<uintptr_t> g_jit_states[kMaxJitStates];
std::atomic<unsigned> g_jit_lr_offset{0};
std::atomic<bool> g_guest_on{false};
pthread_mutex_t g_guest_mutex = PTHREAD_MUTEX_INITIALIZER; // registration and the resolver

// 1.1.0 (agent AG): the kinds of samples of the frame profile (see sysCat below).
enum FrameCat { kCatJit, kCatDisp, kCatEden, kCatLock, kCatWait, kCatGpuWait, kCatSys, kCatCount };
constexpr const char* kCatNames[kCatCount] = {"jit", "disp", "eden", "lock", "wait", "gpuwait", "sys"};
constexpr int kMaxCpus = 8;

struct ThreadSamples {
    std::atomic<pthread_t> thread{};
    // 1.1.0 (agent AI): threads that exit (Host1x) unregister (ps4_sampler_unregister_thread).
    // kSlotLive -> kSlotDying (unregister started; the thread still runs) -> kSlotDead (it is gone
    // or about to be: never signalled, never matched) -> kSlotClaimed -> kSlotLive (a new thread of
    // the same name reuses it). `signallers` counts senders between their state check and their
    // pthread_kill: unregister waits for it to reach 0, so no signal goes to an exited thread.
    std::atomic<int> state{0};
    std::atomic<int> signallers{0};
    char name[32]{};
    uint64_t samples[kMaxSamples];
    std::atomic<int> count{0};
    // The thread's own CPU clock, read in the handler (only the thread itself can): the CPU time
    // actually used per window, which tells working from waiting (both show up as "sys").
    std::atomic<uint64_t> cpu_ns{0};
    uint64_t cpu_ns_reported = 0;
    // An address on the thread's stack when it registered: everything up to it is mapped, so the
    // handler's stack scan stays below it.
    std::atomic<uintptr_t> stack_hint{0};
    // 0.1.9: the memory mapping the last off-stack rsp was in (guest threads run on Common::Fiber
    // stacks, heap memory, not below stack_hint). Only the thread's own handler uses these.
    uintptr_t map_start = 0, map_end = 0;
    // 0.3.0: call chains of system-library samples (see walkChain); allocated by the sampler thread.
    std::atomic<struct Chain*> chains{nullptr};
    std::atomic<int> chain_count{0};
    int chain_tick = 0;
    // 0.4.0 (watchdog-starve): the thread's ScePthread, to change its priority from the watchdog.
    std::atomic<void*> sce_thread{nullptr};
    // 0.5.0: per sample (same index as samples[]): guest PC and guest LR of JIT samples, 0 otherwise.
    // Game cores only, allocated by the sampler thread once dynarmic registered a code cache.
    std::atomic<uint64_t*> guest{nullptr};
    // 1.1.0 (agent AG): running totals for frametime.log - samples per FrameCat, and for samples in
    // the app's own code (jit, disp, eden: the thread was running) the PS4 core it ran on. Only the
    // thread's own handler writes them (plain load + store, no locked add); the sampler thread keeps
    // the values it read last (the *_seen fields, its own).
    std::atomic<uint32_t> cat[kCatCount];
    std::atomic<uint32_t> on_cpu[kMaxCpus];
    uint32_t cat_seen[kCatCount] = {}, on_cpu_seen[kMaxCpus] = {}, place_seen[kMaxCpus] = {};
    uint32_t place_samples_seen = 0;
    uint64_t cpu_seen = 0;
};
constexpr clockid_t kThreadCpuClock = clockid_t(14); // FreeBSD CLOCK_THREAD_CPUTIME_ID

ThreadSamples g_threads[kMaxThreads];
std::atomic<int> g_thread_count{0};

enum : int { kSlotEmpty = 0, kSlotLive = 1, kSlotDying = 2, kSlotDead = 3, kSlotClaimed = 4 };

// 1.1.0: the slot belongs to the calling thread `self` (live, or dying: unregister still running).
inline bool slotIsSelf(const ThreadSamples& t, pthread_t self) {
    const int st = t.state.load(std::memory_order_acquire);
    return (st == kSlotLive || st == kSlotDying) && t.thread.load(std::memory_order_relaxed) == self;
}

// 1.1.0: pthread_kill a registered thread only while its slot is live. The increment and the state
// load (seq_cst) pair with unregister's state store and signallers load (seq_cst): either the sender
// sees the slot dying and sends nothing, or unregister sees the sender and waits for it.
bool signalSlot(int i, int sig) {
    ThreadSamples& t = g_threads[i];
    t.signallers.fetch_add(1, std::memory_order_seq_cst);
    bool sent = false;
    if (t.state.load(std::memory_order_seq_cst) == kSlotLive) {
        pthread_kill(t.thread.load(std::memory_order_relaxed), sig);
        sent = true;
    }
    t.signallers.fetch_sub(1, std::memory_order_seq_cst);
    return sent;
}
std::atomic<bool> g_on{false};

// 0.1.9-dev3: callers of system-library samples are verified. The old rule (the first stack word
// that points into .text) mostly picked stale values: on the guest cores' fiber stacks it named
// a Mesa function in mid-instruction (vtn_cast_pointer) for every idle sample. Now a word only
// counts if it is the return address of a direct call to a PLT stub (E8 rel32 -> FF 25 jmp
// [rip+x]), i.e. the eboot code that entered the system library. That needs the eboot's code to
// be readable: g_text_end is the end of the readable mapping(s) from __text_start (0 = not
// readable, use the old rule).
constexpr int kCallerScanWords = 192;
uintptr_t g_text_end = 0;

bool isPltReturn(uint64_t r, uintptr_t text, uint64_t* plt = nullptr) {
    if (r < text + 5 || r > g_text_end)
        return false;
    const auto* p = reinterpret_cast<const uint8_t*>(r);
    if (p[-5] != 0xE8)
        return false;
    int32_t rel;
    memcpy(&rel, p - 4, sizeof(rel));
    const uint64_t target = r + uint64_t(int64_t(rel));
    if (target < text || target + 6 > g_text_end)
        return false;
    const auto* t = reinterpret_cast<const uint8_t*>(target);
    if (plt)
        *plt = target;
    return t[0] == 0xFF && t[1] == 0x25;
}

// --- 1.1.0 (agent AG) frame profile: what each sample was, counted per thread -------------------
// The handler sorts every sample into one of these; the sampler thread turns the counts into the
// once-a-second lines of logs/frametime.log (FrameProfile below).
//   jit      recompiled guest code (dynarmic's code caches, outside their preludes)
//   disp     a code cache's prelude: dynarmic's dispatcher (run code, block lookup return, exits)
//            and its memory/terminal thunks
//   eden     the app's own code (dynarmic's C++, HLE services, kernel emulation, GPU emulation...)
//   lock     in pthread_mutex_lock / rwlock (waiting for a lock, or taking it)
//   wait     in a condition variable, semaphore, barrier, sleep, yield, poll/select (thread sync)
//   gpuwait  in sceKernelWaitEqueue (Mesa's PS4 winsys waits for the GPU's end-of-pipe events there)
//   sys      any other system library time (other syscalls, signal delivery, libc)

// The preludes of dynarmic's code caches (BlockOfCode::PreludeComplete: [buffer start, first block)).
struct PreludeRange {
    std::atomic<uintptr_t> begin{0}, end{0};
};
PreludeRange g_preludes[16];

// System-library functions by kind (filled by the sampler thread before the first signal): the
// address a sample's verified PLT call goes to - the PLT stub, or the address in its GOT slot -
// against what the program itself sees as the function's address.
struct WaitFn {
    uintptr_t address;
    FrameCat cat;
};
WaitFn g_wait_fns[32];
int g_wait_fn_count = 0;

FrameCat sysCat(uint64_t plt) {
    if (plt == 0 || g_wait_fn_count == 0)
        return kCatSys;
    int32_t disp;
    memcpy(&disp, reinterpret_cast<const uint8_t*>(plt) + 2, sizeof(disp));
    const uint64_t slot = plt + 6 + uint64_t(int64_t(disp));
    uint64_t got = 0;
    // The GOT is in the eboot's data, inside the readable mappings from __text_start (g_text_end).
    if (slot >= reinterpret_cast<uintptr_t>(__text_start) && slot + 8 <= g_text_end && (slot & 7) == 0)
        got = *reinterpret_cast<const uint64_t*>(slot);
    for (int i = 0; i < g_wait_fn_count; i++)
        if (g_wait_fns[i].address == plt || (got != 0 && g_wait_fns[i].address == got))
            return g_wait_fns[i].cat;
    return kCatSys;
}

bool inPrelude(uint64_t rip) {
    for (const PreludeRange& p : g_preludes) {
        const uintptr_t b = p.begin.load(std::memory_order_acquire);
        if (b != 0 && rip >= b && rip < p.end.load(std::memory_order_relaxed))
            return true;
    }
    return false;
}

// Is r a return address in the eboot, i.e. right after a call instruction?
bool isCallReturn(uint64_t r, uintptr_t text) {
    if (r < text + 6 || r >= g_text_end)
        return false;
    const auto* p = reinterpret_cast<const uint8_t*>(r);
    if (p[-5] == 0xE8) { // call rel32 (into the eboot, including its PLT)
        int32_t rel;
        memcpy(&rel, p - 4, sizeof(rel));
        const uint64_t target = r + uint64_t(int64_t(rel));
        return target >= text && target < g_text_end;
    }
    if (p[-2] == 0xFF && (p[-1] & 0xF8) == 0xD0) // call reg
        return true;
    if (p[-3] == 0xFF && (p[-2] & 0xF8) == 0x50 && p[-2] != 0x54) // call [reg+disp8]
        return true;
    if (p[-6] == 0xFF && (p[-5] == 0x15 || ((p[-5] & 0xF8) == 0x90 && p[-5] != 0x94))) // call [rip/reg+disp32]
        return true;
    return false;
}

// Follows saved-rbp links from frame `fp` within [lo, hi), collecting eboot return addresses.
int walkFrames(uint64_t fp, uint64_t lo, uint64_t hi, uintptr_t text, uint32_t* out, int max) {
    int k = 0;
    for (int guard = 0; guard < 48 && k < max; guard++) {
        if (fp < lo || fp + 16 > hi || (fp & 7) != 0)
            break;
        const auto* f = reinterpret_cast<const uint64_t*>(fp);
        const uint64_t next = f[0], ret = f[1];
        if (ret >= text && ret < g_text_end)
            out[k++] = uint32_t(ret - text);
        else if (k > 0)
            break; // back in a system library (a callback) or at the thread's entry
        if (next <= fp)
            break;
        fp = next;
    }
    return k;
}

// Chain of a sys sample whose verified eboot caller is the word at stack[w] (w < 0: none found).
// `words` = how far the caller scan looked; `hi` = the end of the stack (frames can be further up).
void walkChain(ThreadSamples& t, const uint64_t* regs, const uint64_t* stack, int w, int words, uint64_t hi) {
    Chain* const chains = t.chains.load(std::memory_order_acquire);
    if (!chains || ++t.chain_tick % kChainEvery != 0)
        return;
    const int c = t.chain_count.load(std::memory_order_relaxed);
    if (c >= kMaxChains)
        return;
    const uintptr_t text = reinterpret_cast<uintptr_t>(__text_start);
    const uint64_t lo = reinterpret_cast<uint64_t>(stack);
    Chain& out = chains[c];
    memset(&out, 0, sizeof(out));
    int k = 0;
    if (w >= 0)
        out.pc[k++] = uint32_t(stack[w] - text);
    // 1) rbp as the system library left it: a frame of its own (chained to the eboot's) or still
    //    the eboot caller's frame.
    uint32_t tmp[kChainDepth + 2];
    const int got = walkFrames(regs[kRbpIndex], lo, hi, text, tmp, kChainDepth + 2);
    int from = -1;
    if (got > 0) {
        if (w < 0)
            from = 0;
        else
            for (int i = 0; i < got && from < 0; i++)
                if (tmp[i] == out.pc[0])
                    from = i + 1;
    }
    if (from >= 0) {
        for (int i = from; i < got && k < kChainDepth; i++)
            out.pc[k++] = tmp[i];
    } else if (w >= 0) {
        // 2) rbp unusable: the first frame record above the caller's return address (a saved rbp
        //    pointing further up the stack, followed by a return address).
        for (int i = w + 1; i + 1 < words && i < w + 64; i++) {
            const uint64_t saved = stack[i];
            const uint64_t at = lo + uint64_t(i) * 8;
            if (saved > at && saved < hi && (saved & 7) == 0 && isCallReturn(stack[i + 1], text)) {
                k += walkFrames(at, lo, hi, text, out.pc + k, kChainDepth - k);
                break;
            }
        }
    }
    if (k > 0)
        t.chain_count.store(c + 1, std::memory_order_release);
}

// The guest PC of the block that JIT address `rip` is in (0: not in a registered cache or no marker
// within kMaxBlockScan), and the guest LR from the JitState in r15 (0: r15 is not a registered one).
// Async-signal-safe: plain loads from registered, mapped, readable memory.
void guestOf(uint64_t rip, uint64_t r15, uint64_t* pc, uint64_t* lr) {
    *pc = 0;
    *lr = 0;
    for (int r = 0; r < kMaxJitRegions; r++) {
        const uintptr_t b = g_jit_regions[r].begin.load(std::memory_order_acquire);
        const uintptr_t e = g_jit_regions[r].end.load(std::memory_order_relaxed);
        if (b == 0 || rip < b || rip >= e)
            continue;
        const uintptr_t lo = rip - b > kMaxBlockScan ? rip - kMaxBlockScan : b;
        for (uintptr_t a = rip & ~uintptr_t(15); a >= lo && a + 16 <= e; a -= 16) {
            if (*reinterpret_cast<const uint64_t*>(a) == kGuestMarkerMagic) {
                *pc = reinterpret_cast<const uint64_t*>(a)[1];
                break;
            }
        }
        break;
    }
    if (*pc == 0 || r15 == 0)
        return;
    for (int i = 0; i < kMaxJitStates; i++)
        if (g_jit_states[i].load(std::memory_order_relaxed) == r15) {
            *lr = *reinterpret_cast<const uint64_t*>(r15 + g_jit_lr_offset.load(std::memory_order_relaxed));
            return;
        }
}

void profHandler(int, siginfo_t*, void* context) {
    const pthread_t self = pthread_self();
    const int threads = g_thread_count.load(std::memory_order_acquire);
    for (int i = 0; i < threads; i++) {
        ThreadSamples& t = g_threads[i];
        if (!slotIsSelf(t, self))
            continue;
        timespec cpu;
        if (clock_gettime(kThreadCpuClock, &cpu) == 0)
            t.cpu_ns.store(uint64_t(cpu.tv_sec) * 1000000000ull + uint64_t(cpu.tv_nsec), std::memory_order_relaxed);
        const auto* regs = reinterpret_cast<const uint64_t*>(static_cast<char*>(context) + kMcontextOffset);
        const int n = t.count.load(std::memory_order_relaxed);
        // 1.1.0: the sample's FrameCat (sys samples: decided by the PLT call found below).
        FrameCat cat = kCatSys;
        {
            const uint64_t rip = regs[kRipIndex];
            const uintptr_t text = reinterpret_cast<uintptr_t>(__text_start);
            if (rip >= kSystemLibs && rip < 2 * kSystemLibs)
                cat = kCatSys;
            else if (rip >= text && rip < text + kTextWindow)
                cat = kCatEden;
            else
                cat = inPrelude(rip) ? kCatDisp : kCatJit;
            if (cat != kCatSys && g_get_current_cpu) {
                const int32_t cpu = g_get_current_cpu();
                if (cpu >= 0 && cpu < kMaxCpus)
                    t.on_cpu[cpu].store(t.on_cpu[cpu].load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
            }
        }
        if (n >= kMaxSamples && cat == kCatSys && g_text_end) {
            // The window is full (no address recorded): still find the kind of system call.
            const uint64_t rsp = regs[kRipIndex + 3];
            const uintptr_t limit = t.stack_hint.load(std::memory_order_relaxed);
            if (rsp != 0 && rsp <= limit && limit - rsp < (16u << 20)) {
                const auto* stack = reinterpret_cast<const uint64_t*>(rsp);
                const int words = int(std::min<uint64_t>(kCallerScanWords, (limit - rsp) / 8));
                const uintptr_t text = reinterpret_cast<uintptr_t>(__text_start);
                for (int w = 0; w < words; w++) {
                    uint64_t plt = 0;
                    if (isPltReturn(stack[w], text, &plt)) {
                        cat = sysCat(plt);
                        break;
                    }
                }
            }
        }
        if (n < kMaxSamples) {
            uint64_t sample = regs[kRipIndex];
            if (sample >= kSystemLibs && sample < 2 * kSystemLibs) {
                // In a system library (a syscall, a lock...): record who called it - the first eboot
                // address in the top of the stack - so the report can say what the time was for.
                const uintptr_t text = reinterpret_cast<uintptr_t>(__text_start);
                const uint64_t rsp = regs[kRipIndex + 3];
                const auto* stack = reinterpret_cast<const uint64_t*>(rsp);
                const uintptr_t limit = t.stack_hint.load(std::memory_order_relaxed);
                const int max_words = g_text_end ? kCallerScanWords : 48;
                // On the thread's own stack (just below where it registered), or else a fiber stack.
                const bool own = rsp != 0 && rsp <= limit && limit - rsp < (16u << 20);
                int words = own ? int(std::min<uint64_t>(max_words, (limit - rsp) / 8)) : 0;
                if (!own && rsp != 0) {
                    // Not on the thread's own stack: a fiber stack (the emulated CPU cores' guest
                    // threads). Scan up to the end of rsp's mapping; the mapping is cached, so the
                    // kernel is only asked when rsp moves to another one.
                    if (rsp < t.map_start || rsp >= t.map_end) {
                        void* map_start = nullptr;
                        void* map_end = nullptr;
                        uint32_t prot = 0;
                        if (sceKernelQueryMemoryProtection(reinterpret_cast<void*>(rsp), &map_start, &map_end, &prot) == 0 &&
                            (prot & 1) != 0) { // readable
                            t.map_start = reinterpret_cast<uintptr_t>(map_start);
                            t.map_end = reinterpret_cast<uintptr_t>(map_end);
                        } else {
                            t.map_start = t.map_end = 0;
                        }
                    }
                    if (rsp >= t.map_start && rsp + 8 <= t.map_end)
                        words = int(std::min<uint64_t>(max_words, (t.map_end - rsp) / 8));
                }
                if (g_text_end) {
                    int found = -1;
                    for (int w = 0; w < words; w++) {
                        uint64_t plt = 0;
                        if (isPltReturn(stack[w], text, &plt)) {
                            sample = stack[w] | kCallerTag;
                            found = w;
                            cat = sysCat(plt);
                            break;
                        }
                    }
                    if (g_chains_on && words > 0)
                        walkChain(t, regs, stack, found, words, own ? limit : t.map_end);
                } else {
                    for (int w = 0; w < words; w++)
                        if (stack[w] >= text && stack[w] < text + kTextWindow) {
                            sample = stack[w] | kCallerTag;
                            break;
                        }
                }
            }
            if (uint64_t* const guest = t.guest.load(std::memory_order_acquire)) {
                const uint64_t rip = regs[kRipIndex];
                const uintptr_t text = reinterpret_cast<uintptr_t>(__text_start);
                uint64_t gpc = 0, glr = 0;
                if (!(rip >= text && rip < text + kTextWindow) && !(rip >= kSystemLibs && rip < 2 * kSystemLibs))
                    guestOf(rip, regs[kR15Index], &gpc, &glr);
                guest[2 * n] = gpc;
                guest[2 * n + 1] = glr;
            }
            t.samples[n] = sample;
            t.count.store(n + 1, std::memory_order_release);
        }
        t.cat[cat].store(t.cat[cat].load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        return;
    }
}

void writeLine(int fd, const char* text) {
    size_t length = strlen(text);
    while (length > 0) {
        const ssize_t written = write(fd, text, length);
        if (written <= 0)
            return;
        text += written;
        length -= size_t(written);
    }
}

// 0.5.0: the window's JIT samples by guest function ("gfn" lines; see g_guest_on above).
// Share = of all the window's samples, as the "jit" share in the "==" line.
// "<- caller N%": the function the guest LR points into for the largest part of those samples.
struct GuestFnInfo { // must match core/arm/dynarmic/arm_dynarmic_64.cpp (PS4GuestProfile)
    uint64_t func;   // guest address of the function start (or of the block, outside known modules)
    uint32_t size;   // bytes to the next known function start (0: unknown)
    uint32_t hash;   // FNV-1a of the function's first 64 bytes (0: unknown)
};
using GuestResolveFn = int (*)(uint64_t pc, GuestFnInfo* out, char* name, int name_len);
GuestResolveFn g_resolver = nullptr; // under g_guest_mutex

void reportGuest(int fd, const uint64_t* g, int n) {
    struct GS {
        uint64_t func, caller;
    };
    static GS gs[kMaxSamples];
    int with = 0;
    pthread_mutex_lock(&g_guest_mutex);
    const GuestResolveFn resolve = g_resolver;
    for (int i = 0; i < n; i++) {
        if (g[2 * i] == 0)
            continue;
        GuestFnInfo fi{};
        uint64_t func = g[2 * i], caller = 0;
        if (resolve && resolve(func, &fi, nullptr, 0) >= 0)
            func = fi.func;
        if (g[2 * i + 1] != 0) {
            caller = g[2 * i + 1];
            if (resolve && resolve(caller, &fi, nullptr, 0) >= 0)
                caller = fi.func;
        }
        gs[with++] = {func, caller};
    }
    std::sort(gs, gs + with, [](const GS& a, const GS& b) { return a.func != b.func ? a.func < b.func : a.caller < b.caller; });
    struct Fn {
        uint64_t func, caller;
        int count, caller_count;
    };
    static Fn fns[kMaxSamples];
    int fn_count = 0;
    for (int i = 0; i < with;) {
        int j = i;
        Fn f{gs[i].func, 0, 0, 0};
        while (j < with && gs[j].func == gs[i].func) {
            int k = j;
            while (k < with && gs[k].func == gs[i].func && gs[k].caller == gs[j].caller)
                k++;
            if (gs[j].caller != 0 && k - j > f.caller_count) {
                f.caller = gs[j].caller;
                f.caller_count = k - j;
            }
            j = k;
        }
        f.count = j - i;
        fns[fn_count++] = f;
        i = j;
    }
    std::sort(fns, fns + fn_count, [](const Fn& a, const Fn& b) { return a.count > b.count; });
    int top[4] = {0, 0, 0, 0}; // top 1, 10, 50, 200
    for (int i = 0; i < fn_count; i++) {
        if (i < 1) top[0] += fns[i].count;
        if (i < 10) top[1] += fns[i].count;
        if (i < 50) top[2] += fns[i].count;
        if (i < 200) top[3] += fns[i].count;
    }
    char line[512];
    const double w = with ? 100.0 / with : 0;
    snprintf(line, sizeof(line),
             "  guest: %d samples with a guest pc (%.0f%% of the window), %d functions%s; top1 %.1f%%, top10 %.1f%%, "
             "top50 %.1f%%, top200 %.1f%% of them\n",
             with, 100.0 * with / n, fn_count, resolve ? "" : " (blocks: no resolver)", w * top[0], w * top[1], w * top[2],
             w * top[3]);
    writeLine(fd, line);
    for (int i = 0; i < fn_count && i < 150 && fns[i].count >= 2; i++) {
        GuestFnInfo fi{};
        char name[160] = "?", caller[160] = "-";
        if (!resolve || resolve(fns[i].func, &fi, name, sizeof(name)) < 0)
            fi = {fns[i].func, 0, 0};
        if (fns[i].caller != 0 && resolve) {
            GuestFnInfo ci{};
            if (resolve(fns[i].caller, &ci, caller, sizeof(caller)) < 0)
                snprintf(caller, sizeof(caller), "0x%llx", static_cast<unsigned long long>(fns[i].caller));
        }
        snprintf(line, sizeof(line), "  gfn %5.2f%% 0x%llx %s size %u h %08x <- %s %.0f%%\n", 100.0 * fns[i].count / n,
                 static_cast<unsigned long long>(fns[i].func), name, fi.size, fi.hash, caller,
                 100.0 * fns[i].caller_count / fns[i].count);
        writeLine(fd, line);
    }
    pthread_mutex_unlock(&g_guest_mutex);
}

// Aggregates one thread's window: classifies, sorts and prints the busiest entries.
void report(int fd, ThreadSamples& t, double window_start, double window_seconds) {
    static uint64_t s[kMaxSamples];
    const int n = std::min(t.count.load(std::memory_order_acquire), kMaxSamples);
    memcpy(s, t.samples, sizeof(uint64_t) * size_t(n));
    static uint64_t g[2 * kMaxSamples];
    uint64_t* const guest = t.guest.load(std::memory_order_acquire);
    if (guest)
        memcpy(g, guest, 2 * sizeof(uint64_t) * size_t(n));
    t.count.store(0, std::memory_order_release);
    const uint64_t cpu = t.cpu_ns.load(std::memory_order_relaxed);
    const double cpu_share = window_seconds > 0 ? double(cpu - t.cpu_ns_reported) / 1e9 / window_seconds : 0;
    t.cpu_ns_reported = cpu;
    if (n < 10 || cpu_share < 0.02) { // idle threads: not worth a section
        t.chain_count.store(0, std::memory_order_release);
        return;
    }
    const uintptr_t text = reinterpret_cast<uintptr_t>(__text_start);
    int eboot = 0, sys = 0, jit = 0;
    for (int i = 0; i < n; i++) {
        if (s[i] & kCallerTag) {
            s[i] = ((s[i] & ~kCallerTag) - text) | kSysTag | kCallerTag; // exact return address
            sys++;
        } else if (s[i] >= text && s[i] < text + kTextWindow) {
            s[i] = (s[i] - text) & ~0xFULL;
            eboot++;
        } else if (s[i] >= kSystemLibs && s[i] < 2 * kSystemLibs) {
            s[i] = (s[i] & ~0xFFFULL) | kSysTag; // 4 KiB granularity is plenty for libkernel/libc
            sys++;
        } else {
            s[i] = (s[i] & ~0xFULL) | kJitTag;
            jit++;
        }
    }
    std::sort(s, s + n);
    struct Entry {
        uint64_t key;
        int count;
    };
    static Entry entries[kMaxSamples];
    int unique = 0;
    for (int i = 0; i < n;) {
        int j = i;
        while (j < n && s[j] == s[i])
            j++;
        entries[unique++] = {s[i], j - i};
        i = j;
    }
    std::sort(entries, entries + unique, [](const Entry& a, const Entry& b) { return a.count > b.count; });

    char line[256];
    snprintf(line, sizeof(line), "== %.0f s, %s: %d samples, CPU %.0f%% busy: jit %.0f%%, eden %.0f%%, sys %.0f%%\n",
             window_start, t.name, n, 100.0 * cpu_share, 100.0 * jit / n, 100.0 * eboot / n, 100.0 * sys / n);
    writeLine(fd, line);
    for (int i = 0; i < unique && i < 400 && entries[i].count >= 2; i++) {
        const uint64_t key = entries[i].key;
        const char* kind = (key & kJitTag) ? "jit" : (key & kCallerTag) ? "sys<-elf" : (key & kSysTag) ? "sys" : "elf";
        snprintf(line, sizeof(line), "  %5.1f%% %s 0x%llx\n", 100.0 * entries[i].count / n, kind,
                 static_cast<unsigned long long>(key & ~(kJitTag | kSysTag | kCallerTag)));
        writeLine(fd, line);
    }

    // 0.3.0: call chains of the sys samples, most frequent first ("chain <share> <eboot caller>
    // <its caller> ..."; share = of all the window's samples, so comparable with the lines above).
    if (Chain* const chains = t.chains.load(std::memory_order_acquire)) {
        static Chain c[kMaxChains];
        const int cn = std::min(t.chain_count.load(std::memory_order_acquire), kMaxChains);
        memcpy(c, chains, sizeof(Chain) * size_t(cn));
        t.chain_count.store(0, std::memory_order_release);
        const auto less = [](const Chain& a, const Chain& b) { return memcmp(a.pc, b.pc, sizeof(a.pc)) < 0; };
        std::sort(c, c + cn, less);
        struct ChainEntry {
            int index, count;
        };
        static ChainEntry ce[kMaxChains];
        int cu = 0;
        for (int i = 0; i < cn;) {
            int j = i;
            while (j < cn && memcmp(c[j].pc, c[i].pc, sizeof(c[i].pc)) == 0)
                j++;
            ce[cu++] = {i, j - i};
            i = j;
        }
        std::sort(ce, ce + cu, [](const ChainEntry& a, const ChainEntry& b) { return a.count > b.count; });
        for (int i = 0; i < cu && i < 150 && ce[i].count >= 2; i++) {
            int at = snprintf(line, sizeof(line), "  chain %5.1f%%", 100.0 * ce[i].count * kChainEvery / n);
            for (int d = 0; d < kChainDepth && c[ce[i].index].pc[d] && at + 12 < int(sizeof(line)); d++)
                at += snprintf(line + at, sizeof(line) - size_t(at), " 0x%x", c[ce[i].index].pc[d]);
            snprintf(line + at, sizeof(line) - size_t(at), "\n");
            writeLine(fd, line);
        }
    }

    if (guest)
        reportGuest(fd, g, n);

    // 0.1.9-dev3: the code of the guest cores' hottest JIT regions (256-byte buckets, 512 bytes
    // from 256 before each), for disassembly next to the profile (llvm-objdump -b binary -m i386:x86-64).
    if (strncmp(t.name, "CPUCore", 7) != 0)
        return;
    struct Region {
        uint64_t base;
        int count;
    };
    Region regions[64];
    int region_count = 0;
    for (int i = 0; i < unique; i++) {
        if (!(entries[i].key & kJitTag))
            continue;
        const uint64_t base = (entries[i].key & ~kJitTag) & ~0xFFULL;
        int r = 0;
        while (r < region_count && regions[r].base != base)
            r++;
        if (r == region_count) {
            if (region_count == 64)
                continue;
            regions[region_count++] = {base, 0};
        }
        regions[r].count += entries[i].count;
    }
    std::sort(regions, regions + region_count, [](const Region& a, const Region& b) { return a.count > b.count; });
    for (int r = 0; r < region_count && r < 3 && regions[r].count * 100 >= n; r++) {
        const uint64_t start = regions[r].base - 256;
        void* map_start = nullptr;
        void* map_end = nullptr;
        uint32_t prot = 0;
        if (sceKernelQueryMemoryProtection(reinterpret_cast<void*>(start), &map_start, &map_end, &prot) != 0 ||
            (prot & 1) == 0 || reinterpret_cast<uint64_t>(map_start) > start || reinterpret_cast<uint64_t>(map_end) < start + 512) {
            snprintf(line, sizeof(line), "  jitcode 0x%llx unreadable (prot %u)\n", static_cast<unsigned long long>(start), prot);
            writeLine(fd, line);
            continue;
        }
        static uint8_t bytes[512];
        memcpy(bytes, reinterpret_cast<const void*>(start), sizeof(bytes));
        for (int row = 0; row < 8; row++) {
            int at = snprintf(line, sizeof(line), "  jitcode 0x%llx %4.1f%% ", static_cast<unsigned long long>(start + row * 64),
                              100.0 * regions[r].count / n);
            for (int b = 0; b < 64 && at + 3 < int(sizeof(line)); b++)
                at += snprintf(line + at, sizeof(line) - size_t(at), "%02x", bytes[row * 64 + b]);
            snprintf(line + at, sizeof(line) - size_t(at), "\n");
            writeLine(fd, line);
        }
    }
}

double now() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return double(ts.tv_sec) + double(ts.tv_nsec) / 1e9;
}

// --- 1.1.0 (agent AG) frame profile: /data/switch-emu/logs/frametime.log ------------------------
// Written by the sampler thread once a second while the profiler runs (nothing otherwise): game
// frames and frame times (ps4_profile_frame, from PerfStats::EndGameFrame), where the threads' time
// went (the FrameCat counts above), CPU use per thread group (each thread's own CPU clock), JIT
// compile and fastmem fault cost (stub.cpp), supervisor calls (svc.cpp), how busy the PS4's GPU was
// (Mesa's winsys timestamps) and how long the presenter waited for it. Every 10 s, "place" lines:
// which PS4 core each busy thread ran on, its priority and affinity, and the load per core.
// Format: "key=value" words (tools/profile-report.py reads them); see docs/DEVELOPMENT.md.
constexpr int kFrameRing = 2048;
std::atomic<uint64_t> g_frame_ns[kFrameRing];
std::atomic<uint64_t> g_frame_head{0};

uint64_t monoNs() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
}

enum Group { kGCore, kGGpu, kGVk, kGShader, kGHle, kGProf, kGOther, kGroupCount };
constexpr const char* kGroupNames[kGroupCount] = {"core", "gputhr", "vk", "shader", "hle", "prof", "other"};

Group groupOf(const char* name) {
    if (strncmp(name, "CPUCore_", 8) == 0 || strcmp(name, "CPUThread") == 0)
        return kGCore;
    if (strcmp(name, "GPU") == 0)
        return kGGpu;
    if (strcmp(name, "VulkanWorker") == 0 || strcmp(name, "VulkanPresent") == 0 || strcmp(name, "GPUFencingThread") == 0)
        return kGVk;
    if (strncmp(name, "VkPipeline", 10) == 0 || strcmp(name, "TextureDecoder") == 0 || strncmp(name, "Shader", 6) == 0)
        return kGShader;
    if (strcmp(name, "sampler") == 0 || strcmp(name, "watchdog") == 0)
        return kGProf;
    if (strcmp(name, "main") == 0 || strcmp(name, "HostTiming") == 0 || strncmp(name, "SDL", 3) == 0)
        return kGOther;
    return kGHle; // the HLE service threads (nvservices, vi, audio, FS, bsdsocket, ...)
}

constexpr clockid_t kProcessCpuClock = clockid_t(15); // FreeBSD CLOCK_PROCESS_CPUTIME_ID

struct FrameProfile {
    int fd = -1;
    double last = 0, last_place = 0, start = 0;
    uint64_t frame_read = 0, last_frame_ns = 0;
    uint64_t sends = 0, sends_seen = 0, place_sends_seen = 0; // signal rounds (each reaches every thread)
    bool have_prev = false;
    uint64_t gpu_busy = 0, gpu_span = 0, gpu_span0 = 0;
    double gpu_wall0 = 0;
    bool gpu_clock_noted = false;
    unsigned long long jit[7] = {}, svc = 0, ipc = 0, gpu_wait = 0;
    uint64_t proc_cpu = 0;
};
FrameProfile g_fp;

void fpAdd(char* line, size_t cap, int& at, const char* fmt, ...) __attribute__((format(printf, 4, 5)));
void fpAdd(char* line, size_t cap, int& at, const char* fmt, ...) {
    if (at >= int(cap) - 1)
        return;
    va_list args;
    va_start(args, fmt);
    const int n = vsnprintf(line + at, cap - size_t(at), fmt, args);
    va_end(args);
    if (n > 0)
        at = std::min(at + n, int(cap) - 1);
}

void frameProfileStart() {
    FrameProfile& fp = g_fp;
    fp.fd = open("/data/switch-emu/logs/frametime.log", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fp.fd < 0)
        return;
    char line[512];
    snprintf(line, sizeof(line), "# Omni-Station frame profile: version %s, game %s\n",
             ps4_running_version && ps4_running_version()[0] ? ps4_running_version() : "?",
             ps4_menu_game_path ? ps4_menu_game_path() : "?");
    writeLine(fp.fd, line);
    writeLine(fp.fd, "# one 'sec' line a second; <group>_<kind> = share of one PS4 core (summed over the group's threads) "
                     "the samples put in that kind; <group>_busy = the threads' own CPU clocks; see docs/DEVELOPMENT.md\n");
    snprintf(line, sizeof(line), "# current-core reading %s, GPU timestamps %s, wait-function table %d entries\n",
             g_get_current_cpu ? "on" : "unavailable", ac_ps4_get_gpu_busy ? "on" : "unavailable", g_wait_fn_count);
    writeLine(fp.fd, line);
    fp.start = fp.last = fp.last_place = now();
}

void frameProfileTick() {
    FrameProfile& fp = g_fp;
    if (fp.fd < 0)
        return;
    const double t = now();
    const double wall = t - fp.last;
    if (wall < 1.0)
        return;
    fp.last = t;
    const bool first = !fp.have_prev;
    fp.have_prev = true;

    // Frames: this second's timestamps (the ring holds the last kFrameRing frames).
    static uint64_t ts[kFrameRing];
    static double ft[kFrameRing];
    const uint64_t head = g_frame_head.load(std::memory_order_acquire);
    if (head - fp.frame_read > uint64_t(kFrameRing))
        fp.frame_read = head - kFrameRing;
    int nf = 0;
    for (; fp.frame_read < head; fp.frame_read++) {
        const uint64_t v = g_frame_ns[fp.frame_read % kFrameRing].load(std::memory_order_relaxed);
        if (v != 0)
            ts[nf++] = v;
    }
    std::sort(ts, ts + nf);
    int nft = 0;
    uint64_t prev = fp.last_frame_ns;
    for (int i = 0; i < nf; i++) {
        if (prev != 0 && ts[i] > prev)
            ft[nft++] = double(ts[i] - prev) / 1e6;
        prev = ts[i];
    }
    const uint64_t since_last = fp.last_frame_ns ? monoNs() - (nf ? ts[nf - 1] : fp.last_frame_ns) : 0;
    if (nf)
        fp.last_frame_ns = ts[nf - 1];
    double ft_avg = 0, ft_p95 = 0, ft_max = 0;
    if (nft) {
        for (int i = 0; i < nft; i++)
            ft_avg += ft[i];
        ft_avg /= nft;
        std::sort(ft, ft + nft);
        ft_p95 = ft[std::max(0, int(0.95 * nft + 0.999) - 1)];
        ft_max = ft[nft - 1];
    }

    // Threads.
    const uint64_t sends = fp.sends - fp.sends_seen;
    fp.sends_seen = fp.sends;
    double busy[kGroupCount] = {}, cat[kGroupCount][kCatCount] = {}, preempt[kGroupCount] = {};
    double missed_core = 0, registered_busy = 0;
    int core_threads = 0;
    char cores[160];
    int cores_at = 0;
    cores[0] = 0;
    const int threads = g_thread_count.load(std::memory_order_acquire);
    for (int i = 0; i < threads; i++) {
        ThreadSamples& th = g_threads[i];
        const uint64_t cpu = th.cpu_ns.load(std::memory_order_relaxed);
        const double b = th.cpu_seen != 0 && cpu >= th.cpu_seen ? double(cpu - th.cpu_seen) / 1e9 / wall * 100.0 : 0.0;
        th.cpu_seen = cpu;
        uint32_t d[kCatCount];
        uint32_t total = 0;
        for (int c = 0; c < kCatCount; c++) {
            const uint32_t v = th.cat[c].load(std::memory_order_relaxed);
            d[c] = v - th.cat_seen[c];
            th.cat_seen[c] = v;
            total += d[c];
        }
        if (first || total == 0)
            continue;
        const Group g = groupOf(th.name);
        busy[g] += b;
        registered_busy += b;
        const double user = 100.0 * double(d[kCatJit] + d[kCatDisp] + d[kCatEden]) / total;
        for (int c = 0; c < kCatCount; c++)
            cat[g][c] += 100.0 * d[c] / total;
        preempt[g] += std::max(0.0, user - b);
        if (g == kGCore) {
            core_threads++;
            if (sends > total)
                missed_core += 100.0 * double(sends - total) / double(sends);
            fpAdd(cores, sizeof(cores), cores_at, "%s%.0f", cores_at ? "/" : "", b);
        }
    }

    // Counters from the rest of the app.
    unsigned long long jit[7] = {};
    if (ps4_profile_jit_counters)
        ps4_profile_jit_counters(jit, 7);
    unsigned long long svc = 0, ipc = 0;
    if (ps4_svc_counts)
        ps4_svc_counts(&svc, &ipc);
    const unsigned long long gpu_wait = ps4_gpu_wait_us ? ps4_gpu_wait_us() : 0;
    uint64_t gpu_busy = 0, gpu_span = 0;
    if (ac_ps4_get_gpu_busy)
        ac_ps4_get_gpu_busy(&gpu_busy, &gpu_span);
    timespec pc{};
    const uint64_t proc_cpu = clock_gettime(kProcessCpuClock, &pc) == 0 ? uint64_t(pc.tv_sec) * 1000000000ull + uint64_t(pc.tv_nsec) : 0;

    if (!first) {
        static char line[2048];
        int at = 0;
        const double fps = nf / wall;
        fpAdd(line, sizeof(line), at, "sec t=%.0f fps=%.1f frames=%d", t - fp.start, fps, nf);
        if (nft)
            fpAdd(line, sizeof(line), at, " ft_avg=%.1f ft_p95=%.1f ft_max=%.1f", ft_avg, ft_p95, ft_max);
        else
            fpAdd(line, sizeof(line), at, " no_frame_ms=%.0f", double(since_last) / 1e6);
        fpAdd(line, sizeof(line), at, " cores=%s", cores_at ? cores : "-");
        for (int g = 0; g < kGroupCount; g++) {
            fpAdd(line, sizeof(line), at, " %s_busy=%.0f", kGroupNames[g], busy[g]);
            if (g == kGCore || g == kGGpu || g == kGVk) {
                for (int c = 0; c < kCatCount; c++)
                    fpAdd(line, sizeof(line), at, " %s_%s=%.1f", kGroupNames[g], kCatNames[c], cat[g][c]);
                fpAdd(line, sizeof(line), at, " %s_preempt=%.1f", kGroupNames[g], preempt[g]);
            }
        }
        if (core_threads)
            fpAdd(line, sizeof(line), at, " core_missed=%.1f", missed_core / core_threads);
        if (proc_cpu && fp.proc_cpu) {
            const double proc = double(proc_cpu - fp.proc_cpu) / 1e9 / wall * 100.0;
            fpAdd(line, sizeof(line), at, " proc_busy=%.0f unreg_busy=%.0f", proc, std::max(0.0, proc - registered_busy));
        }
        if (ps4_profile_jit_counters) {
            const double fault_us = double(jit[2] - fp.jit[2]) + double(jit[3] - fp.jit[3]) * double(jit[6]) / 1000.0;
            fpAdd(line, sizeof(line), at, " compile_ms=%.1f compiles=%llu faults=%llu fault_ms=%.2f pipelines=%llu",
                  double(jit[0] - fp.jit[0]) / 1000.0 / wall, jit[1] - fp.jit[1], jit[4] - fp.jit[4], fault_us / 1000.0 / wall,
                  jit[5] - fp.jit[5]);
        }
        if (ps4_svc_counts)
            fpAdd(line, sizeof(line), at, " svc=%llu ipc=%llu", svc - fp.svc, ipc - fp.ipc);
        if (ac_ps4_get_gpu_busy) {
            if (gpu_span > fp.gpu_span)
                fpAdd(line, sizeof(line), at, " gpu_busy=%.1f", 100.0 * double(gpu_busy - fp.gpu_busy) / double(gpu_span - fp.gpu_span));
            else
                fpAdd(line, sizeof(line), at, " gpu_busy=0");
        }
        if (ps4_gpu_wait_us)
            fpAdd(line, sizeof(line), at, " gpu_hostwait=%.1f", double(gpu_wait - fp.gpu_wait) / 1e4 / wall);
        fpAdd(line, sizeof(line), at, "\n");
        writeLine(fp.fd, line);
        // Once: the GPU clock the timestamps count (span ticks per second of wall time), a check of
        // the gpu_busy figures (they are a ratio of two of its tick counts).
        if (!fp.gpu_clock_noted && fp.gpu_span0 != 0 && t - fp.gpu_wall0 >= 20.0 && gpu_span > fp.gpu_span0) {
            fp.gpu_clock_noted = true;
            snprintf(line, sizeof(line), "# GPU timestamp clock ~%.1f MHz (span ticks per wall second over %.0f s)\n",
                     double(gpu_span - fp.gpu_span0) / (t - fp.gpu_wall0) / 1e6, t - fp.gpu_wall0);
            writeLine(fp.fd, line);
        }
    }
    if (fp.gpu_span0 == 0 && gpu_span != 0) {
        fp.gpu_span0 = gpu_span;
        fp.gpu_wall0 = t;
    }
    for (int i = 0; i < 7; i++)
        fp.jit[i] = jit[i];
    fp.svc = svc;
    fp.ipc = ipc;
    fp.gpu_wait = gpu_wait;
    fp.gpu_busy = gpu_busy;
    fp.gpu_span = gpu_span;
    fp.proc_cpu = proc_cpu;

    // Every 10 s: placement.
    if (t - fp.last_place < 10.0)
        return;
    const double place_wall = t - fp.last_place;
    fp.last_place = t;
    const uint64_t rounds = fp.sends - fp.place_sends_seen;
    fp.place_sends_seen = fp.sends;
    if (rounds == 0 || !g_get_current_cpu)
        return;
    double load[kMaxCpus] = {};
    struct Top {
        int thread;
        double share;
    } top[kMaxCpus][3] = {};
    static char line[1024];
    for (int i = 0; i < threads; i++) {
        ThreadSamples& th = g_threads[i];
        uint32_t d[kMaxCpus], running = 0;
        for (int c = 0; c < kMaxCpus; c++) {
            const uint32_t v = th.on_cpu[c].load(std::memory_order_relaxed);
            d[c] = v - th.place_seen[c];
            th.place_seen[c] = v;
            running += d[c];
        }
        const double run_share = 100.0 * running / double(rounds);
        if (run_share < 2.0)
            continue;
        for (int c = 0; c < kMaxCpus; c++) {
            const double s = 100.0 * d[c] / double(rounds);
            load[c] += s;
            for (int k = 0; k < 3; k++)
                if (s > top[c][k].share) {
                    for (int m = 2; m > k; m--)
                        top[c][m] = top[c][m - 1];
                    top[c][k] = {i, s};
                    break;
                }
        }
        int prio = 0;
        unsigned long long mask = 0;
        void* const sce = th.sce_thread.load(std::memory_order_relaxed);
        if (sce) {
            scePthreadGetprio(sce, &prio);
            scePthreadGetaffinity(sce, &mask);
        }
        int at = 0;
        fpAdd(line, sizeof(line), at, "place t=%.0f thread=%s running=%.0f prio=%d affinity=%#llx on=", t - fp.start, th.name,
              run_share, prio, mask);
        bool any = false;
        for (int c = 0; c < kMaxCpus; c++)
            if (d[c] * 100 >= running) { // >= 1% of its running samples
                fpAdd(line, sizeof(line), at, "%s%d:%.0f", any ? "," : "", c, 100.0 * d[c] / running);
                any = true;
            }
        fpAdd(line, sizeof(line), at, "\n");
        writeLine(fp.fd, line);
    }
    int at = 0;
    fpAdd(line, sizeof(line), at, "coreload t=%.0f window=%.0f", t - fp.start, place_wall);
    for (int c = 0; c < kMaxCpus; c++) {
        fpAdd(line, sizeof(line), at, " cpu%d=%.0f[", c, load[c]);
        for (int k = 0; k < 3 && top[c][k].share >= 3.0; k++)
            fpAdd(line, sizeof(line), at, "%s%s:%.0f", k ? "," : "", g_threads[top[c][k].thread].name, top[c][k].share);
        fpAdd(line, sizeof(line), at, "]");
    }
    fpAdd(line, sizeof(line), at, "\n");
    writeLine(fp.fd, line);
}

void* findSymbol(const char* name) {
    int handles[256];
    size_t count = 0;
    if (sceKernelGetModuleList(handles, sizeof(handles) / sizeof(handles[0]), &count) != 0)
        return nullptr;
    for (size_t i = 0; i < count && i < sizeof(handles) / sizeof(handles[0]); i++) {
        void* p = nullptr;
        if (sceKernelDlsym(handles[i], name, &p) == 0 && p)
            return p;
    }
    return nullptr;
}

// The kinds of the system functions the app calls most for waiting (see sysCat).
void initWaitFns() {
    g_get_current_cpu = reinterpret_cast<GetCurrentCpuFn>(findSymbol("sceKernelGetCurrentCpu"));
    int n = 0;
    const auto add = [&n](void* f, FrameCat c) {
        if (f && n < int(sizeof(g_wait_fns) / sizeof(g_wait_fns[0])))
            g_wait_fns[n++] = {reinterpret_cast<uintptr_t>(f), c};
    };
    add(reinterpret_cast<void*>(&pthread_mutex_lock), kCatLock);
    add(reinterpret_cast<void*>(&pthread_mutex_timedlock), kCatLock);
    add(reinterpret_cast<void*>(&pthread_rwlock_rdlock), kCatLock);
    add(reinterpret_cast<void*>(&pthread_rwlock_wrlock), kCatLock);
    add(reinterpret_cast<void*>(&pthread_cond_wait), kCatWait);
    add(reinterpret_cast<void*>(&pthread_cond_timedwait), kCatWait);
    add(reinterpret_cast<void*>(&pthread_barrier_wait), kCatWait);
    add(reinterpret_cast<void*>(&sem_wait), kCatWait);
    add(reinterpret_cast<void*>(&sem_timedwait), kCatWait);
    add(reinterpret_cast<void*>(&nanosleep), kCatWait);
    add(reinterpret_cast<void*>(&usleep), kCatWait);
    add(reinterpret_cast<void*>(&sched_yield), kCatWait);
    add(reinterpret_cast<void*>(&poll), kCatWait);
    add(reinterpret_cast<void*>(&select), kCatWait);
    add(reinterpret_cast<void*>(&sceKernelUsleep), kCatWait);
    add(reinterpret_cast<void*>(&sceKernelWaitEqueue), kCatGpuWait);
    g_wait_fn_count = n;
}

void* samplerThread(void*) {
    ps4_sampler_register_thread("sampler");
    const int fd = open("/data/switch-emu/logs/samples.log", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0)
        return nullptr;
    // The readable code from __text_start (see isPltReturn), mapping by mapping.
    {
        const uintptr_t text = reinterpret_cast<uintptr_t>(__text_start);
        uintptr_t at = text, end = 0;
        while (at < text + kTextWindow) {
            void* map_start = nullptr;
            void* map_end = nullptr;
            uint32_t prot = 0;
            if (sceKernelQueryMemoryProtection(reinterpret_cast<void*>(at), &map_start, &map_end, &prot) != 0 ||
                (prot & 1) == 0 || reinterpret_cast<uintptr_t>(map_start) > at)
                break;
            end = reinterpret_cast<uintptr_t>(map_end);
            at = end;
        }
        g_text_end = end > text + 0x1000 ? end : 0;
    }
    struct stat st;
    g_chains_on = g_text_end != 0 && stat("/data/switch-emu/profile-no-chains", &st) != 0;
    char header[256];
    snprintf(header, sizeof(header),
             "eden sampler: 1 kHz, .text at %p, callers %s (readable code to elf 0x%llx), call chains %s\n",
             static_cast<void*>(__text_start), g_text_end ? "verified PLT returns" : "first .text word",
             static_cast<unsigned long long>(g_text_end ? g_text_end - reinterpret_cast<uintptr_t>(__text_start) : 0),
             g_chains_on ? "on (every 2nd sys sample, profile-no-chains to disable)" : "off");
    writeLine(fd, header);
    snprintf(header, sizeof(header), "eden sampler: guest functions %s\n",
             g_guest_on.load() ? "on (gfn lines for CPUCore threads; profile-no-guest to disable)" : "off (no guest-PC markers)");
    writeLine(fd, header);
    // 1.1.0 (agent AG): which build and game (for the matching eden-cli ELF: tools/profile-report.py).
    snprintf(header, sizeof(header), "eden sampler: version %s, game %s\n",
             ps4_running_version && ps4_running_version()[0] ? ps4_running_version() : "?",
             ps4_menu_game_path ? ps4_menu_game_path() : "?");
    writeLine(fd, header);
    // 1.1.0: /data/switch-emu/profile-hz (a number, 50-1000): how often each thread is sampled
    // (default 1000 a second - in practice ~500: the loop's own work and the sleep's granularity).
    long hz = 1000;
    if (FILE* f = fopen("/data/switch-emu/profile-hz", "r")) {
        long v = 0;
        if (fscanf(f, "%ld", &v) == 1 && v >= 50 && v <= 1000)
            hz = v;
        fclose(f);
    }
    initWaitFns();
    frameProfileStart();
    {
        char line[160];
        snprintf(line, sizeof(line), "sampler: %ld Hz (profile-hz), frame profile in logs/frametime.log (%s)", hz,
                 g_fp.fd >= 0 ? "open" : "could not open");
        ps4_boot_trace(line);
    }
    const double start = now();
    double window_start = start;
    const timespec period = {0, 1000000000L / hz};
    for (;;) {
        nanosleep(&period, nullptr);
        const int threads = g_thread_count.load(std::memory_order_acquire);
        if (g_chains_on)
            for (int i = 0; i < threads; i++)
                if (!g_threads[i].chains.load(std::memory_order_relaxed))
                    g_threads[i].chains.store(static_cast<Chain*>(calloc(kMaxChains, sizeof(Chain))),
                                              std::memory_order_release);
        if (g_guest_on.load(std::memory_order_acquire))
            for (int i = 0; i < threads; i++)
                if (!g_threads[i].guest.load(std::memory_order_relaxed) && strncmp(g_threads[i].name, "CPUCore", 7) == 0)
                    g_threads[i].guest.store(static_cast<uint64_t*>(calloc(2 * kMaxSamples, sizeof(uint64_t))),
                                             std::memory_order_release);
        for (int i = 0; i < threads; i++)
            signalSlot(i, kSigProf); // 1.1.0: live slots only
        g_fp.sends++;
        frameProfileTick();
        if (now() - window_start >= 10.0) {
            const double window_seconds = now() - window_start;
            for (int i = 0; i < threads; i++)
                report(fd, g_threads[i], window_start - start, window_seconds);
            window_start = now();
        }
    }
    return nullptr;
}

} // namespace

// The calling thread's name as registered below (for crash.log), or nullptr.
extern "C" const char* ps4_sampler_thread_name() {
    const pthread_t self = pthread_self();
    const int threads = g_thread_count.load(std::memory_order_acquire);
    for (int i = 0; i < threads; i++)
        if (slotIsSelf(g_threads[i], self))
            return g_threads[i].name;
    return nullptr;
}

// Called by Common::SetCurrentThreadName: every named Eden thread can be sampled.
extern "C" void ps4_sampler_register_thread(const char* name) {
    // 1.1.0: a thread of the same name that unregistered left its slot dead: reuse it (its sample
    // counts carry on as one thread of that name; the reports already merge same-name threads).
    char wanted[sizeof(g_threads[0].name)];
    snprintf(wanted, sizeof(wanted), "%s", name ? name : "?");
    const int known = g_thread_count.load(std::memory_order_acquire);
    for (int i = 0; i < known; i++) {
        ThreadSamples& t = g_threads[i];
        int dead = kSlotDead;
        if (t.state.load(std::memory_order_relaxed) != kSlotDead || strcmp(t.name, wanted) != 0 ||
            !t.state.compare_exchange_strong(dead, kSlotClaimed, std::memory_order_acq_rel))
            continue;
        int here = 0;
        t.stack_hint.store(reinterpret_cast<uintptr_t>(&here));
        t.map_start = t.map_end = 0;
        t.thread.store(pthread_self());
        t.sce_thread.store(scePthreadSelf());
        t.state.store(kSlotLive, std::memory_order_seq_cst);
        return;
    }
    const int index = g_thread_count.load();
    if (index >= kMaxThreads)
        return;
    snprintf(g_threads[index].name, sizeof(g_threads[index].name), "%s", name ? name : "?");
    int here = 0;
    g_threads[index].stack_hint.store(reinterpret_cast<uintptr_t>(&here));
    g_threads[index].thread.store(pthread_self());
    g_threads[index].sce_thread.store(scePthreadSelf());
    g_threads[index].state.store(kSlotLive, std::memory_order_seq_cst);
    g_thread_count.store(index + 1, std::memory_order_release);
}

// 1.1.0 (agent AI): called by a registered thread right before it exits (Host1x CDmaPusher threads
// come and go with the game's video channels). Its slot stops being signalled and matched, and a
// later thread of the same name reuses it. Returns once no sender can still signal this thread.
extern "C" void ps4_sampler_unregister_thread() {
    const pthread_t self = pthread_self();
    const int threads = g_thread_count.load(std::memory_order_acquire);
    for (int i = 0; i < threads; i++) {
        ThreadSamples& t = g_threads[i];
        int live = kSlotLive;
        if (t.thread.load(std::memory_order_relaxed) != self ||
            !t.state.compare_exchange_strong(live, kSlotDying, std::memory_order_seq_cst))
            continue;
        const timespec step = {0, 100000}; // 0.1 ms
        while (t.signallers.load(std::memory_order_seq_cst) != 0)
            nanosleep(&step, nullptr);
        // A syscall after the last possible send: a signal already sent to this thread is
        // delivered (its handler still finds the dying slot) before the thread goes on to exit.
        nanosleep(&step, nullptr);
        t.state.store(kSlotDead, std::memory_order_release);
        return;
    }
}

extern "C" void ps4_sampler_start() {
    if (g_on.exchange(true))
        return;
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    void (*handler)(int, siginfo_t*, void*) = profHandler;
    memcpy(&action, &handler, sizeof(handler)); // the handler union's member names differ
    action.sa_flags = kSaSiginfo | kSaRestart;
    sigemptyset(&action.sa_mask);
    sigaction(kSigProf, &action, nullptr);

    pthread_t thread;
    if (pthread_create(&thread, nullptr, samplerThread, nullptr) == 0)
        ps4_boot_trace("sampler: started, writing /data/switch-emu/logs/samples.log every 10 s");
}

// 0.5.0 (agent U): dynarmic's code caches (add = 1 register, 0 remove). Only readable ones count:
// the handler reads the markers.
extern "C" void ps4_sampler_jit_region(const void* begin, const void* end, int add) {
    const uintptr_t b = reinterpret_cast<uintptr_t>(begin), e = reinterpret_cast<uintptr_t>(end);
    pthread_mutex_lock(&g_guest_mutex);
    int slot = -1;
    if (add) {
        void* map_start = nullptr;
        void* map_end = nullptr;
        uint32_t prot = 0;
        const bool readable = sceKernelQueryMemoryProtection(const_cast<void*>(begin), &map_start, &map_end, &prot) == 0 &&
                              (prot & 1) != 0;
        for (int r = 0; r < kMaxJitRegions && slot < 0 && readable; r++)
            if (g_jit_regions[r].begin.load(std::memory_order_relaxed) == 0)
                slot = r;
        if (slot >= 0) {
            g_jit_regions[slot].end.store(e, std::memory_order_relaxed);
            g_jit_regions[slot].begin.store(b, std::memory_order_release);
            g_guest_on.store(true, std::memory_order_release);
        }
        char line[192];
        snprintf(line, sizeof(line), "sampler: guest-PC markers on, code cache %p-%p %s (profile-no-guest to disable)", begin,
                 end, slot >= 0 ? "registered" : (readable ? "NOT registered (no free slot)" : "NOT registered (unreadable)"));
        ps4_boot_trace(line);
    } else {
        for (int r = 0; r < kMaxJitRegions; r++)
            if (g_jit_regions[r].begin.load(std::memory_order_relaxed) == b) {
                g_jit_regions[r].begin.store(0, std::memory_order_release);
                g_jit_regions[r].end.store(0, std::memory_order_relaxed);
            }
    }
    pthread_mutex_unlock(&g_guest_mutex);
}

// 1.1.0 (agent AG): a dynarmic code cache's prelude [begin, prelude_end) (BlockOfCode::PreludeComplete),
// for the frame profile's "disp" kind. Kept whether or not the profiler runs (two stores).
extern "C" void ps4_sampler_jit_prelude(const void* begin, const void* prelude_end) {
    pthread_mutex_lock(&g_guest_mutex);
    for (PreludeRange& p : g_preludes)
        if (p.begin.load(std::memory_order_relaxed) == 0 ||
            p.begin.load(std::memory_order_relaxed) == reinterpret_cast<uintptr_t>(begin)) {
            p.end.store(reinterpret_cast<uintptr_t>(prelude_end), std::memory_order_relaxed);
            p.begin.store(reinterpret_cast<uintptr_t>(begin), std::memory_order_release);
            break;
        }
    pthread_mutex_unlock(&g_guest_mutex);
}

// 1.1.0 (agent AG): a game frame ended (PerfStats::EndGameFrame, the renderer's thread). Only while
// the profiler runs: one clock read and two stores.
extern "C" void ps4_profile_frame() {
    if (!g_on.load(std::memory_order_relaxed))
        return;
    const uint64_t head = g_frame_head.load(std::memory_order_relaxed);
    g_frame_ns[head % kFrameRing].store(monoNs(), std::memory_order_relaxed);
    g_frame_head.store(head + 1, std::memory_order_release);
}

// 0.5.0: a core's A64JitState (r15 in JIT code) and where X30 is in it.
extern "C" void ps4_sampler_jit_state(const void* state, unsigned lr_offset, int add) {
    const uintptr_t p = reinterpret_cast<uintptr_t>(state);
    pthread_mutex_lock(&g_guest_mutex);
    if (add && lr_offset != 0)
        g_jit_lr_offset.store(lr_offset, std::memory_order_relaxed);
    for (int i = 0; i < kMaxJitStates; i++) {
        const uintptr_t cur = g_jit_states[i].load(std::memory_order_relaxed);
        if (add ? cur == 0 : cur == p) {
            g_jit_states[i].store(add ? p : 0, std::memory_order_release);
            if (add)
                break;
        }
    }
    pthread_mutex_unlock(&g_guest_mutex);
}

// 0.5.0: guest PC -> guest function, from Eden (nullptr: none). Waits for a report using the old one.
extern "C" void ps4_sampler_set_guest_resolver(GuestResolveFn fn) {
    pthread_mutex_lock(&g_guest_mutex);
    g_resolver = fn;
    pthread_mutex_unlock(&g_guest_mutex);
}

// Hang watchdog: when the main loop stops (ps4_heartbeat not called for 10 s), every registered
// thread is signalled and records where it is - its instruction pointer and the eboot addresses
// on its stack - and the result goes to /data/switch-emu/logs/hang.log. A whole-app freeze (every
// thread, the sampler included, stopped with nothing logged) is usually a lock that a thread holds
// forever; this shows which thread and where. Only async-signal-safe calls from the handler and
// the watchdog (no printf: FreeBSD's formats doubles with malloc, which may be the lock held).
namespace {
constexpr int kSigHang = 31; // FreeBSD SIGUSR2
constexpr int kHangFrames = 40;
struct HangSlot {
    std::atomic<int> state{0}; // 0 idle, 1 asked, 2 recorded
    uint64_t rip = 0, rsp = 0, cpu_ms = 0;
    uint64_t frames[kHangFrames];
    int frame_count = 0;
};
HangSlot g_hang[kMaxThreads];
std::atomic<uint64_t> g_heartbeat{0};

extern "C" int32_t sceKernelQueryMemoryProtection(void* address, void** start, void** end, uint32_t* prot);
// The kernel log (GoldHEN streams it on port 3232): no file system involved, so it still gets out
// when file writes are what's stuck.
extern "C" int32_t sceKernelDebugOutText(int32_t channel, const char* text, ...);
void klog(const char* text) {
    sceKernelDebugOutText(0, "[eden] ");
    sceKernelDebugOutText(0, text);
}

void hangHandler(int, siginfo_t*, void* context) {
    const pthread_t self = pthread_self();
    const int threads = g_thread_count.load(std::memory_order_acquire);
    for (int i = 0; i < threads; i++) {
        if (!slotIsSelf(g_threads[i], self))
            continue;
        HangSlot& h = g_hang[i];
        const auto* regs = reinterpret_cast<const uint64_t*>(static_cast<char*>(context) + kMcontextOffset);
        h.rip = regs[kRipIndex];
        h.rsp = regs[kRipIndex + 3]; // mcontext: rip, cs, rflags, rsp
        timespec cpu;
        h.cpu_ms = clock_gettime(kThreadCpuClock, &cpu) == 0 ? uint64_t(cpu.tv_sec) * 1000 + uint64_t(cpu.tv_nsec) / 1000000 : 0;
        const uintptr_t text = reinterpret_cast<uintptr_t>(__text_start);
        int words = 8192; // 64 KiB of stack, or to the end of its mapping
        void* map_start = nullptr;
        void* map_end = nullptr;
        uint32_t prot = 0;
        if (sceKernelQueryMemoryProtection(reinterpret_cast<void*>(h.rsp), &map_start, &map_end, &prot) == 0) {
            const uint64_t avail = (reinterpret_cast<uint64_t>(map_end) - h.rsp) / 8;
            if (avail < uint64_t(words))
                words = int(avail);
        } else {
            words = 0;
        }
        const auto* stack = reinterpret_cast<const uint64_t*>(h.rsp);
        int n = 0;
        for (int w = 0; w < words && n < kHangFrames; w++)
            if (stack[w] >= text && stack[w] < text + kTextWindow)
                h.frames[n++] = stack[w] - text;
        h.frame_count = n;
        h.state.store(2, std::memory_order_release);
        return;
    }
}

// Appends text / a hex number to buf (no libc formatting).
size_t put(char* buf, size_t at, size_t cap, const char* text) {
    while (*text && at + 1 < cap)
        buf[at++] = *text++;
    // 0.7.0 (agent E): always terminate - writeLine/klog use strlen, and the reused static
    // buffer otherwise carried the tail of an earlier, longer line into hang.log.
    if (at < cap)
        buf[at] = 0;
    return at;
}
size_t putHex(char* buf, size_t at, size_t cap, uint64_t v) {
    char tmp[19] = "0x";
    int len = 2;
    char digits[16];
    int d = 0;
    do {
        digits[d++] = "0123456789abcdef"[v & 15];
        v >>= 4;
    } while (v);
    while (d)
        tmp[len++] = digits[--d];
    tmp[len] = 0;
    return put(buf, at, cap, tmp);
}

size_t putDec(char* buf, size_t at, size_t cap, uint64_t v) {
    char digits[21];
    int d = 0;
    do {
        digits[d++] = char('0' + v % 10);
        v /= 10;
    } while (v);
    char tmp[21];
    int len = 0;
    while (d)
        tmp[len++] = digits[--d];
    tmp[len] = 0;
    return put(buf, at, cap, tmp);
}

void dumpHang(uint64_t seconds_stuck) {
    const int threads = g_thread_count.load(std::memory_order_acquire);
    const pthread_t self = pthread_self();
    for (int i = 0; i < threads; i++) {
        const pthread_t t = g_threads[i].thread.load(std::memory_order_relaxed);
        if (t == self)
            continue;
        g_hang[i].state.store(1, std::memory_order_release);
        signalSlot(i, kSigHang); // 1.1.0: live slots only
    }
    const timespec wait = {0, 300000000};
    nanosleep(&wait, nullptr);
    // The kernel log first: opening the file may be what blocks.
    static char buf[4096];
    for (int pass = 0; pass < 2; pass++) {
    const int fd = pass == 0 ? -2 : open("/data/switch-emu/logs/hang.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd == -1)
        return;
    const auto emit = [fd](const char* text) {
        if (fd == -2)
            klog(text);
        else
            writeLine(fd, text);
    };
    size_t at = put(buf, 0, sizeof(buf), "=== host threads, stuck for ");
    at = putDec(buf, at, sizeof(buf), seconds_stuck);
    at = put(buf, at, sizeof(buf), " s; text at ");
    at = putHex(buf, at, sizeof(buf), reinterpret_cast<uintptr_t>(__text_start));
    at = put(buf, at, sizeof(buf), " (addresses below: elf; sys = system library)\n");
    emit(buf);
    const uintptr_t text = reinterpret_cast<uintptr_t>(__text_start);
    for (int i = 0; i < threads; i++) {
        if (g_threads[i].thread.load(std::memory_order_relaxed) == self ||
            g_threads[i].state.load(std::memory_order_acquire) == kSlotDead)
            continue; // 1.1.0: an exited thread
        const HangSlot& h = g_hang[i];
        at = put(buf, 0, sizeof(buf), g_threads[i].name);
        if (h.state.load(std::memory_order_acquire) != 2) {
            at = put(buf, at, sizeof(buf), ": did not answer (signals blocked, or stopped)\n");
            emit(buf);
            continue;
        }
        at = put(buf, at, sizeof(buf), ": cpu ms ");
        at = putDec(buf, at, sizeof(buf), h.cpu_ms);
        at = put(buf, at, sizeof(buf), ", rip ");
        const bool in_text = h.rip >= text && h.rip < text + kTextWindow;
        at = put(buf, at, sizeof(buf), in_text ? "elf " : (h.rip >= kSystemLibs && h.rip < 2 * kSystemLibs) ? "sys " : "jit ");
        at = putHex(buf, at, sizeof(buf), in_text ? h.rip - text : h.rip);
        at = put(buf, at, sizeof(buf), ", stack:");
        for (int f = 0; f < h.frame_count; f++) {
            at = put(buf, at, sizeof(buf), " ");
            at = putHex(buf, at, sizeof(buf), h.frames[f]);
        }
        at = put(buf, at, sizeof(buf), "\n");
        emit(buf);
    }
    if (fd >= 0)
        close(fd);
    }
}

extern "C" void* scePthreadSelf();
extern "C" int scePthreadSetprio(void* thread, int priority);

// --- 0.4.0 guards (agent R), all opt-in, run from the watchdog thread once a second ------------
// /data/switch-emu/watchdog-log: logs/watchdog.log, fsync'd: a pulse line every 5 s (heartbeat age,
//   GPU submissions submitted/completed, free direct/flexible memory) and a line for each problem
//   as it happens (main loop stuck, GPU making no progress). After a whole-console freeze and a
//   power-button reset, its last lines say what had stopped: the GPU (a GPU hang takes the system
//   UI with it) or the CPU side.
// /data/switch-emu/watchdog-starve: when the main loop (pad, Home menu, remote, perf lines) hasn't
//   run for 3 s, the emulated CPU cores (priority 480, above the main thread's 700) drop to 720
//   until it has run again for 3 s. Only priorities change - a long load just goes on.
// /data/switch-emu/watchdog-exit: L3 + R3 held 5 s while the main loop is stuck (>= 5 s, so a
//   working Home menu - L3 + R3 for 1 s - always comes first): back to the launcher, the way a
//   crash returns there (system calls only). Never automatic: nothing is ended without the user.
struct Guards {
    bool log = false, starve = false, exit = false;
    int pad = -1;
    double pad_tried = -100.0, combo_since = 0.0;
    uint64_t gpu_submitted = 0, gpu_completed = 0;
    double gpu_progress = 0.0;
    bool gpu_reported = false;
    double last_pulse = 0.0;
    bool lowered = false;
    double healthy_since = 0.0;
    int saved_prio[kMaxThreads] = {};
};
Guards g_guards;
// 0.9.0 (agent AC): whole seconds the GPU has had work submitted and none of it finished (0 while it
// moves or has nothing to do), for the frozen-game page (ps4_gpu_hang_seconds below).
std::atomic<unsigned> g_gpu_stuck_s{0};

bool flagFile(const char* path) {
    struct stat st;
    return stat(path, &st) == 0;
}

void guardLog(const char* text) {
    klog(text);
    const int fd = open("/data/switch-emu/logs/watchdog.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd < 0)
        return;
    writeLine(fd, text);
    fsync(fd);
    close(fd);
}

void guardsInit() {
    Guards& g = g_guards;
    g.log = !flagFile("/data/switch-emu/no-watchdog-log"); // 0.4.0: default on
    g.starve = flagFile("/data/switch-emu/watchdog-starve");
    g.exit = flagFile("/data/switch-emu/watchdog-exit");
    char line[256];
    size_t at = put(line, 0, sizeof(line), "watchdog: guards: log ");
    at = put(line, at, sizeof(line), g.log ? "on" : "off");
    at = put(line, at, sizeof(line), " (default; off: no-watchdog-log), starve ");
    at = put(line, at, sizeof(line), g.starve ? "on" : "off");
    at = put(line, at, sizeof(line), " (watchdog-starve), L3+R3 5 s exit ");
    at = put(line, at, sizeof(line), g.exit ? "on" : "off");
    put(line, at, sizeof(line), " (watchdog-exit)");
    ps4_boot_trace(line); // (from the watchdog thread at its start: nothing is stuck yet)
    if (g.log) {
        at = put(line, 0, sizeof(line), "=== watchdog start, t ");
        at = putDec(line, at, sizeof(line), uint64_t(now()));
        put(line, at, sizeof(line), " s\n");
        guardLog(line);
    }
}

bool isCoreThread(const char* name) {
    return strncmp(name, "CPUCore_", 8) == 0 || strcmp(name, "CPUThread") == 0;
}

void guardsTick(double t, double stuck_for) {
    Guards& g = g_guards;
    char line[256];
    size_t at;

    // GPU progress: something submitted and nothing completed for a while.
    uint64_t submitted = 0, completed = 0, bo_bytes = 0, bo_count = 0;
    if (ac_ps4_get_stats)
        ac_ps4_get_stats(&submitted, &completed, &bo_bytes, &bo_count);
    if (completed != g.gpu_completed || submitted == completed) {
        if (g.gpu_reported && g.log) {
            at = put(line, 0, sizeof(line), "watchdog: GPU moving again, completed ");
            at = putDec(line, at, sizeof(line), completed);
            put(line, at, sizeof(line), "\n");
            guardLog(line);
        }
        g.gpu_completed = completed;
        g.gpu_progress = t;
        g.gpu_reported = false;
    }
    g.gpu_submitted = submitted;
    const double gpu_stuck = t - g.gpu_progress;
    g_gpu_stuck_s.store(ac_ps4_get_stats && submitted != completed ? unsigned(gpu_stuck) : 0u,
                        std::memory_order_relaxed);
    if (g.log && gpu_stuck >= 3.0 && !g.gpu_reported) {
        g.gpu_reported = true;
        at = put(line, 0, sizeof(line), "watchdog: GPU no submission completed for ");
        at = putDec(line, at, sizeof(line), uint64_t(gpu_stuck));
        at = put(line, at, sizeof(line), " s (submitted ");
        at = putDec(line, at, sizeof(line), submitted);
        at = put(line, at, sizeof(line), ", completed ");
        at = putDec(line, at, sizeof(line), completed);
        put(line, at, sizeof(line), ") - a GPU hang?\n");
        guardLog(line);
    }

    // Pulse: the last known state, for a freeze that takes everything with it.
    if (g.log && (t - g.last_pulse >= 5.0 || (stuck_for >= 3.0 && t - g.last_pulse >= 1.0))) {
        g.last_pulse = t;
        size_t flex = 0;
        sceKernelAvailableFlexibleMemorySize(&flex);
        at = put(line, 0, sizeof(line), "pulse t ");
        at = putDec(line, at, sizeof(line), uint64_t(t));
        at = put(line, at, sizeof(line), " s: main loop ");
        at = putDec(line, at, sizeof(line), uint64_t(stuck_for));
        at = put(line, at, sizeof(line), " s ago, GPU submitted ");
        at = putDec(line, at, sizeof(line), submitted);
        at = put(line, at, sizeof(line), " completed ");
        at = putDec(line, at, sizeof(line), completed);
        at = put(line, at, sizeof(line), " (no progress ");
        at = putDec(line, at, sizeof(line), uint64_t(gpu_stuck));
        at = put(line, at, sizeof(line), " s), GPU memory ");
        at = putDec(line, at, sizeof(line), bo_bytes >> 20);
        at = put(line, at, sizeof(line), " MiB, free dmem ");
        at = putDec(line, at, sizeof(line), ps4_direct_memory_free() >> 20);
        at = put(line, at, sizeof(line), " MiB flex ");
        at = putDec(line, at, sizeof(line), uint64_t(flex) >> 20);
        at = put(line, at, sizeof(line), " MiB");
        at = put(line, at, sizeof(line), g.lowered ? ", cores lowered" : "");
        put(line, at, sizeof(line), "\n");
        guardLog(line);
    }

    // Starvation: the cores step back while the main loop can't run.
    const int threads = g_thread_count.load(std::memory_order_acquire);
    if (g.starve) {
        if (!g.lowered && stuck_for >= 3.0) {
            g.lowered = true;
            int changed = 0;
            for (int i = 0; i < threads && i < kMaxThreads; i++) {
                void* const th = g_threads[i].sce_thread.load(std::memory_order_relaxed);
                g.saved_prio[i] = 0;
                if (!th || !isCoreThread(g_threads[i].name) ||
                    g_threads[i].state.load(std::memory_order_acquire) != kSlotLive)
                    continue;
                int prio = 0;
                if (scePthreadGetprio(th, &prio) == 0 && prio < 720 && scePthreadSetprio(th, 720) == 0) {
                    g.saved_prio[i] = prio;
                    changed++;
                }
            }
            at = put(line, 0, sizeof(line), "watchdog: main loop stuck 3 s - ");
            at = putDec(line, at, sizeof(line), uint64_t(changed));
            put(line, at, sizeof(line), " emulated CPU threads lowered to priority 720\n");
            guardLog(line);
        } else if (g.lowered && stuck_for < 1.0) {
            if (g.healthy_since == 0.0)
                g.healthy_since = t;
            if (t - g.healthy_since >= 3.0) {
                for (int i = 0; i < threads && i < kMaxThreads; i++) {
                    void* const th = g_threads[i].sce_thread.load(std::memory_order_relaxed);
                    if (th && g.saved_prio[i] != 0 &&
                        g_threads[i].state.load(std::memory_order_acquire) == kSlotLive)
                        scePthreadSetprio(th, g.saved_prio[i]);
                    g.saved_prio[i] = 0;
                }
                g.lowered = false;
                g.healthy_since = 0.0;
                guardLog("watchdog: main loop running again for 3 s - CPU thread priorities restored\n");
            }
        } else {
            g.healthy_since = 0.0;
        }
    }

    // The way out: L3 + R3 held for 5 s while the main loop is stuck.
    if (g.exit && stuck_for >= 5.0) {
        if (g.pad < 0 && t - g.pad_tried >= 5.0) {
            g.pad_tried = t;
            int32_t user = -1;
            if (sceUserServiceGetInitialUser(&user) == 0 && user >= 0)
                g.pad = scePadGetHandle(user, 0, 0); // the handle SDL opened
        }
        bool held = false;
        if (g.pad >= 0) {
            alignas(8) uint8_t data[0x200] = {}; // OrbisPadData (smaller); buttons first
            uint32_t buttons = 0;
            if (scePadReadState(g.pad, data) == 0) {
                memcpy(&buttons, data, 4);
                held = (buttons & 0x0006) == 0x0006; // L3 0x2, R3 0x4
            } else {
                g.pad = -1;
            }
        }
        if (!held) {
            g.combo_since = 0.0;
        } else if (g.combo_since == 0.0) {
            g.combo_since = t;
            guardLog("watchdog: L3+R3 held while the main loop is stuck - keep holding 5 s to leave\n");
        } else if (t - g.combo_since >= 5.0) {
            guardLog("watchdog: L3+R3 held 5 s - back to the launcher\n");
            ps4_menu_after_crash(); // writes the back-to-menu note and execs the launcher
            g.combo_since = 0.0;    // (only reached if the exec failed)
        }
    } else {
        g.combo_since = 0.0;
    }
}

void* watchdogThread(void*) {
    ps4_sampler_register_thread("watchdog");
    // Above everything else (256 is the PS4's highest): a stall where busy threads starve the
    // normal-priority ones would starve a normal-priority watchdog too.
    scePthreadSetprio(scePthreadSelf(), 256);
    klog("watchdog: started\n");
    guardsInit();
    // Seconds by the clock, not by counting sleeps: the sampler's SIGPROF cuts every sleep short.
    uint64_t last = g_heartbeat.load(std::memory_order_relaxed);
    double last_change = now();
    uint64_t reported = 0; // whole seconds of the current stall already reported
    int dumps = 0;
    for (;;) {
        const double target = now() + 1.0;
        while (now() < target) {
            const timespec rest = {0, 200000000};
            nanosleep(&rest, nullptr);
        }
        const uint64_t beat = g_heartbeat.load(std::memory_order_relaxed);
        if (beat != last) {
            last = beat;
            last_change = now();
            reported = 0;
            guardsTick(last_change, 0.0);
            continue;
        }
        guardsTick(now(), now() - last_change);
        const uint64_t still = uint64_t(now() - last_change);
        if (still >= 5 && still / 5 > reported / 5) {
            char line[64];
            size_t at = put(line, 0, sizeof(line), "watchdog: main loop stuck ");
            at = putDec(line, at, sizeof(line), still);
            put(line, at, sizeof(line), " s\n");
            klog(line);
        }
        // Dump at 10, 40 and 100 s of no progress (what moves between dumps: busy or stuck).
        for (const uint64_t at : {uint64_t(10), uint64_t(40), uint64_t(100)})
            if (reported < at && still >= at && dumps < 6) {
                dumps++;
                dumpHang(still);
            }
        reported = still;
    }
    return nullptr;
}
} // namespace

// Where every registered (host) thread is right now, to logs/hang.log and the kernel log - for a
// game that stopped while the emulator around it keeps running (yuzu.cpp's game-stall dump).
extern "C" void ps4_dump_host_threads(unsigned seconds) {
    static bool installed = false;
    if (!installed) {
        installed = true;
        struct sigaction action;
        memset(&action, 0, sizeof(action));
        void (*handler)(int, siginfo_t*, void*) = hangHandler;
        memcpy(&action, &handler, sizeof(handler));
        action.sa_flags = kSaSiginfo | kSaRestart;
        sigemptyset(&action.sa_mask);
        sigaction(kSigHang, &action, nullptr);
    }
    dumpHang(seconds);
}

// 0.9.0 (agent AC): see g_gpu_stuck_s (updated by the watchdog thread once a second).
extern "C" unsigned ps4_gpu_hang_seconds() {
    return g_gpu_stuck_s.load(std::memory_order_relaxed);
}

// The main loop calls this every iteration.
extern "C" void ps4_heartbeat() {
    g_heartbeat.fetch_add(1, std::memory_order_relaxed);
}

// Starts the hang watchdog (from the main thread, which registers itself as "main").
extern "C" void ps4_hang_watchdog_start() {
    static bool started = false;
    if (started)
        return;
    started = true;
    ps4_sampler_register_thread("main");
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    void (*handler)(int, siginfo_t*, void*) = hangHandler;
    memcpy(&action, &handler, sizeof(handler));
    action.sa_flags = kSaSiginfo | kSaRestart;
    sigemptyset(&action.sa_mask);
    sigaction(kSigHang, &action, nullptr);
    pthread_t thread;
    pthread_create(&thread, nullptr, watchdogThread, nullptr);
}

// 0.8.3 (agent T) thread-cpu: how busy the emulated CPU cores, the GPU thread and the Vulkan
// worker were, every 5 s, without the profiler (Metroid Dread's slow scenes: is it the game's own
// code on one core, or the GPU emulation?). A thread's CPU clock can only be read by the thread
// itself, so each one gets a signal (FreeBSD SIGUSR1) and its handler stores its CPU time and
// the time of reading; the report compares two readings of the same thread. One signal per
// thread per 5 s: next to nothing (the profiler sends 1000 a second).
namespace {
constexpr int kSigCpu = 30; // FreeBSD SIGUSR1
struct CpuSlot {
    std::atomic<uint64_t> cpu_ns{0}, wall_ns{0}; // written by the thread's handler
    uint64_t last_cpu = 0, last_wall = 0;        // the reading the previous report used
};
CpuSlot g_cpu[kMaxThreads];

void cpuHandler(int, siginfo_t*, void*) {
    const pthread_t self = pthread_self();
    const int threads = g_thread_count.load(std::memory_order_acquire);
    for (int i = threads - 1; i >= 0; i--) {
        if (!slotIsSelf(g_threads[i], self))
            continue;
        timespec cpu, wall;
        if (clock_gettime(kThreadCpuClock, &cpu) == 0 && clock_gettime(CLOCK_MONOTONIC, &wall) == 0) {
            g_cpu[i].cpu_ns.store(uint64_t(cpu.tv_sec) * 1000000000ull + uint64_t(cpu.tv_nsec), std::memory_order_relaxed);
            g_cpu[i].wall_ns.store(uint64_t(wall.tv_sec) * 1000000000ull + uint64_t(wall.tv_nsec), std::memory_order_release);
        }
        return;
    }
}

// Which threads count: 0 no, 1 own entry in the line, 2 summed as "builders".
int cpuKind(const char* name) {
    if (strncmp(name, "CPUCore_", 8) == 0 || strcmp(name, "CPUThread") == 0 || strcmp(name, "GPU") == 0 ||
        strcmp(name, "VulkanWorker") == 0)
        return 1;
    if (strcmp(name, "VkPipelineBuilder") == 0 || strcmp(name, "TextureDecoder") == 0)
        return 2;
    return 0;
}
} // namespace

// Fills `out` with e.g. "CPUCore_0 99%, CPUCore_1 8%, ..., GPU 21%, VulkanWorker 9%, shader
// builders + texture decoder 0%" (CPU time per wall time since the previous call, per thread).
// Returns the length, or 0 when there is nothing to report yet (the first call only signals).
// Call from one thread only (yuzu.cpp's 5 s perf report).
extern "C" int ps4_thread_cpu_report(char* out, int cap) {
    static bool installed = false;
    if (!installed) {
        installed = true;
        struct sigaction action;
        memset(&action, 0, sizeof(action));
        void (*handler)(int, siginfo_t*, void*) = cpuHandler;
        memcpy(&action, &handler, sizeof(handler));
        action.sa_flags = kSaSiginfo | kSaRestart;
        sigemptyset(&action.sa_mask);
        sigaction(kSigCpu, &action, nullptr);
    }
    const int threads = g_thread_count.load(std::memory_order_acquire);
    // The newest registration of each name only (a thread that re-registered under the same name
    // replaced an older one; a finished thread must not be signalled).
    bool use[kMaxThreads] = {};
    uint64_t asked_wall[kMaxThreads] = {};
    for (int i = 0; i < threads; i++) {
        const int kind = cpuKind(g_threads[i].name);
        if (kind == 0)
            continue;
        use[i] = true;
        if (kind == 1)
            for (int j = i + 1; j < threads; j++)
                if (strcmp(g_threads[j].name, g_threads[i].name) == 0)
                    use[i] = false;
    }
    for (int i = 0; i < threads; i++) {
        if (!use[i])
            continue;
        asked_wall[i] = g_cpu[i].wall_ns.load(std::memory_order_acquire);
        if (!signalSlot(i, kSigCpu)) // 1.1.0: an exited thread doesn't answer: leave it out
            use[i] = false;
    }
    // Up to 10 ms for the answers (a busy thread takes the signal at its next tick, a waiting one
    // at once); a thread that hasn't answered yet is left out of this line and counted next time.
    for (int round = 0; round < 10; round++) {
        bool all = true;
        for (int i = 0; i < threads && all; i++)
            if (use[i] && g_cpu[i].wall_ns.load(std::memory_order_acquire) == asked_wall[i])
                all = false;
        if (all)
            break;
        const timespec ms = {0, 1000000};
        nanosleep(&ms, nullptr);
    }
    int at = 0;
    bool any = false;
    double builders = -1;
    for (int i = 0; i < threads; i++) {
        if (!use[i])
            continue;
        CpuSlot& s = g_cpu[i];
        const uint64_t wall = s.wall_ns.load(std::memory_order_acquire);
        const uint64_t cpu = s.cpu_ns.load(std::memory_order_relaxed);
        const bool have = s.last_wall != 0 && wall > s.last_wall + 1000000000ull; // >= 1 s apart
        const double share = have ? 100.0 * double(cpu - s.last_cpu) / double(wall - s.last_wall) : -1;
        if (wall != 0 && (s.last_wall == 0 || have)) {
            s.last_cpu = cpu;
            s.last_wall = wall;
        }
        if (share < 0)
            continue;
        if (cpuKind(g_threads[i].name) == 2) {
            builders = (builders < 0 ? 0 : builders) + share;
            continue;
        }
        const int n = snprintf(out + at, size_t(cap - at), "%s%s %.0f%%", any ? ", " : "", g_threads[i].name, share);
        if (n < 0 || at + n >= cap)
            break;
        at += n;
        any = true;
    }
    if (any && builders >= 0) {
        const int n = snprintf(out + at, size_t(cap - at), ", shader builders + texture decoder %.0f%%", builders);
        if (n > 0 && at + n < cap)
            at += n;
    }
    return any ? at : 0;
}
