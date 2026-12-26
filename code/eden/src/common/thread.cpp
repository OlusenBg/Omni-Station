// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2013 Dolphin Emulator Project
// SPDX-FileCopyrightText: 2014 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <limits>
#include <string>
#include <thread>

#include "common/adpf.h"
#include "common/error.h"
#include "common/logging.h"
#include "common/assert.h"
#include "common/thread.h"
#ifdef __APPLE__
#include <mach/mach.h>
#elif defined(__HAIKU__)
#include <kernel/OS.h>
#elif defined(_WIN32)
#include <windows.h>
#include "common/string_util.h"
#include "common/windows/timer_resolution.h"
#else
#if defined(__FreeBSD__)
#include <sys/cpuset.h>
#include <sys/_cpuset.h>
#include <pthread_np.h>
// Compatibility with CPUset
#define cpu_set_t cpuset_t
#elif defined(__DragonFly__) || defined(__OpenBSD__) || defined(__Bitrig__)
#include <pthread_np.h>
#endif
#include <pthread.h>
#include <sched.h>
#endif

#ifndef _WIN32
#include <unistd.h>
#endif

#ifdef __linux__
#include <sys/resource.h>
#include <algorithm>

namespace {
constexpr int NICE_AUDIO = -16;
constexpr int NICE_URGENT_DISPLAY = -8;
constexpr int NICE_DISPLAY = -4;
constexpr int NICE_DEFAULT = 0;
constexpr int NICE_BACKGROUND = 10;

int LowestAllowedNice() {
    static const int lowest = [] {
        rlimit limit{};
        if (getrlimit(RLIMIT_NICE, &limit) != 0) {
            return 0;
        }
        if (limit.rlim_cur >= 40) {
            return -20;
        }
        return 20 - static_cast<int>(limit.rlim_cur);
    }();
    return lowest;
}

int NiceValueForPriority(Common::ThreadPriority priority) {
    const int wanted = [priority] {
        switch (priority) {
        case Common::ThreadPriority::Low: return NICE_BACKGROUND;
        case Common::ThreadPriority::Normal: return NICE_DEFAULT;
        case Common::ThreadPriority::High: return NICE_DISPLAY;
        case Common::ThreadPriority::VeryHigh: return NICE_URGENT_DISPLAY;
        case Common::ThreadPriority::Critical: return NICE_AUDIO;
        default: return NICE_DEFAULT;
        }
    }();
    return (std::max)(wanted, (std::min)(NICE_DEFAULT, LowestAllowedNice()));
}
} // Anonymous namespace
#endif

#ifdef __ANDROID__
#include <sys/utsname.h>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <vector>

namespace {
constexpr size_t ANDROID_MINIMUM_PERFORMANCE_CORES = 4;

// A core counts as a performance core while it is within this much of the fastest one.
constexpr s64 ANDROID_PERFORMANCE_CAPACITY_PERCENT = 50;

constexpr std::chrono::nanoseconds ANDROID_POLICY_POLL_INTERVAL = std::chrono::milliseconds{500};

enum class CoreGroup {
    Unrestricted,
    Performance,
    Efficiency,
};

struct ThreadPolicy {
    pid_t tid;
    CoreGroup group;
    s32 nice_value;
    bool has_nice;
};

struct CoreInfo {
    s64 weight;
    u64 midr;
    s32 cpu;
};

struct CpuTopologyState {
    std::mutex topology_mutex;
    cpu_set_t allowed{};
    cpu_set_t performance{};
    cpu_set_t efficiency{};
    bool separated = false;
    bool initialized = false;

    pid_t canary_tid = 0;
    cpu_set_t canary_mask{};
    bool canary_valid = false;

    std::atomic<s64> next_poll_ns{0};

    std::mutex policy_mutex;
    std::vector<ThreadPolicy> policies;
};

CpuTopologyState& State() {
    static CpuTopologyState* const state = new CpuTopologyState();
    return *state;
}

struct PolicyRegistration {
    ~PolicyRegistration() {
        const pid_t tid = gettid();
        ::Common::ADPF::RemoveCurrentThread();
        CpuTopologyState& state = State();
        std::scoped_lock lock{state.policy_mutex};
        std::erase_if(state.policies,
                      [tid](const ThreadPolicy& policy) { return policy.tid == tid; });
    }
};

thread_local PolicyRegistration t_policy_registration;

s32 PossibleCpuCount() {
    std::ifstream file("/sys/devices/system/cpu/possible");
    std::string list;
    if (file && std::getline(file, list) && !list.empty()) {
        s64 highest = -1;
        const char* cursor = list.c_str();
        while (*cursor != '\0') {
            char* end = nullptr;
            const s64 value = std::strtol(cursor, &end, 10);
            if (end == cursor) {
                break;
            }
            highest = (std::max)(highest, value);
            cursor = end;
            while (*cursor == '-' || *cursor == ',') {
                ++cursor;
            }
        }
        if (highest >= 0) {
            return static_cast<s32>((std::min<s64>)(highest + 1, CPU_SETSIZE));
        }
    }
    const s64 configured = sysconf(_SC_NPROCESSORS_CONF);
    if (configured > 0) {
        return static_cast<s32>((std::min<s64>)(configured, CPU_SETSIZE));
    }
    return static_cast<s32>((std::min<s64>)(std::thread::hardware_concurrency(), CPU_SETSIZE));
}

s64 ReadCpuScalar(s32 cpu, const char* node) {
    s64 value = 0;
    std::ifstream file("/sys/devices/system/cpu/cpu" + std::to_string(cpu) + "/" + node);
    if (!file || !(file >> value) || value <= 0) {
        return 0;
    }
    return value;
}

u64 ReadCpuMidr(s32 cpu) {
    u64 midr = 0;
    std::ifstream file("/sys/devices/system/cpu/cpu" + std::to_string(cpu) +
                       "/regs/identification/midr_el1");
    if (!file || !(file >> std::hex >> midr)) {
        return 0;
    }
    return midr;
}

std::vector<CoreInfo> CollectCores(const cpu_set_t& allowed, s32 total, const char* node,
                                   bool require_all) {
    std::vector<CoreInfo> cores;
    for (s32 cpu = 0; cpu < total; ++cpu) {
        if (!CPU_ISSET(cpu, &allowed)) {
            continue;
        }
        const s64 weight = ReadCpuScalar(cpu, node);
        if (weight <= 0) {
            if (require_all) {
                return {};
            }
            LOG_WARNING(Common, "Could not read {} for CPU {}, treating it as an efficiency core",
                        node, cpu);
            continue;
        }
        cores.push_back(CoreInfo{weight, ReadCpuMidr(cpu), cpu});
    }
    return cores;
}

bool WeightsAreUniform(const std::vector<CoreInfo>& cores) {
    return std::all_of(cores.begin(), cores.end(),
                       [&](const CoreInfo& core) { return core.weight == cores.front().weight; });
}

bool MidrsAreDistinct(const std::vector<CoreInfo>& cores) {
    return std::none_of(cores.begin(), cores.end(),
                        [](const CoreInfo& core) { return core.midr == 0; }) &&
           std::any_of(cores.begin(), cores.end(),
                       [&](const CoreInfo& core) { return core.midr != cores.front().midr; });
}

void ComputeTopologyLocked(CpuTopologyState& state) {
    state.initialized = true;
    state.separated = false;
    CPU_ZERO(&state.allowed);
    CPU_ZERO(&state.performance);
    CPU_ZERO(&state.efficiency);

    if (sched_getaffinity(getpid(), sizeof(state.allowed), &state.allowed) != 0) {
        LOG_WARNING(Common, "Could not query process CPU affinity: {}",
                    ::Common::GetLastErrorMsg());
        return;
    }

    const s32 total = PossibleCpuCount();
    auto cores = CollectCores(state.allowed, total, "cpu_capacity", true);
    if (cores.empty() || (WeightsAreUniform(cores) && MidrsAreDistinct(cores))) {
        auto by_frequency = CollectCores(state.allowed, total, "cpufreq/cpuinfo_max_freq", false);
        if (!by_frequency.empty()) {
            cores = std::move(by_frequency);
        }
    }
    if (cores.empty()) {
        LOG_WARNING(Common, "Could not determine CPU topology, thread placement is disabled");
        return;
    }

    if (WeightsAreUniform(cores)) {
        if (MidrsAreDistinct(cores)) {
            LOG_WARNING(Common, "CPU clusters differ but rank identically, thread placement is "
                                "disabled");
        } else {
            LOG_INFO(Common, "CPU cores are symmetric, thread placement is disabled");
        }
        return;
    }

    std::sort(cores.begin(), cores.end(), [](const CoreInfo& lhs, const CoreInfo& rhs) {
        if (lhs.weight != rhs.weight) {
            return lhs.weight > rhs.weight;
        }
        return lhs.cpu < rhs.cpu;
    });

    const s64 fastest = cores.front().weight;
    size_t taken = 0;
    for (const auto& core : cores) {
        const bool fast_enough =
            core.weight * 100 >= fastest * ANDROID_PERFORMANCE_CAPACITY_PERCENT;
        if (!fast_enough && taken >= ANDROID_MINIMUM_PERFORMANCE_CORES) {
            break;
        }
        CPU_SET(core.cpu, &state.performance);
        ++taken;
    }
    if (taken == 0) {
        return;
    }

    for (s32 cpu = 0; cpu < total; ++cpu) {
        if (CPU_ISSET(cpu, &state.allowed) && !CPU_ISSET(cpu, &state.performance)) {
            CPU_SET(cpu, &state.efficiency);
        }
    }

    state.separated = CPU_COUNT(&state.efficiency) > 0;
    LOG_INFO(Common, "CPU topology: {} performance cores, {} efficiency cores, separation {}",
             CPU_COUNT(&state.performance), CPU_COUNT(&state.efficiency),
             state.separated ? "enabled" : "unavailable");
}

void EnsureTopologyLocked(CpuTopologyState& state) {
    if (!state.initialized) {
        ComputeTopologyLocked(state);
    }
}

void RefreshTopologyLocked(CpuTopologyState& state) {
    if (!state.initialized) {
        ComputeTopologyLocked(state);
        return;
    }
    cpu_set_t current;
    CPU_ZERO(&current);
    if (sched_getaffinity(getpid(), sizeof(current), &current) != 0) {
        return;
    }
    if (std::memcmp(&current, &state.allowed, sizeof(current)) != 0) {
        ComputeTopologyLocked(state);
    }
}

bool ApplyCoreGroupLocked(CpuTopologyState& state, pid_t tid, CoreGroup group,
                          bool* gone = nullptr) {
    const bool restrict_group = group != CoreGroup::Unrestricted && state.separated;
    const cpu_set_t* mask = &state.allowed;
    if (restrict_group) {
        mask = group == CoreGroup::Performance ? &state.performance : &state.efficiency;
    }
    if (CPU_COUNT(mask) == 0) {
        return false;
    }
    if (sched_setaffinity(tid, sizeof(*mask), mask) != 0) {
        if (gone != nullptr && errno == ESRCH) {
            *gone = true;
            return false;
        }
        LOG_WARNING(Common, "Could not restrict thread {} to its core group: {}", tid,
                    ::Common::GetLastErrorMsg());
        return false;
    }
    return true;
}

bool KernelPreservesRequestedAffinity() {
    utsname info{};
    if (uname(&info) != 0) {
        return false;
    }
    s32 major = 0;
    s32 minor = 0;
    if (std::sscanf(info.release, "%d.%d", &major, &minor) != 2) {
        return false;
    }
    return major > 6 || (major == 6 && minor >= 2);
}

void SnapshotCanaryLocked(CpuTopologyState& state) {
    state.canary_valid = false;
    if (!state.separated) {
        return;
    }
    for (const auto& policy : state.policies) {
        if (policy.group == CoreGroup::Unrestricted) {
            continue;
        }
        cpu_set_t mask;
        CPU_ZERO(&mask);
        if (sched_getaffinity(policy.tid, sizeof(mask), &mask) != 0) {
            continue;
        }
        state.canary_tid = policy.tid;
        state.canary_mask = mask;
        state.canary_valid = true;
        return;
    }
}

bool DueForPoll(CpuTopologyState& state) {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    const s64 now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
    s64 next = state.next_poll_ns.load(std::memory_order_relaxed);
    if (now_ns < next) {
        return false;
    }
    return state.next_poll_ns.compare_exchange_strong(
        next, now_ns + ANDROID_POLICY_POLL_INTERVAL.count(), std::memory_order_relaxed);
}

ThreadPolicy& AcquirePolicyLocked(CpuTopologyState& state, pid_t tid) {
    for (auto& policy : state.policies) {
        if (policy.tid == tid) {
            return policy;
        }
    }
    return state.policies.emplace_back(ThreadPolicy{tid, CoreGroup::Unrestricted, 0, false});
}

void SetCurrentThreadCoreGroup(CoreGroup group) {
    const pid_t tid = gettid();
    (void)&t_policy_registration;

    CoreGroup effective = group;
    if (tid == getpid() && group != CoreGroup::Unrestricted) {
        LOG_WARNING(Common, "Refusing to place the main thread: the CPU topology is read from it");
        effective = CoreGroup::Unrestricted;
    }

    CpuTopologyState& state = State();
    std::scoped_lock topology_lock{state.topology_mutex};
    EnsureTopologyLocked(state);
    ApplyCoreGroupLocked(state, tid, effective);

    std::scoped_lock policy_lock{state.policy_mutex};
    AcquirePolicyLocked(state, tid).group = effective;
    if (!state.canary_valid) {
        SnapshotCanaryLocked(state);
    }
}

void RememberCurrentThreadNice(pid_t tid, s32 nice_value) {
    (void)&t_policy_registration;
    CpuTopologyState& state = State();
    std::scoped_lock lock{state.policy_mutex};
    ThreadPolicy& policy = AcquirePolicyLocked(state, tid);
    policy.nice_value = nice_value;
    policy.has_nice = true;
}
} // Anonymous namespace
#endif

#include "common/cpu_features.h"
#ifdef ARCHITECTURE_x86_64
#ifdef _MSC_VER
#include <intrin.h>
#else
#include <x86intrin.h>
#endif
#include "common/x64/rdtsc.h"
#endif

#ifdef __OPENORBIS__
extern "C" __attribute__((weak)) void ps4_sampler_register_thread(const char* name); // externals/ps4sup/sampler.cpp
extern "C" __attribute__((weak)) const char* ps4_sampler_thread_name();
extern "C" __attribute__((weak)) void ps4_boot_trace(const char* line); // externals/ps4sup/crashlog.cpp
extern "C" void* scePthreadSelf();
extern "C" int scePthreadGetprio(void* thread, int* priority);
extern "C" int scePthreadSetprio(void* thread, int priority);
extern "C" int scePthreadGetaffinity(void* thread, unsigned long long* mask);
extern "C" int scePthreadSetaffinity(void* thread, unsigned long long mask);
#include <sys/stat.h>
#include <atomic>
#include <cstdio>
#include <cstring>

// Launcher option "Pin threads to cores" (/data/switch-emu/pin-threads): the busiest threads each
// get a PS4 core of their own - the emulated CPU cores 0-3, the GPU thread 4, the Vulkan worker 5 -
// instead of the scheduler moving them around (or putting two on one core). Everything else is
// left alone. Only cores the thread may already use are taken.
static void PinPs4Thread(const char* name) {
    static const bool pin = [] {
        struct stat st;
        return stat("/data/switch-emu/pin-threads", &st) == 0;
    }();
    if (!pin || !name)
        return;
    int core = -1;
    if (strncmp(name, "CPUCore_", 8) == 0 && name[8] >= '0' && name[8] <= '3' && name[9] == 0)
        core = name[8] - '0';
    else if (strcmp(name, "GPU") == 0)
        core = 4;
    else if (strcmp(name, "VulkanWorker") == 0)
        core = 5;
    if (core < 0)
        return;
    void* const self = scePthreadSelf();
    unsigned long long allowed = 0;
    scePthreadGetaffinity(self, &allowed);
    const unsigned long long want = 1ULL << core;
    const int result = (allowed & want) ? scePthreadSetaffinity(self, want) : -1;
    if (ps4_boot_trace) {
        char line[128];
        snprintf(line, sizeof(line), "thread %s: pinned to core %d (allowed %#llx, result %#x)", name, core, allowed,
                 unsigned(result));
        ps4_boot_trace(line);
    }
}

// 0.5.0 (agent V), /data/switch-emu/core7-offload: PS4 games get six full cores (0-5, the
// default affinity 0x3f) and part of a seventh (core 6, shared with the system). Non-game service
// threads move to core 6 so they stop taking time slices on the cores the emulated CPUs (CPUCore_N),
// the GPU thread and the Vulkan worker run on. The flag file may hold words that add riskier
// groups (default: background threads only):
//   hle       HLE service threads (nvservices, vi, audio, FS, ...: on the guest's IPC path)
//   timing    HostTiming (CoreTiming events; precision matters)
//   vkworker  VulkanWorker and VulkanPresent (GPU submission)
//   all       all of the above
// Each move is logged with the kernel's answer; if the kernel refuses core 6 (affinity stays
// 0x3f) the threads keep their old cores.
namespace {
struct Core7Config {
    bool on = false, hle = false, timing = false, vkworker = false;
};
const Core7Config& Core7() {
    static const Core7Config config = [] {
        Core7Config c;
        std::FILE* const f = std::fopen("/data/switch-emu/core7-offload", "r");
        if (!f) {
            if (ps4_boot_trace)
                ps4_boot_trace("thread: core7-offload off");
            return c;
        }
        c.on = true;
        char text[128] = {};
        const size_t n = std::fread(text, 1, sizeof(text) - 1, f);
        std::fclose(f);
        text[n] = 0;
        const bool all = std::strstr(text, "all") != nullptr;
        c.hle = all || std::strstr(text, "hle") != nullptr;
        c.timing = all || std::strstr(text, "timing") != nullptr;
        c.vkworker = all || std::strstr(text, "vkworker") != nullptr;
        if (ps4_boot_trace) {
            char line[200];
            std::snprintf(line, sizeof(line),
                          "thread: core7-offload on: background threads to core 6%s%s%s", c.hle ? ", +hle" : "",
                          c.timing ? ", +timing" : "", c.vkworker ? ", +vkworker" : "");
            ps4_boot_trace(line);
        }
        return c;
    }();
    return config;
}

bool IsBackgroundServiceThread(const char* name) {
    static constexpr const char* kNames[] = {
        "KWorkerTaskManager", "GPUFencingThread", "TextureDecoder", "VkPipelineSerialization",
        "JoyconScanThread",   "JoyconInput",      "SDL_Vibration",  "PlayTimeReport",
        "TimeWorker",         "AudioManager",     "AudioRenderSystemManager", "DSP_AudioRenderer_Main",
        "DSP_OpusDecoder_Main", "DSP_OpusDecoder_Init", "cemuhookWorker", "am:EventObserver",
        "GCAdapter",          "ScanGCAdapter",
    };
    for (const char* n : kNames)
        if (std::strcmp(name, n) == 0)
            return true;
    return false;
}

bool Ps4Core6SwitchedOff(); // core6-off (at the start or made later), below

void MoveToCore7(const char* name) {
    constexpr unsigned long long kCore6 = 1ULL << 6;
    static std::atomic<bool> refused{false};
    if (refused.load(std::memory_order_relaxed))
        return;
    if (Ps4Core6SwitchedOff()) // 1.2.0 (agent BJ): the old opt-in offload obeys core6-off too
        return;
    void* const self = scePthreadSelf();
    unsigned long long before = 0, after = 0;
    scePthreadGetaffinity(self, &before);
    const int result = scePthreadSetaffinity(self, kCore6);
    scePthreadGetaffinity(self, &after);
    if (result != 0 || after != kCore6) {
        // Not allowed here: put the old mask back and stop trying (one line).
        if (after != before)
            scePthreadSetaffinity(self, before);
        refused.store(true, std::memory_order_relaxed);
    }
    if (ps4_boot_trace) {
        char line[200];
        std::snprintf(line, sizeof(line), "thread %s: core7-offload: cores %#llx -> %#llx (result %#x)%s", name, before,
                      after, unsigned(result), refused.load() ? ", core 6 refused: offload disabled" : "");
        ps4_boot_trace(line);
    }
}

void Core7Offload(const char* name) {
    const Core7Config& c = Core7();
    if (!c.on || !name)
        return;
    const bool move = IsBackgroundServiceThread(name) || (c.timing && std::strcmp(name, "HostTiming") == 0) ||
                      (c.vkworker && (std::strcmp(name, "VulkanWorker") == 0 || std::strcmp(name, "VulkanPresent") == 0));
    if (move)
        MoveToCore7(name);
}

// 1.1.0 (agent AJ): core placement, on by default (off switch /data/switch-emu/core-pin-off).
// The PS4 base/Slim has 8 Jaguar cores in two clusters of 4 (each cluster shares one L2 cache); an
// app gets cores 0-5 (affinity 0x3f), core 6 only with the CORE7 package (param.sfo ATTRIBUTE
// 0x00010000; the plain package's core7-offload test got 0x80020001 for core 6). The 1.1.0 profiles
// showed every thread on 0x3f: the 2-3 busy emulated CPU cores and the GPU thread shared cores 0-3
// with everything else while 4 and 5 were half idle. This table gives each busy thread a core of its
// own in cluster 0 and puts every other named thread on cores 4-5 (cluster 1).
//
// 1.1.0 (agent BD): core 6. At the first named thread one affinity call asks for core 6 and the old
// mask is put back (the "probe"); the answer is cached and logged. Allowed (CORE7 package) ->
// background work (kPs4BackgroundCores) may also run on core 6 and the shader builders get it too;
// refused (plain package, or an eboot-only update of one) -> exactly the placement as without it.
// Core 6 is shared with the system software, so only work that can wait goes there: nothing on the
// guest's timing path (emulated CPUs, GPU, VulkanWorker, HLE services, audio, HostTiming).
// Off switch: /data/switch-emu/core6-off (never asks for core 6). The old core6-on flag is gone.
//
// THE TABLE: change placements here. mask = PS4 cores (bit n = core n); kPs4AllCores = every core
// the app has (what threads had before, + core 6 when allowed). A named thread not in the table
// gets kPs4SharedCores. Core 6 is used only where a mask names it, and only when allowed.
// Threads that never call SetCurrentThreadName (main, Mesa/SDL internals) are not touched (1.2.0: except
// core6-off, which takes core 6 from the main thread, Ps4MainThreadStart); threads a
// placed thread creates inherit its mask (ffmpeg's decode workers inherit Host1x_NVDEC's).
constexpr unsigned long long kPs4Core6 = 0x40;
constexpr unsigned long long kPs4SharedCores = 0x30;                 // cores 4-5
constexpr unsigned long long kPs4BackgroundCores = 0x30 | kPs4Core6; // cores 4-6 (4-5 without core 6)
constexpr unsigned long long kPs4AllCores = 0;                       // the app's whole mask (+ core 6)
struct Ps4PlaceRule {
    const char* name; // exact thread name
    unsigned long long mask;
};
constexpr Ps4PlaceRule kPs4PlaceTable[] = {
    {"CPUCore_0", 1ULL << 0}, // emulated CPU cores 0-2: the busiest threads (70-97% each)
    {"CPUCore_1", 1ULL << 1},
    {"CPUCore_2", 1ULL << 2},
    {"CPUThread", 1ULL << 0}, // single-core mode: the one emulated CPU thread
    {"GPU", 1ULL << 3},       // GPU command thread (Odyssey 72-81%): same cluster as the CPU cores
    {"CPUCore_3", kPs4SharedCores}, // mostly idle guest core 3
    // Six low-priority shader builders: they build the disk shader cache on the loading screen,
    // before the emulated CPUs run, and that time scales with the cores they get (vk_pipeline_cache
    // GetTotalPipelineWorkers). In game they only take idle time, so they keep every core.
    {"VkPipelineBuilder", kPs4AllCores},
    // Work that can wait a few ms (core 6 when allowed; the system may take core 6 for a while):
    // texture transcoding/decoding (ASTC etc.), the pipeline cache writer, video decode (Host1x;
    // ffmpeg's workers inherit the mask) and slow polling threads. TotK: shader/texture workers were
    // ~15% of cores 4-5 (research/tiered-jit/REPORT.md).
    {"ImageTranscode", kPs4BackgroundCores},
    {"TextureDecoder", kPs4BackgroundCores},
    {"VkPipelineSerialization", kPs4BackgroundCores},
    {"Host1x_NVDEC", kPs4BackgroundCores},
    {"Host1x_VIC", kPs4BackgroundCores},
    {"KWorkerTaskManager", kPs4BackgroundCores},
    {"PlayTimeReport", kPs4BackgroundCores},
    {"TimeWorker", kPs4BackgroundCores},
    {"JoyconScanThread", kPs4BackgroundCores},
    {"ScanGCAdapter", kPs4BackgroundCores},
    {"SDL_Vibration", kPs4BackgroundCores},
};

struct Ps4PlaceConfig {
    bool on = false;
    bool core6 = false;                 // core 6 allowed (probe) and not switched off: use it
    bool core6_off = false;             // the core6-off flag was there at the first named thread
    unsigned long long app_mask = 0x3f; // the cores the app has (read once, before any pinning)
};

// 1.2.0 (agent BJ): core6-off created while the app runs. The launcher and the game are one process,
// and the placement config is read at the first named thread (~0.2 s after the app starts, in the
// launcher), so a core6-off made after that (FTP, a remote script's flag before "launch") was
// ignored for the whole game: dev25's "core6-off" TotK walk logged "core 6 in the app's mask: used".
// While core 6 is in use the flag is looked at again, at most every 2 s, when a thread is named;
// once it is there, core 6 is off for the rest of the process (new placements and the main thread;
// threads placed before keep their cores). Deleting the flag counts from the next app start.
std::atomic<void*> g_ps4_main_thread{nullptr}; // SDL_AppInit's thread (lives as long as the process)
std::atomic<unsigned long long> g_ps4_main_mask{0}; // its mask at the start (before core6-off), 0 = unknown
std::atomic<bool> g_ps4_core6_off_late{false};
std::atomic<long long> g_ps4_core6_next_check{0}; // steady-clock ms

// Takes core 6 out of the main thread's mask (threads it creates later inherit the mask).
void Ps4MainThreadDropCore6(const char* why) {
    void* const main_thread = g_ps4_main_thread.load(std::memory_order_acquire);
    if (!main_thread)
        return;
    unsigned long long before = 0, after = 0;
    if (scePthreadGetaffinity(main_thread, &before) != 0 || (before & kPs4Core6) == 0 || (before & ~kPs4Core6 & 0xff) == 0)
        return;
    const int result = scePthreadSetaffinity(main_thread, before & ~kPs4Core6 & 0xff);
    scePthreadGetaffinity(main_thread, &after);
    if (ps4_boot_trace) {
        char line[160];
        std::snprintf(line, sizeof(line), "thread main: core6-off (%s): cores %#llx -> %#llx (result %#x)", why, before,
                      after, unsigned(result));
        ps4_boot_trace(line);
    }
}

// True once core6-off is found after the start (see above). Only asked while core 6 is in use.
bool Ps4Core6OffLate() {
    if (g_ps4_core6_off_late.load(std::memory_order_relaxed))
        return true;
    const long long now = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count();
    long long next = g_ps4_core6_next_check.load(std::memory_order_relaxed);
    if (now < next || !g_ps4_core6_next_check.compare_exchange_strong(next, now + 2000))
        return false;
    struct stat st;
    if (stat("/data/switch-emu/core6-off", &st) != 0)
        return false;
    if (!g_ps4_core6_off_late.exchange(true)) {
        if (ps4_boot_trace)
            ps4_boot_trace("thread: core 6 not used from now on (flag core6-off made while the app runs; threads "
                           "placed before keep their cores until the app restarts)");
        Ps4MainThreadDropCore6("made while running");
    }
    return true;
}

const Ps4PlaceConfig& Ps4Place() {
    static const Ps4PlaceConfig config = [] {
        Ps4PlaceConfig c;
        struct stat st;
        c.on = stat("/data/switch-emu/core-pin-off", &st) != 0;
        const bool core6_off = stat("/data/switch-emu/core6-off", &st) == 0;
        // The first named thread has not been placed yet (this runs before its own placement), and
        // no thread was placed before it, so its mask is the app's. Threads created later inherit
        // their creator's mask, which is why every placement sets a mask from this one.
        void* const self = scePthreadSelf();
        unsigned long long mask = 0;
        if (scePthreadGetaffinity(self, &mask) == 0 && (mask & 0xff) != 0)
            c.app_mask = mask & 0xff;
        const unsigned long long raw_mask = c.app_mask; // (for the trace: before core6-off)
        // The core 6 probe: once, only when it could be used. -2 = not tried.
        int probe = -2;
        unsigned long long probe_after = 0;
        bool allowed = (c.app_mask & kPs4Core6) != 0; // already in the app's mask: nothing to ask
        if (c.on && !core6_off && !allowed) {
            probe = scePthreadSetaffinity(self, c.app_mask | kPs4Core6);
            scePthreadGetaffinity(self, &probe_after);
            allowed = probe == 0 && (probe_after & kPs4Core6) != 0;
            unsigned long long now = 0;
            scePthreadSetaffinity(self, c.app_mask); // put the old mask back whatever the answer
            scePthreadGetaffinity(self, &now);
            if (now != c.app_mask)
                allowed = false; // could not restore cleanly: stay away from core 6
        }
        c.core6_off = core6_off;
        c.core6 = c.on && allowed && !core6_off;
        if (!c.core6)
            c.app_mask &= ~kPs4Core6; // core6-off: not even through "all cores"
        if (ps4_boot_trace) {
            char line[240];
            char how[96];
            if (!c.on)
                std::snprintf(how, sizeof(how), "not tried (core-pin off)");
            else if (core6_off && ((raw_mask | g_ps4_main_mask.load()) & kPs4Core6) != 0)
                std::snprintf(how, sizeof(how), "in the app's mask (%#llx): not used (flag core6-off)",
                              raw_mask | g_ps4_main_mask.load());
            else if (core6_off)
                std::snprintf(how, sizeof(how), "not used (flag core6-off)");
            else if (probe == -2)
                std::snprintf(how, sizeof(how), "in the app's mask: used");
            else
                std::snprintf(how, sizeof(how), "%s (probe result %#x, mask %#llx)",
                              c.core6 ? "allowed: used" : "refused: not used", unsigned(probe), probe_after);
            const bool old_pin = stat("/data/switch-emu/pin-threads", &st) == 0;
            std::snprintf(line, sizeof(line), "thread: core-pin %s (flag core-pin-off), core 6 %s, app cores %#llx%s",
                          c.on ? "on" : "off", how, c.app_mask, c.on && old_pin ? ", pin-threads setting ignored" : "");
            ps4_boot_trace(line);
        }
        return c;
    }();
    return config;
}

bool Ps4Core6SwitchedOff() {
    const Ps4PlaceConfig& c = Ps4Place();
    return c.core6_off || (c.core6 && Ps4Core6OffLate());
}

// Returns true if the policy handled the thread (core-pin on), so the old pin-threads is skipped.
bool Ps4PlaceThread(const char* name) {
    const Ps4PlaceConfig& c = Ps4Place();
    if (!c.on)
        return false;
    if (!name)
        return true;
    static std::atomic<int> lines{0};
    constexpr int kMaxLines = 64; // Host1x threads come and go with videos

    unsigned long long want = kPs4SharedCores;
    for (const Ps4PlaceRule& rule : kPs4PlaceTable)
        if (std::strcmp(name, rule.name) == 0) {
            want = rule.mask;
            break;
        }
    // The cores this app may use (core 6 only when allowed). Never ask for a core the app doesn't
    // have: if none of the wanted cores is there (fewer cores than expected), the thread gets all
    // of the app's cores, as before.
    // 1.2.0 (agent BJ): core6-off made after the start also takes core 6 away here.
    const bool core6 = c.core6 && !Ps4Core6OffLate();
    const unsigned long long app = core6 ? c.app_mask : (c.app_mask & ~kPs4Core6);
    const unsigned long long usable = core6 ? (app | kPs4Core6) : app;
    unsigned long long target = want == kPs4AllCores ? usable : (want & usable);
    if (target == 0)
        target = app;

    void* const self = scePthreadSelf();
    unsigned long long before = 0, after = 0;
    scePthreadGetaffinity(self, &before);
    int result = scePthreadSetaffinity(self, target);
    scePthreadGetaffinity(self, &after);
    bool dropped6 = false;
    if ((result != 0 || after != target) && (target & kPs4Core6) && (target & ~kPs4Core6)) {
        // Core 6 passed the probe but not now: the same placement without it.
        dropped6 = true;
        target &= ~kPs4Core6;
        result = scePthreadSetaffinity(self, target);
        scePthreadGetaffinity(self, &after);
    }
    if (result != 0 && after != before) {
        scePthreadSetaffinity(self, before); // failed: leave the thread as it was
        scePthreadGetaffinity(self, &after);
    }
    if (ps4_boot_trace) {
        const int n = lines.fetch_add(1, std::memory_order_relaxed);
        if (n < kMaxLines) {
            char line[220];
            std::snprintf(line, sizeof(line), "thread %s: core-pin cores %#llx -> %#llx (wanted %#llx, result %#x%s)%s",
                          name, before, after, target, unsigned(result), dropped6 ? ", core 6 refused: dropped" : "",
                          result != 0 ? ": failed, left as it was" : "");
            ps4_boot_trace(line);
        } else if (n == kMaxLines) {
            ps4_boot_trace("thread: core-pin: more threads placed, lines stop here");
        }
    }
    return true;
}
} // namespace
#endif

namespace Common {

void Ps4MainThreadStart() {
#ifdef __OPENORBIS__
    // 1.2.0 (agent BJ): remembered for core6-off. With the flag there at the start, the main thread
    // leaves core 6 before it creates any thread, so unnamed threads (Mesa, SDL) stay off it too and
    // the first named thread sees the app's cores without core 6 (no probe, as on the plain package).
    void* const self = scePthreadSelf();
    unsigned long long mask = 0;
    if (scePthreadGetaffinity(self, &mask) == 0)
        g_ps4_main_mask.store(mask & 0xff);
    g_ps4_main_thread.store(self, std::memory_order_release);
    struct stat st;
    if (stat("/data/switch-emu/core6-off", &st) == 0)
        Ps4MainThreadDropCore6("flag at start");
#endif
}

void SetCurrentServiceThreadPlacement(const char* name) {
#ifdef __OPENORBIS__
    if (Core7().on && Core7().hle && name)
        MoveToCore7(name);
#else
    (void)name;
#endif
}

void SetCurrentThreadPriority(ThreadPriority new_priority) {
#ifdef _WIN32
    int windows_priority = [&]() {
        switch (new_priority) {
        case ThreadPriority::Low: return THREAD_PRIORITY_BELOW_NORMAL;
        case ThreadPriority::Normal: return THREAD_PRIORITY_NORMAL;
        case ThreadPriority::High: return THREAD_PRIORITY_ABOVE_NORMAL;
        case ThreadPriority::VeryHigh: return THREAD_PRIORITY_HIGHEST;
        case ThreadPriority::Critical: return THREAD_PRIORITY_TIME_CRITICAL;
        default: return THREAD_PRIORITY_NORMAL;
        }
    }();
    SetThreadPriority(GetCurrentThread(), windows_priority);
#elif defined(__HAIKU__)
    // TODO: We have priorities for 3D rendering applications - may help lavapipe?
    int priority = [&]() {
        switch (new_priority) {
        case ThreadPriority::Low: return B_LOW_PRIORITY;
        case ThreadPriority::Normal: return B_NORMAL_PRIORITY;
        case ThreadPriority::High: return B_DISPLAY_PRIORITY;
        case ThreadPriority::VeryHigh: return B_URGENT_DISPLAY_PRIORITY;
        case ThreadPriority::Critical: return B_URGENT_PRIORITY;
        default: return B_NORMAL_PRIORITY;
        }
    }();
    set_thread_priority(find_thread(NULL), priority);
#elif defined(__ANDROID__)
    const int nice_value = NiceValueForPriority(new_priority);
    const pid_t tid = gettid();
    if (setpriority(PRIO_PROCESS, static_cast<id_t>(tid), nice_value) != 0) {
        LOG_WARNING(Common, "Could not set thread nice value to {}: {}", nice_value,
                    GetLastErrorMsg());
        return;
    }
    RememberCurrentThreadNice(tid, nice_value);
#elif defined(__linux__)
    const int nice_value = NiceValueForPriority(new_priority);
    if (setpriority(PRIO_PROCESS, 0, nice_value) != 0) {
        LOG_DEBUG(Common, "Could not set thread nice value to {}: {}", nice_value,
                  GetLastErrorMsg());
    }
#elif defined(__OPENORBIS__)
    // The PS4's own priorities: 256 (highest) to 767 (lowest), applications at 700. The POSIX
    // path below maps "Critical" to the top of SCHED_OTHER's range, which on the PS4 may mean the
    // lowest priority; set the native value instead (and say what happened in the boot trace).
    static constexpr int kPs4Priority[] = {760, 700, 600, 520, 480}; // Low .. Critical
    const int priority = kPs4Priority[(std::min)(static_cast<u32>(new_priority), 4U)];
    void* const self = scePthreadSelf();
    int before = 0;
    scePthreadGetprio(self, &before);
    const int result = scePthreadSetprio(self, priority);
    int after = 0;
    scePthreadGetprio(self, &after);
    unsigned long long cores = 0;
    scePthreadGetaffinity(self, &cores);
    if (ps4_boot_trace) {
        char line[160];
        const char* name = ps4_sampler_thread_name ? ps4_sampler_thread_name() : nullptr;
        snprintf(line, sizeof(line), "thread %s: priority %d -> %d (asked %d, result %#x), cores %#llx",
                 name ? name : "?", before, after, priority, unsigned(result), cores);
        ps4_boot_trace(line);
    }
#else
    const s32 max_prio = sched_get_priority_max(SCHED_OTHER);
    const s32 min_prio = sched_get_priority_min(SCHED_OTHER);
    if (max_prio > min_prio) {
        const u32 level = (std::min)(static_cast<u32>(new_priority), 4U);
        sched_param params{};
        params.sched_priority =
            min_prio + static_cast<s32>(static_cast<u32>(max_prio - min_prio) * level) / 4;
        pthread_setschedparam(pthread_self(), SCHED_OTHER, &params);
    }
#endif
}



void SetCurrentThreadName(const char* name) {
#ifdef __OPENORBIS__
    if (ps4_sampler_register_thread)
        ps4_sampler_register_thread(name);
    // 1.1.0: core-pin (on by default) replaces the old pin-threads setting; core-pin-off brings it back.
    if (!Ps4PlaceThread(name))
        PinPs4Thread(name);
    Core7Offload(name);
#endif
#ifdef _MSC_VER
    // Sets the debugger-visible name of the current thread.
    if (auto pf = (decltype(&SetThreadDescription))(void*)GetProcAddress(GetModuleHandle(TEXT("KernelBase.dll")), "SetThreadDescription"); pf)
        pf(GetCurrentThread(), UTF8ToUTF16W(name).data()); // Windows 10+
    else
        ; // No-op
#elif  defined(__APPLE__)
    pthread_setname_np(name);
#elif defined(__HAIKU__)
    rename_thread(find_thread(NULL), name);
#elif defined(__Bitrig__) || defined(__DragonFly__) || defined(__FreeBSD__) || defined(__OpenBSD__)
    pthread_set_name_np(pthread_self(), name);
#elif defined(__NetBSD__)
    pthread_setname_np(pthread_self(), "%s", (void*)name);
#elif defined(__linux__) || defined(__CYGWIN__) || defined(__sun__) || defined(__glibc__) || defined(__managarm__)
    int ret = pthread_setname_np(pthread_self(), name);
    if (ret == ERANGE) {
        // Linux limits thread names to 15 characters and will outright reject any
        // attempt to set a longer name with ERANGE.
        char buf[16];
        size_t const len = std::min<size_t>(std::strlen(name), sizeof(buf) - 1);
        std::memcpy(buf, name, len);
        buf[len] = '\0';
        pthread_setname_np(pthread_self(), buf);
    }
#elif defined(_WIN32)
    // MinGW with the POSIX threading model does not support pthread_setname_np
    // See for reference
    // https://gitlab.freedesktop.org/mesa/mesa/-/blame/main/src/util/u_thread.c?ref_type=heads#L75
    (void)name;
#else
    pthread_setname_np(pthread_self(), name);
#endif
}

void SetCurrentThreadToPerformanceCores() {
#if defined(__ANDROID__)
    if (ADPF::AddCurrentThread(ADPF::Session::Render)) {
        SetCurrentThreadCoreGroup(CoreGroup::Unrestricted);
        return;
    }
    SetCurrentThreadCoreGroup(CoreGroup::Performance);
#endif
}

void SetCurrentThreadToEfficiencyCores() {
#if defined(__ANDROID__)
    if (ADPF::AddCurrentThread(ADPF::Session::Background)) {
        SetCurrentThreadCoreGroup(CoreGroup::Unrestricted);
        return;
    }
    SetCurrentThreadCoreGroup(CoreGroup::Efficiency);
#endif
}

void SetCurrentThreadToBackgroundWork() {
#if defined(__ANDROID__)
    ADPF::AddCurrentThread(ADPF::Session::Background);
    SetCurrentThreadCoreGroup(CoreGroup::Unrestricted);
#endif
}

void SetCurrentThreadToAllCores() {
#if defined(__ANDROID__)
    ADPF::RemoveCurrentThread();
    SetCurrentThreadCoreGroup(CoreGroup::Unrestricted);
#endif
}

void RefreshThreadPolicies() {
#if defined(__ANDROID__)
    CpuTopologyState& state = State();
    std::scoped_lock topology_lock{state.topology_mutex};
    RefreshTopologyLocked(state);

    std::scoped_lock policy_lock{state.policy_mutex};
    std::erase_if(state.policies, [&state](const ThreadPolicy& policy) {
        bool gone = false;
        if (policy.has_nice &&
            setpriority(PRIO_PROCESS, static_cast<id_t>(policy.tid), policy.nice_value) != 0 &&
            errno == ESRCH) {
            gone = true;
        }
        if (!gone) {
            ApplyCoreGroupLocked(state, policy.tid, policy.group, &gone);
        }
        return gone;
    });
    SnapshotCanaryLocked(state);
#endif
}

void PollThreadPolicies() {
#if defined(__ANDROID__)
    static const bool needed = !KernelPreservesRequestedAffinity();
    if (!needed) {
        return;
    }

    CpuTopologyState& state = State();
    if (!DueForPoll(state)) {
        return;
    }

    pid_t tid;
    cpu_set_t expected;
    {
        std::scoped_lock lock{state.topology_mutex};
        if (!state.canary_valid) {
            return;
        }
        tid = state.canary_tid;
        expected = state.canary_mask;
    }

    cpu_set_t current;
    CPU_ZERO(&current);
    if (sched_getaffinity(tid, sizeof(current), &current) == 0 &&
        std::memcmp(&current, &expected, sizeof(current)) == 0) {
        return;
    }
    RefreshThreadPolicies();
#endif
}

#ifdef ARCHITECTURE_x86_64
// On Linux and UNIX systems, a futex would nominally be used to cover the costs
// the idea is that it's intuitivelly cheaper to use a direct instruction as opposed to a full futex call
// the underlying libc++ implementation uses pthread_cond_timedwait which MAY invoke a futex
// Let's pretend the OS is too expensive to jump into, and avoid ANY context switches
// this should *IN THEORY* lower CPU usage while just waiting for stuff effectively
// For windows the minimal quanta resolution is about 500us, and normal CRT cond var is 1.5ms(?)
// so may as well avoid that too
// Let's just give ALL platforms the same mechanisms (almost) for when they have umonitor OR waitpkg
#ifdef __clang__
__attribute__((target("waitpkg,mwaitx")))
#elif defined(__GNUC__)
#pragma GCC target("waitpkg")
#pragma GCC target("mwaitx")
#endif
bool Event::WaitFor(const std::chrono::nanoseconds time) {
#ifdef _WIN32
    auto const start = Common::X64::FencedRDTSC();
    auto const& caps = Common::g_cpu_caps;
    [[maybe_unused]] auto const end = start + Common::g_wall_clock.NsToTicks(time);
    if (caps.monitorx) {
        while (true) {
            // Armed monitor, as per manual, MWAITX must be conditional if the condition isn't satisfied
            // to prevent a race condition.
            _mm_monitorx(reinterpret_cast<u64*>(std::addressof(is_set)), 0, 0);
            if (!is_set.load()) {
                // RDTSC may be fenced here due to atomic load
#ifdef _MSC_VER
                auto const now = __rdtsc();
#else
                auto const now = _rdtsc();
#endif
                if (end > now) {
                    u32 const cycles = std::min<u32>((std::numeric_limits<u32>::max)(), s64(end) - s64(now));
                    // See here: https://github.com/torvalds/linux/blob/948a64995aca6820abefd17f1a4258f5835c5ad9/arch/x86/lib/delay.c#L93
                    // MWAITX accepts a 32-bit input timer which determines the total number of cycles to wait for
                    // NOT THE TOTAL ABSOLUTE TSC VALUE, it's just a delta
                    // BIT[1] = use a timer
                    // Hint = 0: Use C1 state when sleepy (means slower wakeup but better savings)
                    _mm_mwaitx(1 << 1, 0u, cycles);
                    if (!is_set.load())
                        return false;
                } else
                    return false; //timeout
            }
            bool expected = true;
            if (is_set.compare_exchange_weak(expected, false, std::memory_order_release))
                return true;
        }
    } else if (caps.waitpkg) {
        // #UD If CPUID.7.0:ECX.WAITPKG[bit 5]=0.
        while (true) {
            _umonitor(std::addressof(is_set));
            if (!is_set.load() && !_umwait(0, end)) //umwait is absolute time!!!
                return false;
            bool expected = true;
            if (is_set.compare_exchange_weak(expected, false, std::memory_order_release))
                return true;
        }
    } else {
#ifdef _MSC_VER
        while (!is_set.load() && end > __rdtsc())
            Common::Windows::SleepForOneTick();
#else
        while (!is_set.load() && end > _rdtsc())
            Common::Windows::SleepForOneTick();
#endif
        if (is_set.load())
            Reset();
        return true;
    }
#else
    std::unique_lock lk{mutex};
    if (!condvar.wait_for(lk, time, [this] { return is_set.load(); }))
        return false;
    is_set = false;
    return true;
#endif
}
#else
bool Event::WaitFor(const std::chrono::nanoseconds time) {
#ifdef _WIN32
    auto const end = Common::g_wall_clock.GetTimeNS() + time;
    while (!is_set.load() && end > Common::g_wall_clock.GetTimeNS())
        Common::Windows::SleepForOneTick();
    if (is_set.load())
        Reset();
    return true;
#else
    std::unique_lock lk{mutex};
    if (!condvar.wait_for(lk, time, [this] { return is_set.load(); }))
        return false;
    is_set = false;
    return true;
#endif
}
#endif

} // namespace Common
