// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// 1.1.0 (agent BB): gpu-wake-trim - skip kernel calls on the GPU thread when nobody needs them.
//
// On the PS4 a condition-variable notify or a mutex lock/unlock is a libkernel call even when no
// thread waits (see common/ps4_fast_lock.h). In Odyssey (profile-110b d14-smo) the GPU emulation
// thread spent ~1.9% of its time in condition_variable::notify_all from Scheduler::DispatchWork
// (every 8 draws, even while the Vulkan worker was busy and not waiting), ~0.5% locking the
// sync-request mutex in GPU::TickWork after every draw (the request list is almost always
// empty), and was woken once per command chunk the worker took while it waited in
// Scheduler::WaitWorker at every Present (it only waits for the queue to become empty).
//
// With the flag on:
// - Scheduler::DispatchWork notifies only when the worker is waiting (a count kept under the
//   queue mutex); the worker notifies only when its pop left the queue empty and the GPU thread
//   waits in WaitWorker. Same lock, same predicates, so no wake-up can be lost (and the
//   vk-freeze-guard 5 ms re-checks stay as a safety net).
// - GPU::TickWork reads an atomic count of queued sync requests first and returns at once when
//   it is 0 (each request is followed by a GPUTickCommand that runs TickWork again, so a request
//   queued while it was looking is still run).
// The commands recorded, their order and every submission are unchanged.
//
// Flag: /data/switch-emu/gpu-wake-trim-off (host builds: EDEN_GPU_WAKE_TRIM_OFF=1) restores the
// previous behaviour exactly. Read once.

#include <cstdlib>
#include <sys/stat.h>

extern "C" __attribute__((weak)) void ps4_boot_trace(const char* line); // externals/ps4sup/crashlog.cpp

namespace VideoCommon {

inline bool GpuWakeTrimEnabled() {
    static const bool on = [] {
#ifdef __OPENORBIS__
        struct stat st;
        const bool off = stat("/data/switch-emu/gpu-wake-trim-off", &st) == 0;
#else
        const char* e = std::getenv("EDEN_GPU_WAKE_TRIM_OFF");
        const bool off = e != nullptr && e[0] == '1';
#endif
        if (ps4_boot_trace)
            ps4_boot_trace(off ? "gpu: 1.1.0 gpu-wake-trim off"
                               : "gpu: 1.1.0 gpu-wake-trim on: the Vulkan worker and the GPU thread wake each other "
                                 "only when the other one waits (off: gpu-wake-trim-off)");
        return !off;
    }();
    return on;
}

} // namespace VideoCommon
