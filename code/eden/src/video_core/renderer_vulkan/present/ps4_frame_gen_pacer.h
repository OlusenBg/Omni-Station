// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// 1.1.0 (agent BF) "Smooth frames" pacing logic, kept free of Vulkan and of the PS4 SDK so that the
// host test (src/tools/frame-gen-test) runs this exact code with a fake clock.
//
// Two parts (research/frame-gen/REPORT.md, "mbox2"):
//  Gate (GPU thread, once per real frame): arm only after the game has held a steady 25-58 fps for
//    2 s with no loading gap; disarm on drops, gaps, unsteadiness or memory pressure. It also says
//    whether the history image should exist (armed, or disarmed for under 10 s and no pressure),
//    and keeps it away for 30 s after memory pressure.
//  Decide (VulkanPresent thread, once per real frame): show a generated frame between real frame
//    k-1 and k only if every earlier flip is already on screen (it then takes the next vblank and
//    real frame k the one after: exactly one vblank later than without it, never more), there is
//    time for it before that vblank, and real frame k+1 is not already waiting. Otherwise it is
//    dropped. The game itself never waits for it.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace Vulkan::PS4FrameGen {

enum class Reason : int {
    None = 0,
    Warmup,     ///< less than 2 s of frames seen since the start (or since the last reset)
    FpsLow,     ///< under the minimum frame rate
    FpsHigh,    ///< over the maximum (a 60 fps game has nothing to fill)
    Unsteady,   ///< frame times vary too much (p90 / p10 of the frame intervals)
    LoadingGap, ///< a frame took 100 ms or more (loading, shader compile, pause)
    Pressure,   ///< memory pressure (alloc-guard, mem-guard2 short, out-of-memory relief)
    Cooldown,   ///< within 30 s of memory pressure or of a failed allocation
    NoMemory,   ///< the history image could not be allocated
    Steady,     ///< (armed) the gate passed
};

inline const char* ReasonText(Reason r) {
    switch (r) {
    case Reason::None:
        return "none";
    case Reason::Warmup:
        return "warming up";
    case Reason::FpsLow:
        return "frame rate too low";
    case Reason::FpsHigh:
        return "frame rate too high";
    case Reason::Unsteady:
        return "frame times unsteady";
    case Reason::LoadingGap:
        return "loading gap";
    case Reason::Pressure:
        return "memory pressure";
    case Reason::Cooldown:
        return "memory cooldown";
    case Reason::NoMemory:
        return "no memory for the history image";
    case Reason::Steady:
        return "steady";
    }
    return "?";
}

struct GateConfig {
    double min_fps = 25.0;          ///< arm at or above
    double max_fps = 58.0;          ///< ... and at or below
    double steady_ratio = 1.5;      ///< arm only if p90 interval <= ratio * p10 interval
    int64_t arm_window_us = 2000000; ///< the conditions must hold over this window
    int64_t gap_us = 100000;        ///< any interval this long: loading gap (disarm / no arm)
    double disarm_min_fps = 23.0;   ///< armed: disarm below (last 1 s)
    double disarm_max_fps = 59.0;   ///< ... or above
    double disarm_ratio = 2.0;      ///< ... or p90 / p10 above this (last 1 s)
    int64_t disarm_window_us = 1000000;
    int64_t cooldown_us = 30000000; ///< no arming for this long after pressure / allocation failure
    int64_t idle_free_us = 10000000; ///< disarmed this long: the history image goes away
    // 1.1.0 (agent BG) cadence rule: a game locked to vsync at a rate between two divisors of 60
    // (Metroid Dread at 36 fps = frames of 2, 2, 1 vblanks) has p90/p10 = 2 but is steady: every
    // frame time sits on a whole number of vblanks, only two neighbouring numbers occur, and their
    // mix does not drift. Such a window counts as steady too.
    bool cadence_rule = true;
    double vblank_us = 1e6 / 60.0;    ///< the game's vsync period (the emulated Switch display: 60 Hz)
    double cadence_tol = 0.25;        ///< on the grid: within this share of a vblank of a whole number
    double cadence_outliers = 0.05;   ///< share of frames allowed off the grid / outside the pair (min 1)
    double cadence_share_drift = 0.25; ///< arm: the long frames' share in the last 1 s vs over 2 s
};

struct WindowStats {
    int intervals = 0;
    bool covered = false; ///< the ring reaches back at least the whole window
    double fps = 0.0;
    double p10_us = 0.0, p90_us = 0.0;
    int64_t max_us = 0;
    // Cadence (agent BG): the frame times as whole vblanks.
    bool cadence = false;     ///< all but a few frames take cadence_lo or cadence_lo + 1 vblanks
    int cadence_lo = 0;       ///< the shorter of the two (1 = 16.7 ms)
    double long_share = 0.0;  ///< share of the frames in the pair that take cadence_lo + 1
    double Ratio() const {
        return p10_us > 0.0 ? p90_us / p10_us : 0.0;
    }
};

struct GateEvent {
    bool changed = false; ///< armed state changed in this call
    bool armed = false;
    Reason reason = Reason::None;
};

class Gate {
public:
    explicit Gate(const GateConfig& config_ = {}) : config{config_} {}

    /// One real frame was handed over for presentation at now_us. pressure: memory pressure now.
    GateEvent OnFrame(int64_t now_us, bool pressure) {
        Push(now_us);
        GateEvent ev{};
        const bool was = armed;
        if (pressure) {
            cooldown_until = now_us + config.cooldown_us;
            if (armed) {
                disarmed_at = now_us;
            }
            armed = false;
            resources_wanted = false;
            reason = Reason::Pressure;
        } else if (armed) {
            const Reason r = DisarmReason(now_us);
            if (r != Reason::None) {
                armed = false;
                reason = r;
                disarmed_at = now_us;
            }
        } else {
            Reason r = now_us < cooldown_until ? Reason::Cooldown : ArmReason(now_us);
            if (r == Reason::None && disarmed_at != 0 && now_us - disarmed_at < config.arm_window_us) {
                r = reason; // 2 s since the last disarm (no flapping at the edge of the gate)
            }
            if (r == Reason::None) {
                armed = true;
                resources_wanted = true;
                reason = Reason::Steady;
            } else {
                reason = r;
            }
        }
        if (!armed && resources_wanted && !pressure && now_us - disarmed_at >= config.idle_free_us) {
            resources_wanted = false;
        }
        ev.changed = armed != was;
        ev.armed = armed;
        ev.reason = reason;
        return ev;
    }

    /// The history image could not be allocated after arming: disarm and wait out the cooldown.
    void AllocationFailed(int64_t now_us) {
        armed = false;
        resources_wanted = false;
        reason = Reason::NoMemory;
        cooldown_until = now_us + config.cooldown_us;
    }

    bool Armed() const {
        return armed;
    }
    /// Whether the history image (and the rest) should exist now.
    bool ResourcesWanted() const {
        return resources_wanted;
    }
    Reason LastReason() const {
        return reason;
    }
    const GateConfig& Config() const {
        return config;
    }

    /// Frame-interval statistics over the last span_us (excluding intervals that start earlier).
    WindowStats Window(int64_t now_us, int64_t span_us) const {
        WindowStats s{};
        if (count < 2) {
            return s;
        }
        const int64_t from = now_us - span_us;
        std::array<int64_t, kRing> iv{};
        int n = 0;
        int64_t first_ts = 0;
        // Every interval that ends inside the window counts (a loading gap stays in the window
        // until its end is span_us old).
        for (size_t i = 1; i < count; i++) {
            const int64_t a = At(count - 1 - i);
            const int64_t b = At(count - i);
            if (b <= from) {
                s.covered = true;
                break;
            }
            iv[size_t(n++)] = b - a;
            first_ts = a;
            if (a <= from) {
                s.covered = true;
                break;
            }
        }
        if (!s.covered && count == kRing) {
            // The ring is full inside the window: more than kRing frames in span_us (very fast).
            s.covered = true;
        }
        s.intervals = n;
        if (n == 0) {
            return s;
        }
        const int64_t total = At(count - 1) - first_ts;
        s.fps = total > 0 ? double(n) * 1e6 / double(total) : 0.0;
        std::sort(iv.begin(), iv.begin() + n);
        s.p10_us = double(iv[size_t((n - 1) / 10)]);
        s.p90_us = double(iv[size_t((n - 1) - (n - 1) / 10)]);
        s.max_us = iv[size_t(n - 1)];
        Cadence(iv.data(), n, s);
        return s;
    }

    /// Forget the frame history (e.g. after the game was paused): the 2 s start again.
    void Reset() {
        count = 0;
        head = 0;
    }

private:
    static constexpr size_t kRing = 256;

    void Push(int64_t t) {
        ring[head] = t;
        head = (head + 1) % kRing;
        if (count < kRing) {
            count++;
        }
    }
    /// i-th oldest timestamp still in the ring (0 = oldest).
    int64_t At(size_t i) const {
        return ring[(head + kRing - count + i) % kRing];
    }

    /// Frame times as whole vblanks: the most common pair of neighbouring counts (1-6 vblanks) and
    /// how many frames fall outside it or off the grid (agent BG).
    void Cadence(const int64_t* iv, int n, WindowStats& s) const {
        if (!config.cadence_rule || n < 4 || config.vblank_us <= 0.0) {
            return;
        }
        constexpr int kMax = 6;
        std::array<int, kMax + 2> hist{};
        for (int i = 0; i < n; i++) {
            const double v = double(iv[i]) / config.vblank_us;
            const double m = std::floor(v + 0.5);
            if (m >= 1.0 && m <= double(kMax) && std::fabs(v - m) <= config.cadence_tol) {
                hist[size_t(m)]++;
            }
        }
        int best = 0, lo = 0;
        for (int m = 1; m < kMax; m++) {
            const int pair = hist[size_t(m)] + hist[size_t(m + 1)];
            if (pair > best) {
                best = pair;
                lo = m;
            }
        }
        if (best == 0) {
            return;
        }
        // A single count (steady 30 fps = all 2s) is its own pair: name it as the short one.
        if (hist[size_t(lo)] == 0) {
            lo++;
        }
        const int outliers = n - best;
        const int allowed = std::max(1, int(double(n) * config.cadence_outliers));
        s.cadence = outliers <= allowed;
        s.cadence_lo = lo;
        s.long_share = double(hist[size_t(lo + 1)]) / double(best);
    }

    /// Steady by the frame-time spread, or (cadence rule) by a vsync cadence.
    static bool SteadyBy(const WindowStats& s, double ratio) {
        return s.p90_us <= ratio * s.p10_us || s.cadence;
    }

    Reason ArmReason(int64_t now_us) const {
        const WindowStats s = Window(now_us, config.arm_window_us);
        if (!s.covered || s.intervals < 2) {
            return Reason::Warmup;
        }
        if (s.max_us >= config.gap_us) {
            return Reason::LoadingGap;
        }
        if (s.fps < config.min_fps) {
            return Reason::FpsLow;
        }
        if (s.fps > config.max_fps) {
            return Reason::FpsHigh;
        }
        if (!SteadyBy(s, config.steady_ratio)) {
            return Reason::Unsteady;
        }
        if (s.p90_us > config.steady_ratio * s.p10_us) {
            // Steady only by its cadence: the mix of short and long frames must not drift (the last
            // second against the whole window) and must be the same pair of vblank counts.
            const WindowStats last = Window(now_us, config.disarm_window_us);
            if (!last.cadence || last.cadence_lo != s.cadence_lo ||
                std::fabs(last.long_share - s.long_share) > config.cadence_share_drift) {
                return Reason::Unsteady;
            }
        }
        // The last second must also pass the disarm test, or the next frame would disarm again.
        return DisarmReason(now_us);
    }

    Reason DisarmReason(int64_t now_us) const {
        if (count >= 2 && At(count - 1) - At(count - 2) >= config.gap_us) {
            return Reason::LoadingGap;
        }
        const WindowStats s = Window(now_us, config.disarm_window_us);
        if (s.intervals < 2) {
            return Reason::None;
        }
        if (s.fps < config.disarm_min_fps) {
            return Reason::FpsLow;
        }
        if (s.fps > config.disarm_max_fps) {
            return Reason::FpsHigh;
        }
        if (!SteadyBy(s, config.disarm_ratio)) {
            return Reason::Unsteady;
        }
        return Reason::None;
    }

    GateConfig config;
    std::array<int64_t, kRing> ring{};
    size_t head = 0, count = 0;
    bool armed = false;
    bool resources_wanted = false;
    Reason reason = Reason::Warmup;
    int64_t cooldown_until = 0;
    int64_t disarmed_at = 0;
};

/// Why a generated frame was not shown (Show = it was).
enum class Drop : int {
    Show = 0,
    NotArmed,     ///< the gate is not armed (counted separately, not as a drop)
    NoHistory,    ///< the previous real frame is not in the history image yet (first frame after arming)
    FlipPending,  ///< an earlier flip is not on screen yet: the generated frame would push real k back 2 vblanks
    NextWaiting,  ///< real frame k+1 is already queued: the present thread must catch up
    StatusUnknown,///< the flip status could not be read
    TooLate,      ///< too close to the next vblank: the generated frame would miss it and push real k back 2
    Count
};

inline const char* DropText(Drop d) {
    switch (d) {
    case Drop::Show:
        return "shown";
    case Drop::NotArmed:
        return "not armed";
    case Drop::NoHistory:
        return "no history";
    case Drop::FlipPending:
        return "flip pending";
    case Drop::NextWaiting:
        return "next frame waiting";
    case Drop::StatusUnknown:
        return "flip status unknown";
    case Drop::TooLate:
        return "too close to the vblank";
    case Drop::Count:
        break;
    }
    return "?";
}

struct DecideInput {
    bool armed = false;         ///< gate armed and the resources match this frame
    bool history_valid = false; ///< the history image holds real frame k-1
    int pending_flips = -1;     ///< flips submitted but not yet on screen (-1: unknown)
    bool next_waiting = false;  ///< real frame k+1 is already in the present queue
    int64_t us_to_vblank = -1;  ///< time left until the next vblank (-1: phase unknown)
    int64_t gen_budget_us = 3000; ///< GPU + submit time a generated frame needs before that vblank
};

/// mbox2: show gen(k-1, k) only when it costs real frame k exactly one vblank and nothing more.
inline Drop Decide(const DecideInput& in) {
    if (!in.armed) {
        return Drop::NotArmed;
    }
    if (!in.history_valid) {
        return Drop::NoHistory;
    }
    if (in.pending_flips < 0) {
        return Drop::StatusUnknown;
    }
    if (in.pending_flips > 0) {
        return Drop::FlipPending;
    }
    if (in.next_waiting) {
        return Drop::NextWaiting;
    }
    // Real frame k alone would make the next vblank (or miss it as well); the generated frame must
    // be done by then, or it takes the vblank after and real k the one after that (+2).
    if (in.us_to_vblank >= 0 && in.us_to_vblank < in.gen_budget_us) {
        return Drop::TooLate;
    }
    return Drop::Show;
}

} // namespace Vulkan::PS4FrameGen
