// SPDX-FileCopyrightText: Copyright 2026 DolphinPS4 (port/ps4_crashlog.cpp), adapted for Eden
// SPDX-License-Identifier: GPL-2.0-or-later

// Crash diagnostics for PS4 test builds.
//
// PS4 coredumps are encrypted and klog is shared with other tools, so the app reports its own
// crashes: a constructor that runs before all others (priority 101) starts
// /data/switch-emu/logs/boot-trace.log and installs a handler for fatal signals that appends the
// signal, fault address, registers and the code addresses found on the stack to
// /data/switch-emu/logs/crash.log. Addresses are printed relative to the start of .text, i.e. as ELF
// virtual addresses: symbolize with `llvm-symbolizer --obj=<elf> 0x...`.
//
// Handlers installed later (dynarmic's fastmem handler, once enabled) chain to this one for faults
// they don't handle.

#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <pthread.h>
#include <sched.h>

#include <atomic>
#include <cxxabi.h>
#include <exception>
#include <typeinfo>

extern "C" char __text_start[];
extern "C" const char* ps4_sampler_thread_name(); // sampler.cpp  // defined by the OpenOrbis link.x at the start of .text
extern "C" int sceKernelInternalMemoryGetAvailableSize(size_t* size);
extern "C" uint32_t sceSysmoduleLoadModuleInternal(uint32_t id);
// externals/ps4sup/status_screen.cpp (weak: optional)
extern "C" __attribute__((weak)) void ps4_status_push(const char* line);
extern "C" __attribute__((weak)) void ps4_status_crashed();
extern "C" __attribute__((weak)) void ps4_menu_after_crash(); // ps4_menu.cpp
// error_screen.cpp (0.7.0, agent C): a note for the launcher's error page (system calls only).
extern "C" __attribute__((weak)) void ps4_error_note_signal(int sig);
extern "C" __attribute__((weak)) void ps4_error_note_exception(const char* message);
extern "C" int32_t sceSysmoduleLoadModule(uint16_t id);
extern "C" void ps4_boot_trace(const char* stage);
extern "C" void ps4_trace_klog_flush(); // below: queued kernel-log copies out now (trace-klog-async)
extern "C" int32_t sceKernelAvailableFlexibleMemorySize(size_t* size);
extern "C" size_t sceKernelGetDirectMemorySize();
extern "C" int32_t sceKernelAvailableDirectMemorySize(off_t start, off_t end, size_t align,
                                                     off_t* start_out, size_t* size_out);
extern "C" int32_t sceKernelQueryMemoryProtection(void* address, void** start, void** end,
                                                  uint32_t* protection);

namespace {

// FreeBSD values (the PS4 kernel's); the OpenOrbis musl headers may carry Linux ones.
constexpr int kSigIll = 4, kSigAbrt = 6, kSigFpe = 8, kSigBus = 10, kSigSegv = 11;
// Eden: also the signals a bad system call or trap raises (SIGSYS: e.g. a Linux syscall number
// from musl reaching the FreeBSD kernel).
constexpr int kSigTrap = 5, kSigEmt = 7, kSigSys = 12;
constexpr int kSaSiginfo = 0x40;
constexpr int kSaOnstack = 0x1;
constexpr int kMcontextOffset = 0x40;  // measured on hardware
// Registers in FreeBSD mcontext order (after mc_onstack).
constexpr const char* kRegNames[] = {"rdi", "rsi", "rdx", "rcx", "r8",  "r9",  "rax", "rbx",
                                     "rbp", "r10", "r11", "r12", "r13", "r14", "r15"};
constexpr int kRipIndex = 20, kRspIndex = 23;
constexpr uintptr_t kTextWindow = 0x4000000;  // 64 MiB covers the eboot's code

int g_traceFd = -1;

const char kGuide[] = "Omni-Station - github.com/OlusenBg/Omni-Station\n"
                      "\n"
                      "games/       your games (.nsp, .xci) and homebrew (.nro)\n"
                      "keys/        prod.keys and title.keys, dumped from your own Switch\n"
                      "nand/system/Contents/registered/\n"
                      "             the Switch firmware: its .nca files, loose\n"
                      "install/     updates and DLC (.nsp) to install from the launcher\n"
                      "logs/        logs and crash reports - attach these to bug reports\n"
                      "save-backups/  copies made by Settings > Tools > Back up saves\n"
                      "\n"
                      "Game saves are in nand/user/save/.\n";

// Everything the app and the user need, made on the first start (and again if deleted), with a
// guide to what goes where.
void createFolders() {
    static const char* const kFolders[] = {
        "/data/switch-emu",          "/data/switch-emu/logs",       "/data/switch-emu/games",
        "/data/switch-emu/keys",     "/data/switch-emu/install",    "/data/switch-emu/titles",
        "/data/switch-emu/save-backups", "/data/switch-emu/sdmc",   "/data/switch-emu/nand",
        "/data/switch-emu/nand/system", "/data/switch-emu/nand/system/Contents",
        "/data/switch-emu/nand/system/Contents/registered",
    };
    for (const char* folder : kFolders)
        mkdir(folder, 0777);
    // 0.6.0: a guide written by an older version (it starts with the old name) is replaced too.
    // (System calls only: this runs on the first boot-trace line, maybe from inside malloc.)
    static const char kOldGuideStart[] = "PS4 Switch Emu\n";
    bool old_guide = false;
    if (const int fd = open("/data/switch-emu/README.txt", O_RDONLY); fd >= 0) {
        char head[sizeof(kOldGuideStart) - 1];
        old_guide = read(fd, head, sizeof(head)) == ssize_t(sizeof(head)) && memcmp(head, kOldGuideStart, sizeof(head)) == 0;
        close(fd);
    }
    struct stat st;
    if (old_guide || stat("/data/switch-emu/README.txt", &st) != 0) {
        const int fd = open("/data/switch-emu/README.txt", O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd >= 0) {
            write(fd, kGuide, sizeof(kGuide) - 1);
            close(fd);
        }
    }
}

// Opened on first use: the heap may log before this file's constructor runs.
int traceFd() {
    if (g_traceFd < 0) {
        createFolders();
        // Keep the last run's trace (after a crash, the next start would overwrite it).
        // 1.2.0 (agent BK): and the one before it, as boot-trace.prev2.log (a play session
        // followed by one more game start lost the session's trace: Hollow Knight, dev25).
        rename("/data/switch-emu/logs/boot-trace.prev.log", "/data/switch-emu/logs/boot-trace.prev2.log");
        rename("/data/switch-emu/logs/boot-trace.log", "/data/switch-emu/logs/boot-trace.prev.log");
        g_traceFd = open("/data/switch-emu/logs/boot-trace.log", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    }
    return g_traceFd;
}

void writeAll(int fd, const char* text) {
    size_t length = strlen(text);
    while (length > 0) {
        ssize_t written = write(fd, text, length);
        if (written <= 0)
            return;
        text += written;
        length -= static_cast<size_t>(written);
    }
}

__attribute__((format(printf, 2, 3))) void writeFormat(int fd, const char* fmt, ...) {
    char line[256];
    va_list args;
    va_start(args, fmt);
    vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);
    writeAll(fd, line);
}

bool isCode(uint64_t address) {
    const uintptr_t base = reinterpret_cast<uintptr_t>(__text_start);
    return address >= base && address < base + kTextWindow;
}

uint64_t toElf(uint64_t address) { return address - reinterpret_cast<uintptr_t>(__text_start); }

void setHandler(int sig, void (*handler)(int, siginfo_t*, void*), int flags) {
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    // The handler union is the first member; its member names differ between headers.
    memcpy(&action, &handler, sizeof(handler));
    action.sa_flags = flags;
    sigemptyset(&action.sa_mask);
    sigaction(sig, &action, nullptr);
}

void crashHandler(int sig, siginfo_t* info, void* context) {
    static volatile int s_depth = 0;
    if (s_depth++ > 0) {
        // Crashed while reporting: give up. Returning with the handler still installed would
        // re-run the faulting instruction forever, so fall back to the default action first.
        setHandler(sig, nullptr, 0);
        return;
    }

    const int fd = open("/data/switch-emu/logs/crash.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) {
        const auto* regs = reinterpret_cast<const uint64_t*>(static_cast<char*>(context) + kMcontextOffset);
        const uint64_t rip = regs[kRipIndex];
        const uint64_t rsp = regs[kRspIndex];
        const uint64_t address = *reinterpret_cast<const uint64_t*>(reinterpret_cast<char*>(info) + 24);
        const char* thread = ps4_sampler_thread_name();
        writeFormat(fd, "\n=== signal %d (code %d), fault address 0x%llx, thread %s\n", sig,
                    *reinterpret_cast<const int*>(reinterpret_cast<char*>(info) + 8),
                    static_cast<unsigned long long>(address), thread ? thread : "main (or unnamed)");
        writeFormat(fd, "rip 0x%llx%s elf 0x%llx, rsp 0x%llx, text at %p\n",
                    static_cast<unsigned long long>(rip), isCode(rip) ? "" : " (not eboot code)",
                    static_cast<unsigned long long>(toElf(rip)), static_cast<unsigned long long>(rsp),
                    static_cast<void*>(__text_start));
        for (int i = 0; i < 15; i++)
            writeFormat(fd, "%s 0x%llx%s", kRegNames[i], static_cast<unsigned long long>(regs[1 + i]),
                        i % 4 == 3 ? "\n" : "  ");
        writeAll(fd, "\ncode addresses on the stack (elf):\n");
        const auto* stack = reinterpret_cast<const uint64_t*>(rsp);
        // Only as far as the stack's mapping goes: a thread near the top of its stack has
        // nothing mapped 16 KiB above rsp.
        int words = 2048;
        void* map_start = nullptr;
        void* map_end = nullptr;
        uint32_t prot = 0;
        if (sceKernelQueryMemoryProtection(reinterpret_cast<void*>(rsp), &map_start, &map_end, &prot) == 0) {
            const uint64_t avail = (reinterpret_cast<uint64_t>(map_end) - rsp) / 8;
            if (avail < uint64_t(words))
                words = int(avail);
        }
        int found = 0;
        for (int i = 0; i < words && found < 48; i++) {
            if (isCode(stack[i])) {
                writeFormat(fd, "  [rsp+0x%x] 0x%llx\n", i * 8, static_cast<unsigned long long>(toElf(stack[i])));
                found++;
            }
        }
        close(fd);
    }
    ps4_trace_klog_flush(); // trace-klog-async: what was queued reaches the kernel log first
    if (traceFd() >= 0)
        writeAll(traceFd(), "crashed (see crash.log)\n");
    if (ps4_error_note_signal)
        ps4_error_note_signal(sig); // the restarted launcher says what happened
    if (ps4_status_crashed) {
        ps4_status_crashed();
        usleep(800 * 1000); // let the status screen show it before the system's error dialog
    }
    // Back to the launcher (or the next benchmark run) instead of leaving the user to close the
    // app; crash.log is written. If the restart doesn't happen, the system's crash report follows.
    if (ps4_menu_after_crash) {
        usleep(2500 * 1000);
        ps4_menu_after_crash();
    }

    // Back to the default action: returning re-executes the faulting instruction, which now
    // ends the process with the system's crash report.
    setHandler(sig, nullptr, 0);
    s_depth = 0;
}

// std::terminate (e.g. an uncaught exception): record what was thrown, then abort as usual.
[[noreturn]] void terminateHandler() {
    char message[512] = "std::terminate called";
    if (const std::type_info* type = abi::__cxa_current_exception_type()) {
        int status = 0;
        char* name = abi::__cxa_demangle(type->name(), nullptr, nullptr, &status);
        snprintf(message, sizeof(message), "uncaught exception %s", name ? name : type->name());
        // e.g. vk::Exception's what() names the VkResult.
        try {
            throw;
        } catch (const std::exception& e) {
            const size_t len = strlen(message);
            snprintf(message + len, sizeof(message) - len, ": %s", e.what());
        } catch (...) {
        }
    }
    const int fd = open("/data/switch-emu/logs/crash.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) {
        writeFormat(fd, "\n=== %s\n", message);
        close(fd);
    }
    ps4_trace_klog_flush();
    if (traceFd() >= 0)
        writeFormat(traceFd(), "%s\n", message);
    if (ps4_error_note_exception)
        ps4_error_note_exception(message); // (first: the abort's SIGABRT note then changes nothing)
    abort();
}

// Calling into a system library whose module isn't loaded kills the app with
// PRX_NOT_RESOLVED_FUNCTION - no signal, no crash.log (DolphinPS4 PlatformPS4.cpp, love-ps4).
// Linking against a library's stub is not enough: load each module Eden and SDL call into before
// any of their code runs (Eden).
void loadSystemModules() {
    struct Module {
        const char* name;
        uint32_t id;
        bool internal;
    };
    static constexpr Module modules[] = {
        {"SystemService", 0x80000010, true}, // ORBIS_SYSMODULE_INTERNAL_SYSTEM_SERVICE
        {"UserService", 0x80000011, true},   // ORBIS_SYSMODULE_INTERNAL_USER_SERVICE
        {"VideoOut", 0x80000022, true},      // ORBIS_SYSMODULE_INTERNAL_VIDEO_OUT
        {"AudioOut", 0x80000001, true},      // ORBIS_SYSMODULE_INTERNAL_AUDIOOUT
        {"Pad", 0x80000024, true},           // ORBIS_SYSMODULE_INTERNAL_PAD
        {"Net", 0x8000001C, true},           // ORBIS_SYSMODULE_INTERNAL_NET
        {"Random", 0x00BA, false},           // ORBIS_SYSMODULE_RANDOM (getentropy, ps4sup/stub.cpp)
    };
    for (const Module& m : modules) {
        const int result = m.internal ? static_cast<int>(sceSysmoduleLoadModuleInternal(m.id))
                                      : sceSysmoduleLoadModule(static_cast<uint16_t>(m.id));
        char line[96];
        snprintf(line, sizeof(line), "system module %s: %#x", m.name, static_cast<unsigned>(result));
        ps4_boot_trace(line);
    }
}

// The handler runs on its own stack, so a stack overflow is still reported (Eden).
alignas(16) char g_altStack[256 * 1024];

__attribute__((constructor(101))) void earlyInit() {
    stack_t ss{};
    ss.ss_sp = g_altStack;
    ss.ss_size = sizeof(g_altStack);
    ss.ss_flags = 0;
    const int alt = sigaltstack(&ss, nullptr);
    if (traceFd() >= 0)
        writeFormat(traceFd(), "crash handler alt stack: %d\n", alt);
    if (traceFd() >= 0)
        writeFormat(traceFd(), "static init (text at %p)\n", static_cast<void*>(__text_start));
    std::set_terminate(terminateHandler);
    const int signals[] = {kSigIll, kSigAbrt, kSigFpe, kSigBus, kSigSegv, kSigTrap, kSigEmt, kSigSys};
    for (int sig : signals)
        setHandler(sig, crashHandler, kSaSiginfo | kSaOnstack);

    loadSystemModules();
}

}  // namespace

// Appends "<what>: callers 0x.. 0x.." to the boot trace: code addresses found on the calling
// thread's stack (ELF addresses, symbolize like crash.log). A cheap "who calls this" without
// frame pointers; may include stale return addresses.
extern "C" void ps4_boot_trace(const char* stage);
extern "C" __attribute__((noinline)) void ps4_trace_callers(const char* what) {
    // Read from the stack pointer itself: walking past a local variable is undefined behaviour
    // the optimizer is free to drop (an earlier version printed nothing).
    const uint64_t* stack;
    asm volatile("mov %%rsp, %0" : "=r"(stack));
    // Only as far as the stack's mapping goes (as in the crash handler): near the top of a
    // thread's stack, 4 KiB above rsp may not be mapped.
    int words = 512;
    void* map_start = nullptr;
    void* map_end = nullptr;
    uint32_t prot = 0;
    const uint64_t sp = reinterpret_cast<uint64_t>(stack);
    if (sceKernelQueryMemoryProtection(const_cast<uint64_t*>(stack), &map_start, &map_end, &prot) == 0 &&
        reinterpret_cast<uint64_t>(map_end) > sp) {
        const uint64_t avail = (reinterpret_cast<uint64_t>(map_end) - sp) / 8;
        if (avail < uint64_t(words))
            words = int(avail);
    } else {
        words = int((((sp + 4096) & ~uint64_t(4095)) - sp) / 8);  // the current page only
    }
    char line[320];
    int len = snprintf(line, sizeof(line), "%s: callers", what);
    int found = 0;
    for (int i = 0; i < words && found < 10 && len < 280; i++) {
        if (isCode(stack[i])) {
            len += snprintf(line + len, sizeof(line) - len, " 0x%llx",
                            static_cast<unsigned long long>(toElf(stack[i])));
            found++;
        }
    }
    ps4_boot_trace(line);
}

extern "C" int32_t sceKernelDebugOutText(int32_t channel, const char* text, ...);

// 0.5.0 (agent W): the kernel-log copy of each boot-trace line.
// sceKernelDebugOutText costs ~25 ms a call on the PS4 (Zelda profile 153321: 401 of 405 GPU-thread
// samples under ps4_boot_trace sit on it), so every trace line from a hot thread is a ~25 ms
// stall: the GPU thread's 4-5 memory-report lines every 5 s froze presentation for ~115 ms
// (Pico Park's idle stutter), and game cores pay it for fault/arena lines. Default ON since the
// 0.5.0 A/B (Pico Park: 1 long frame gap instead of 19-31). Flag files:
//   trace-klog-sync   (off switch) the copy is made on the calling thread, as before 0.5.0
//   (default)         the copy is queued (ring of 256 lines, no malloc, a spinlock) and made by
//                     a writer thread; order is kept; when the ring is full the line is not
//                     copied (counted, reported). The file write stays synchronous, so
//                     boot-trace.log is complete and ordered whatever happens to the queue.
//                     ps4_trace_klog_flush() drains the queue on the calling thread (the crash
//                     and terminate handlers call it).
//   no-trace-klog     no kernel-log copy at all (wins over trace-klog-sync)
//   trace-klog-async  (the old opt-in file) ignored: same as the default
// The writer thread starts after the first 32 lines (not from static constructors / heap init);
// until then the copy is synchronous.
// 0.8.2 (agent K): the first 32 lines cost ~10 ms each (~300 ms of every start, launcher and game
// alike). Now they are queued too (the ring is static: no malloc, safe in static constructors) and
// the writer thread starts when SDL_AppInit calls ps4_trace_klog_start() (or after 32 lines, as
// before, if it never does). Off switch trace-klog-early-off: the 0.5.0 behaviour above. A crash
// before the writer runs still gets them out (the handlers call ps4_trace_klog_flush()); a hang
// before SDL_AppInit loses only their kernel-log copy (boot-trace.log has every line).
namespace {

constexpr int kKlogSlots = 256;
constexpr int kKlogLine = 1024; // the copy is cut here; the file keeps the whole line
char g_klogRing[kKlogSlots][kKlogLine];
std::atomic<unsigned> g_klogHead{0}; // next slot to write (producers, under the lock)
std::atomic<unsigned> g_klogTail{0}; // next slot to copy out (consumer, under the lock)
std::atomic_flag g_klogLock = ATOMIC_FLAG_INIT;
std::atomic<int> g_klogMode{-1};  // -1 unknown, 0 sync, 1 async, 2 off
std::atomic<int> g_klogWorker{0}; // 0 not started, 1 starting/running, 2 failed (stay sync)
std::atomic<unsigned> g_klogLines{0};
std::atomic<unsigned long long> g_klogDropped{0};
std::atomic<int> g_klogEarly{-1}; // 0.8.2: -1 unknown, 0 off (trace-klog-early-off), 1 on

bool klogTryLock(int spins) {
    for (int i = 0; spins < 0 || i < spins; i++) {
        if (!g_klogLock.test_and_set(std::memory_order_acquire))
            return true;
        if (i > 64)
            sched_yield();
    }
    return false;
}
void klogUnlock() {
    g_klogLock.clear(std::memory_order_release);
}

// Copies the '%'-free form of `line` (the kernel may treat the text as a format) into `out`.
void klogSanitize(const char* line, char* out, size_t size) {
    size_t k = 0;
    for (const char* c = line; *c && k + 1 < size; c++)
        out[k++] = *c == '%' ? '#' : *c;
    out[k] = 0;
}

// Takes the oldest queued line into `out`; false when empty (or the lock isn't had in `spins`).
bool klogPop(char* out, int spins) {
    if (!klogTryLock(spins))
        return false;
    const unsigned tail = g_klogTail.load(std::memory_order_relaxed);
    if (tail == g_klogHead.load(std::memory_order_relaxed)) {
        klogUnlock();
        return false;
    }
    memcpy(out, g_klogRing[tail % kKlogSlots], kKlogLine);
    g_klogTail.store(tail + 1, std::memory_order_relaxed);
    klogUnlock();
    return true;
}

void klogReportDropped() {
    const unsigned long long dropped = g_klogDropped.exchange(0);
    if (dropped != 0) {
        char note[128];
        snprintf(note, sizeof(note), "[trace] trace-klog-async: %llu lines not copied to the kernel log (queue full)\n",
                 dropped);
        sceKernelDebugOutText(0, note);
    }
}

void* klogWriter(void*) {
    static char line[kKlogLine];
    for (;;) {
        bool any = false;
        while (klogPop(line, -1)) {
            sceKernelDebugOutText(0, line);
            any = true;
        }
        if (any)
            klogReportDropped();
        usleep(5000);
    }
    return nullptr;
}

int klogMode() {
    int mode = g_klogMode.load(std::memory_order_relaxed);
    if (mode >= 0)
        return mode;
    struct stat st;
    mode = stat("/data/switch-emu/no-trace-klog", &st) == 0      ? 2
           : stat("/data/switch-emu/trace-klog-sync", &st) == 0 ? 0
                                                                 : 1; // 0.5.0: async by default
    g_klogMode.store(mode, std::memory_order_relaxed);
    return mode;
}

bool klogEarly() {
    int early = g_klogEarly.load(std::memory_order_relaxed);
    if (early < 0) {
        struct stat st;
        early = stat("/data/switch-emu/trace-klog-early-off", &st) == 0 ? 0 : 1;
        g_klogEarly.store(early, std::memory_order_relaxed);
    }
    return early == 1;
}

// Starts the writer thread once (async mode). If it can't start, the copy stays synchronous and
// anything already queued is copied out here.
void klogStartWriter() {
    int expected = 0;
    if (!g_klogWorker.compare_exchange_strong(expected, 1))
        return;
    pthread_t thread;
    if (pthread_create(&thread, nullptr, klogWriter, nullptr) != 0) {
        g_klogWorker.store(2);
        ps4_trace_klog_flush(); // what was queued so far, on this thread
    } else {
        pthread_detach(thread);
    }
}

// The kernel-log copy of one finished boot-trace line, per the mode above.
void klogCopy(const char* line) {
    const int mode = klogMode();
    if (mode == 2)
        return;
    const unsigned count = g_klogLines.fetch_add(1, std::memory_order_relaxed) + 1;
    if (mode == 1 && g_klogWorker.load(std::memory_order_acquire) == 0 && count > 32)
        klogStartWriter();
    const int worker = mode == 1 ? g_klogWorker.load(std::memory_order_acquire) : 2;
    if (worker == 1 || (worker == 0 && klogEarly())) {
        if (klogTryLock(-1)) {
            const unsigned head = g_klogHead.load(std::memory_order_relaxed);
            if (head - g_klogTail.load(std::memory_order_relaxed) >= unsigned(kKlogSlots)) {
                g_klogDropped.fetch_add(1, std::memory_order_relaxed);
            } else {
                klogSanitize(line, g_klogRing[head % kKlogSlots], kKlogLine);
                g_klogHead.store(head + 1, std::memory_order_relaxed);
            }
            klogUnlock();
            return;
        }
    }
    char klog_line[2048];
    klogSanitize(line, klog_line, sizeof(klog_line));
    sceKernelDebugOutText(0, klog_line);
}

}  // namespace

// Copies every queued kernel-log line out on the calling thread (crash, terminate, hang dumps).
// Bounded: gives up on a lock it can't get (e.g. this thread crashed holding it).
extern "C" void ps4_trace_klog_flush() {
    static char line[kKlogLine];
    while (klogPop(line, 100000))
        sceKernelDebugOutText(0, line);
}

// 0.8.2 (agent K): called first thing in SDL_AppInit (threads are safe there): starts the writer
// thread now instead of after the 32nd line, so the lines queued during static init go out.
// Does nothing with trace-klog-early-off, trace-klog-sync or no-trace-klog.
extern "C" void ps4_trace_klog_start() {
    if (klogMode() == 1 && klogEarly() && g_klogWorker.load(std::memory_order_acquire) == 0)
        klogStartWriter();
}

// Appends a line to /data/switch-emu/logs/boot-trace.log (startup milestones), prefixed with the
// seconds since the first trace line.
extern "C" int ps4_emutls_fast(void);  // emutls.c (1.1.0 emutls-fast)
extern "C" int ps4_memcpy128(void);    // dps4/ps4_string.c (1.1.0 memcpy-128)

extern "C" void ps4_boot_trace(const char* stage) {
    const int fd = traceFd();
    if (fd < 0)
        return;
    static timespec s_start;
    static bool s_started = false;
    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (!s_started) {
        s_start = now;
        s_started = true;
    }
    const double seconds = static_cast<double>(now.tv_sec - s_start.tv_sec) +
                           static_cast<double>(now.tv_nsec - s_start.tv_nsec) / 1e9;
    // One write per line, so lines from different threads don't interleave.
    // Room for the monitor's long lines; a cut line still ends with its newline (a truncated
    // monitor line used to run into the next one).
    char line[2048];
    const size_t length = strlen(stage);
    const bool newline = length == 0 || stage[length - 1] != '\n';
    // Free kernel-internal memory (pthread objects etc.; exhausting it kills the app without a
    // signal) and flexible memory, on every line (Eden).
    size_t internal_free = 0, flexible_free = 0;
    sceKernelInternalMemoryGetAvailableSize(&internal_free);
    sceKernelAvailableFlexibleMemorySize(&flexible_free);
    // Largest free block of direct memory: what's left for the GPU (RADV) after emulated DRAM.
    off_t dmem_at = 0;
    size_t dmem_free = 0;
    sceKernelAvailableDirectMemorySize(0, off_t(sceKernelGetDirectMemorySize()), 16 * 1024, &dmem_at,
                                       &dmem_free);
    const int written =
        snprintf(line, sizeof(line), "[%8.3f] [int %zu KiB, flex %zu MiB, dmem %zu MiB] %s%s",
                 seconds, internal_free >> 10, flexible_free >> 20, dmem_free >> 20, stage,
                 newline ? "\n" : "");
    if (written >= static_cast<int>(sizeof(line)))
        line[sizeof(line) - 2] = '\n';
    // The file first (synchronous: complete and ordered even after a crash), then the kernel-log
    // copy (GoldHEN streams it on port 3232: it still gets out when file writes are what's stuck),
    // on this thread or a writer thread (0.5.0 trace-klog-async, see klogCopy).
    writeAll(fd, line);
    const bool first = g_klogMode.load(std::memory_order_relaxed) < 0;
    klogCopy(line);
    if (first) {
        const int mode = klogMode();
        ps4_boot_trace(mode == 2   ? "trace: 0.5.0 kernel-log copy of trace lines off (no-trace-klog)"
                       : mode == 0 ? "trace: 0.5.0 kernel-log copy of trace lines on the calling thread (trace-klog-sync)"
                       : klogEarly()
                           ? "trace: 0.5.0 kernel-log copy of trace lines async (default; off: trace-klog-sync); "
                             "0.8.2 early lines queued, writer thread from SDL_AppInit on (off: trace-klog-early-off)"
                           : "trace: 0.5.0 kernel-log copy of trace lines async (default; off: trace-klog-sync); "
                             "0.8.2 early lines queued off (trace-klog-early-off): writer thread after the first 32 lines");
        ps4_boot_trace(ps4_emutls_fast()
                           ? "tls: 1.1.0 emutls-fast on (thread_local lookups without pthread_getspecific; off: emutls-fast-off)"
                           : "tls: 1.1.0 emutls-fast off (flag file emutls-fast-off)");
        ps4_boot_trace(ps4_memcpy128()
                           ? "libc: 1.1.0 memcpy-128 on (bulk copies in 128-bit SSE, 64 bytes a loop; off: memcpy-128-off)"
                           : "libc: 1.1.0 memcpy-128 off (flag file memcpy-128-off)");
    }
    if (ps4_status_push) {
        char shown[200];
        snprintf(shown, sizeof(shown), "[%6.1f] %s", seconds, stage);
        ps4_status_push(shown);
    }
}
