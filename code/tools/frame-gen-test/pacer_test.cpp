// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the "Smooth frames" pacing logic (agent BF, 1.1.0): the exact Gate and Decide code
// the PS4 build uses (video_core/renderer_vulkan/present/ps4_frame_gen_pacer.h), driven by a fake
// clock and a model of the PS4 flip queue (as research/frame-gen/pacing_sim.py models it):
//  - VideoOut flips at 59.94 Hz: a flip is shown at the first vblank after its GPU work is done and
//    after the previous flip;
//  - 3 swap images: flip n+1 may be submitted only once flip n-1 is on screen
//    (Swapchain::WaitForImageOffScreenPS4); the present thread blocks there;
//  - 3 present Frames: the GPU thread's GetRenderFrame for real frame k needs frame k-3 released by
//    the present thread (it blocks there: that would hold the game back).
// Checked for every scenario: each real frame reaches the screen at most one vblank later than with
// frame generation off, and the GPU thread never waits for a Frame where it would not have waited
// with it off (= real fps unchanged). Run: ./run.sh

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <set>
#include <string>
#include <vector>

#include "video_core/renderer_vulkan/present/ps4_frame_gen_pacer.h"

using namespace Vulkan::PS4FrameGen;

namespace {

constexpr double V = 1000.0 / 59.94; // vblank period, ms
constexpr double COPY_MS = 0.3;      // GPU time of the real frame's copy into the swap image
double g_gen_ms = 1.5;               // GPU + submit time of a generated frame (blend; 3.0 = OF-lite estimate)
bool g_phase_known = true;           // the vblank phase is known (flip status time stamps)

int g_failures = 0;
#define CHECK(cond, ...)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            g_failures++;                                                                          \
            std::printf("  FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);                          \
            std::printf(__VA_ARGS__);                                                              \
            std::printf("\n");                                                                     \
        }                                                                                          \
    } while (0)

struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed * 2862933555777941757ULL + 3037000493ULL) {}
    double Uniform(double lo, double hi) {
        s = s * 6364136223846793005ULL + 1442695040888963407ULL;
        return lo + (hi - lo) * double(s >> 11) / double(1ULL << 53);
    }
};

/// Real frame ready times (ms) from a per-frame interval function, up to sim_ms.
std::vector<double> Frames(const std::function<double(int, double, Rng&)>& interval, double sim_ms, uint64_t seed) {
    Rng rng(seed);
    std::vector<double> out;
    double t = 0.0;
    for (int k = 0;; k++) {
        t += interval(k, t, rng);
        if (t > sim_ms)
            break;
        out.push_back(t);
    }
    return out;
}

std::function<double(int, double, Rng&)> Steady(double fps, double jitter = 0.05) {
    return [=](int, double, Rng& r) { return (1000.0 / fps) * (1.0 + r.Uniform(-jitter, jitter)); };
}

struct Flip {
    long slot;
    double content; // content time (ms) of the image
    bool gen;
    int real;       // real frame index
};

struct Result {
    std::vector<long> real_slot;     // vblank of each real frame (-1: none)
    std::vector<double> release;     // when the present thread released each real frame's Frame
    std::vector<Flip> flips;
    std::vector<bool> armed_at;      // gate armed when frame k was handed over
    int gens = 0;
    int drops[int(Drop::Count)] = {};
    int arm_events = 0, disarm_events = 0;
    std::vector<std::pair<double, Reason>> transitions;
};

struct FlipQueue {
    std::vector<Flip> flips;
    long last = -1;
    /// The present thread may submit the next flip once flip n-1 is on screen.
    double CanSubmitAt() const {
        return flips.size() < 2 ? 0.0 : double(flips[flips.size() - 2].slot) * V;
    }
    long Submit(double ready, double content, bool gen, int real) {
        const long slot = std::max(last + 1, long(std::ceil(ready / V)));
        last = slot;
        flips.push_back({slot, content, gen, real});
        return slot;
    }
    int PendingAt(double t) const {
        int n = 0;
        for (auto it = flips.rbegin(); it != flips.rend(); ++it) {
            if (double(it->slot) * V > t)
                n++;
            else
                break;
        }
        return n;
    }
};

/// Runs the present thread model. fg false: today's path. pressure(t): memory pressure at t.
Result Run(const std::vector<double>& T, bool fg, const GateConfig& cfg = {},
           const std::function<bool(double)>& pressure = nullptr) {
    Result r;
    const size_t n = T.size();
    r.real_slot.assign(n, -1);
    r.release.assign(n, 0.0);
    r.armed_at.assign(n, false);
    Gate gate(cfg);
    FlipQueue q;
    double present_free = 0.0;
    bool history_valid = false;
    for (size_t k = 0; k < n; k++) {
        // GPU thread: hands real frame k over at T[k] (the gate runs there).
        bool armed = false;
        if (fg) {
            const bool p = pressure && pressure(T[k]);
            const GateEvent ev = gate.OnFrame(int64_t(std::llround(T[k] * 1000.0)), p);
            if (ev.changed) {
                (ev.armed ? r.arm_events : r.disarm_events)++;
                r.transitions.push_back({T[k], ev.reason});
            }
            armed = ev.armed;
            if (!armed)
                history_valid = false; // re-arming starts with a fresh history copy
        }
        r.armed_at[k] = armed;
        // Present thread.
        double t = std::max(T[k], present_free);
        if (fg) {
            DecideInput in;
            in.armed = armed;
            in.history_valid = history_valid;
            in.pending_flips = q.PendingAt(t);
            in.next_waiting = k + 1 < n && T[k + 1] <= t;
            if (g_phase_known) {
                const double to_vblank = std::ceil(t / V) * V - t;
                in.us_to_vblank = int64_t(to_vblank * 1000.0);
            }
            in.gen_budget_us = int64_t(g_gen_ms * 1000.0);
            const Drop d = Decide(in);
            r.drops[int(d)]++;
            if (d == Drop::Show) {
                t = std::max(t, q.CanSubmitAt());
                q.Submit(t + g_gen_ms, k > 0 ? (T[k - 1] + T[k]) / 2 : T[k], true, int(k));
                r.gens++;
            }
        }
        t = std::max(t, q.CanSubmitAt());
        r.real_slot[k] = q.Submit(t + COPY_MS, T[k], false, int(k));
        if (fg && armed)
            history_valid = true;
        present_free = t;
        r.release[k] = t;
    }
    r.flips = q.flips;
    return r;
}

struct Metrics {
    double real_fps = 0, shown_fps = 0, judder = 0, gen_pct = 0, latency_ms = 0;
};

Metrics Measure(const std::vector<double>& T, const Result& r, double from_ms = 3000.0) {
    Metrics m;
    std::vector<Flip> f;
    for (const Flip& x : r.flips)
        if (double(x.slot) * V >= from_ms)
            f.push_back(x);
    if (f.size() < 10)
        return m;
    std::vector<double> screen;
    size_t si = 0;
    for (long v = f.front().slot; v <= f.back().slot; v++) {
        while (si + 1 < f.size() && f[si + 1].slot <= v)
            si++;
        screen.push_back(f[si].content);
    }
    std::vector<double> steps;
    for (size_t i = 1; i < screen.size(); i++)
        steps.push_back(screen[i] - screen[i - 1]);
    double mean = 0;
    for (double s : steps)
        mean += s;
    mean /= double(steps.size());
    double var = 0;
    for (double s : steps)
        var += (s - mean) * (s - mean);
    var /= double(steps.size());
    m.judder = mean > 0 ? std::sqrt(var) / mean * 100.0 : 0;
    const double dur = double(f.back().slot - f.front().slot) * V / 1000.0;
    std::set<double> distinct;
    int gens = 0;
    for (const Flip& x : f) {
        distinct.insert(x.content);
        gens += x.gen;
    }
    m.shown_fps = double(distinct.size()) / dur;
    m.gen_pct = 100.0 * gens / double(f.size());
    int frames = 0;
    double lat = 0;
    for (size_t k = 0; k < T.size(); k++)
        if (T[k] >= from_ms && r.real_slot[k] >= 0) {
            frames++;
            lat += double(r.real_slot[k]) * V - T[k];
        }
    m.latency_ms = frames ? lat / frames : 0;
    int real = 0;
    for (double t : T)
        real += t >= from_ms;
    m.real_fps = real / ((T.back() - from_ms) / 1000.0);
    return m;
}

/// The two promises: real frames at most one vblank later; the GPU thread never waits for a Frame
/// where it would not have waited anyway.
void CheckNeverHeld(const char* name, const std::vector<double>& T, const Result& off, const Result& fg) {
    int late = 0, blocked = 0, worst = 0;
    for (size_t k = 0; k < T.size(); k++) {
        const long d = fg.real_slot[k] - off.real_slot[k];
        worst = std::max(worst, int(d));
        if (d > 1)
            late++;
        if (k >= 3) {
            const bool off_waits = off.release[k - 3] > T[k];
            const bool fg_waits = fg.release[k - 3] > T[k];
            if (fg_waits && !off_waits)
                blocked++;
        }
    }
    if (g_phase_known) {
        CHECK(late == 0, "%s: %d real frames shown more than one vblank late (worst +%d)", name, late, worst);
    } else if (late) {
        std::printf("  note %s: %d of %zu real frames +2 vblanks (phase unknown)\n", name, late, T.size());
    }
    CHECK(worst <= 2, "%s: a real frame was %d vblanks late", name, worst);
    CHECK(blocked == 0, "%s: the GPU thread would wait for a Frame %d times", name, blocked);
}

void Table(const char* label, const std::vector<double>& T, const Result& off, const Result& fg) {
    const Metrics a = Measure(T, off), b = Measure(T, fg);
    std::printf("  %-24s off: real %5.1f shown %5.1f judder %4.0f%% lat %5.1f | mbox2: real %5.1f shown %5.1f judder "
                "%4.0f%% gen %3.0f%% lat %5.1f\n",
                label, a.real_fps, a.shown_fps, a.judder, a.latency_ms, b.real_fps, b.shown_fps, b.judder,
                b.gen_pct, b.latency_ms);
}

void SteadyScenario(double fps, double min_shown, double max_shown, bool expect_arm, double jitter = 0.05) {
    char name[64];
    std::snprintf(name, sizeof(name), "%.0f fps (%.0f%% jitter)", fps, jitter * 100);
    for (uint64_t seed = 1; seed <= 5; seed++) {
        const auto T = Frames(Steady(fps, jitter), 60000.0, seed);
        const Result off = Run(T, false), fg = Run(T, true);
        CheckNeverHeld(name, T, off, fg);
        const Metrics m = Measure(T, fg);
        if (expect_arm) {
            CHECK(fg.arm_events >= 1, "%s seed %llu: never armed", name, (unsigned long long)seed);
            CHECK(fg.disarm_events == 0, "%s seed %llu: disarmed %d times", name, (unsigned long long)seed,
                  fg.disarm_events);
            CHECK(m.shown_fps >= min_shown && m.shown_fps <= max_shown, "%s seed %llu: shown %.1f/s, expected %.0f-%.0f",
                  name, (unsigned long long)seed, m.shown_fps, min_shown, max_shown);
            // Armed within ~2 s (+ one frame) of the start.
            size_t first = 0;
            while (first < T.size() && !fg.armed_at[first])
                first++;
            CHECK(first < T.size() && T[first] <= 2000.0 + 2 * 1000.0 / fps + 1.0, "%s: armed only at %.0f ms", name,
                  first < T.size() ? T[first] : -1.0);
        } else {
            CHECK(fg.arm_events == 0 && fg.gens == 0, "%s seed %llu: armed %d times, %d generated", name,
                  (unsigned long long)seed, fg.arm_events, fg.gens);
        }
        CHECK(std::fabs(Measure(T, off).real_fps - m.real_fps) < 1e-9, "%s: real fps differs", name);
        if (seed == 1)
            Table(name, T, off, fg);
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc > 1)
        g_gen_ms = std::atof(argv[1]);
    if (argc > 2)
        g_phase_known = std::atoi(argv[2]) != 0;
    std::printf("frame-gen pacer test: vblank %.3f ms, generated frame GPU time %.1f ms, copy %.1f ms, vblank phase %s\n",
                V, g_gen_ms, COPY_MS, g_phase_known ? "known" : "unknown (the late check reports, not asserts)");

    std::printf("steady games (5 seeds each, 60 s):\n");
    SteadyScenario(30.0, 52.0, 61.0, true);
    SteadyScenario(36.0, 55.0, 61.0, true);
    SteadyScenario(24.0, 0, 0, false);  // under the 25 fps gate
    SteadyScenario(18.0, 0, 0, false);  // under the gate: nothing
    SteadyScenario(10.0, 0, 0, false);  // TotK: never arms
    SteadyScenario(60.0, 0, 0, false);  // 60 fps games: never arms
    SteadyScenario(29.0, 50.0, 61.0, true, 0.15); // Rabbids-like 27-30

    // 24 fps with a lowered gate: 2x = 48 shown/s.
    {
        GateConfig cfg;
        cfg.min_fps = 20.0;
        cfg.disarm_min_fps = 19.0;
        const auto T = Frames(Steady(24.0), 60000.0, 9);
        const Result off = Run(T, false), fg = Run(T, true, cfg);
        CheckNeverHeld("24 fps (gate lowered)", T, off, fg);
        const Metrics m = Measure(T, fg);
        CHECK(m.shown_fps > 41.0 && m.shown_fps < 49.0, "24 fps lowered gate: shown %.1f", m.shown_fps);
        Table("24 fps (gate at 20)", T, off, fg);
    }
    // 18 fps with a lowered gate (the logic itself at 18 fps: 2x = 36 shown/s, never held).
    {
        GateConfig cfg;
        cfg.min_fps = 15.0;
        cfg.disarm_min_fps = 14.0;
        const auto T = Frames(Steady(18.0), 60000.0, 7);
        const Result off = Run(T, false), fg = Run(T, true, cfg);
        CheckNeverHeld("18 fps (gate lowered)", T, off, fg);
        const Metrics m = Measure(T, fg);
        CHECK(m.shown_fps > 31.0 && m.shown_fps < 37.0, "18 fps lowered gate: shown %.1f", m.shown_fps);
        Table("18 fps (gate at 15)", T, off, fg);
    }
    // 10 fps with the gate forced open: the logic doubles and still never holds the game.
    {
        GateConfig cfg;
        cfg.min_fps = 5.0;
        cfg.disarm_min_fps = 4.0;
        cfg.gap_us = 400000;
        const auto T = Frames(Steady(10.0), 60000.0, 8);
        const Result off = Run(T, false), fg = Run(T, true, cfg);
        CheckNeverHeld("10 fps (gate forced)", T, off, fg);
        Table("10 fps (gate at 5)", T, off, fg);
    }

    // 1.1.0 (agent BG) cadence rule: vsync-locked games between two divisors of 60. Metroid Dread at
    // 36 fps: frame times of 2, 2, 1 emulated vblanks (16.67 ms, the Switch's 60 Hz), p90/p10 = 2.
    std::printf("vsync cadences (cadence rule):\n");
    {
        const double SV = 1000.0 / 60.0; // the game's (emulated) vblank
        struct Cad {
            const char* name;
            std::vector<int> pattern; // vblanks per frame, repeated
            double min_shown;
        };
        const Cad cads[] = {
            {"36 fps 2-2-1 (Dread)", {2, 2, 1}, 52.0},
            {"40 fps 2-1", {2, 1}, 52.0},
            {"45 fps 2-1-1", {2, 1, 1}, 55.0},
            {"24 fps 3-2 (gate 20)", {3, 2}, 40.0},
        };
        for (const Cad& c : cads) {
            GateConfig cfg;
            if (c.pattern[0] == 3) {
                cfg.min_fps = 20.0;
                cfg.disarm_min_fps = 19.0;
            }
            for (uint64_t seed = 1; seed <= 5; seed++) {
                const auto T = Frames(
                    [&](int k, double, Rng& r) {
                        return double(c.pattern[size_t(k) % c.pattern.size()]) * SV + r.Uniform(-1.5, 1.5);
                    },
                    60000.0, seed);
                const Result off = Run(T, false), fg = Run(T, true, cfg);
                CheckNeverHeld(c.name, T, off, fg);
                const Metrics m = Measure(T, fg);
                CHECK(fg.arm_events >= 1 && fg.disarm_events == 0, "%s seed %llu: armed %d, disarmed %d", c.name,
                      (unsigned long long)seed, fg.arm_events, fg.disarm_events);
                CHECK(m.shown_fps >= c.min_shown, "%s seed %llu: shown %.1f/s", c.name, (unsigned long long)seed,
                      m.shown_fps);
                CHECK(std::fabs(Measure(T, off).real_fps - m.real_fps) < 1e-9, "%s: real fps differs", c.name);
                if (seed == 1)
                    Table(c.name, T, off, fg);
            }
        }
        // Dread-like but the 1s and 2s come in random order (2/3 long): still a steady cadence.
        {
            const auto T = Frames([&](int, double, Rng& r) { return (r.Uniform(0, 1) < 2.0 / 3.0 ? 2 : 1) * SV +
                                                                      r.Uniform(-1.0, 1.0); },
                                  60000.0, 11);
            const Result off = Run(T, false), fg = Run(T, true);
            CheckNeverHeld("36 fps random 1/2", T, off, fg);
            CHECK(fg.arm_events >= 1, "36 fps random 1/2: never armed");
            Table("36 fps random 1/2", T, off, fg);
        }
        // 1, 2 and 3 vblanks mixed (no pair covers it): never arms.
        {
            const auto T = Frames([&](int k, double, Rng&) { return double(1 + k % 3) * SV; }, 30000.0, 12);
            const Result off = Run(T, false), fg = Run(T, true);
            CheckNeverHeld("1-2-3 vblanks", T, off, fg);
            CHECK(fg.arm_events == 0, "1-2-3 vblanks armed %d times", fg.arm_events);
        }
        // 36 fps cadence that drifts: 2 s of 2-2-1, then 2 s of 2-1-1-1 (share 2/3 -> 1/4), repeated.
        // The drift test only delays the first arming; once armed both mixes are fine for mbox2
        // (each long frame gets a generated one): the promises are what is checked.
        {
            const auto T = Frames(
                [&](int k, double t, Rng& r) {
                    static const int a[] = {2, 2, 1}, b[] = {2, 1, 1, 1};
                    const bool first = (int(t / 2000.0) & 1) == 0;
                    return double(first ? a[k % 3] : b[k % 4]) * SV + r.Uniform(-1.0, 1.0);
                },
                30000.0, 13);
            const Result off = Run(T, false), fg = Run(T, true);
            CheckNeverHeld("drifting cadence", T, off, fg);
            std::printf("  drifting cadence (2-2-1 <-> 2-1-1-1 every 2 s): %d arms, %d disarms, %d generated\n",
                        fg.arm_events, fg.disarm_events, fg.gens);
        }
        // With the rule off, Dread's cadence stays disarmed (BF's phase B behaviour).
        {
            GateConfig cfg;
            cfg.cadence_rule = false;
            const auto T = Frames([&](int k, double, Rng& r) { return double((k % 3) == 2 ? 1 : 2) * SV +
                                                                      r.Uniform(-1.0, 1.0); },
                                  30000.0, 14);
            const Result off = Run(T, false), fg = Run(T, true, cfg);
            CHECK(fg.arm_events == 0, "cadence rule off: Dread armed %d times", fg.arm_events);
        }
    }

    std::printf("unsteady inputs:\n");
    // Alternating 25/45 ms (avg ~28.6 fps, p90/p10 1.8): never arms.
    {
        const auto T = Frames([](int k, double, Rng&) { return (k & 1) ? 45.0 : 25.0; }, 30000.0, 1);
        const Result off = Run(T, false), fg = Run(T, true);
        CheckNeverHeld("alternating 25/45 ms", T, off, fg);
        CHECK(fg.arm_events == 0, "alternating 25/45 ms armed %d times", fg.arm_events);
        CHECK(fg.gens == 0, "alternating: %d generated", fg.gens);
        std::printf("  alternating 25/45 ms: armed %d times (gate reason: %s)\n", fg.arm_events,
                    fg.transitions.empty() ? "never armed" : ReasonText(fg.transitions.back().second));
    }
    // 30 fps with a 150-300 ms hitch every 3 s (loading / shader compile): disarms at each hitch and
    // re-arms only after 2 clean seconds.
    {
        const auto T = Frames(
            [](int k, double, Rng& r) {
                if (k > 0 && k % 90 == 0)
                    return r.Uniform(150.0, 300.0);
                return 33.37 * (1.0 + r.Uniform(-0.05, 0.05));
            },
            60000.0, 3);
        const Result off = Run(T, false), fg = Run(T, true);
        CheckNeverHeld("30 fps + hitches", T, off, fg);
        int bad = 0;
        double last_gap_end = -1e9;
        for (size_t k = 1; k < T.size(); k++) {
            if (T[k] - T[k - 1] >= 100.0) {
                last_gap_end = T[k];
                if (fg.armed_at[k])
                    bad++; // must disarm at the frame that ends the gap
            } else if (fg.armed_at[k] && T[k] - last_gap_end < 2000.0 - 1.0) {
                bad++; // re-armed less than 2 s after a gap
            }
        }
        CHECK(bad == 0, "hitches: armed across/too soon after a gap at %d frames", bad);
        CHECK(fg.arm_events >= 10, "hitches: re-armed only %d times", fg.arm_events);
        std::printf("  30 fps + hitch every 3 s: %d arms, %d disarms, %d generated\n", fg.arm_events, fg.disarm_events,
                    fg.gens);
    }
    // 30 fps for 10 s, then 15 fps: disarms within ~1 s of the drop; back to 30: re-arms.
    {
        const auto T = Frames(
            [](int, double t, Rng& r) {
                const double fps = (t > 10000.0 && t < 20000.0) ? 15.0 : 30.0;
                return (1000.0 / fps) * (1.0 + r.Uniform(-0.05, 0.05));
            },
            30000.0, 4);
        const Result off = Run(T, false), fg = Run(T, true);
        CheckNeverHeld("30 -> 15 -> 30 fps", T, off, fg);
        double disarm_at = -1, rearm_at = -1;
        for (auto& [t, reason] : fg.transitions) {
            if (t > 10000.0 && disarm_at < 0 && reason != Reason::Steady)
                disarm_at = t;
            if (t > 20000.0 && rearm_at < 0 && reason == Reason::Steady)
                rearm_at = t;
        }
        CHECK(disarm_at > 10000.0 && disarm_at < 11500.0, "drop: disarmed at %.0f ms", disarm_at);
        CHECK(rearm_at > 20500.0 && rearm_at < 23000.0, "recovery: re-armed at %.0f ms", rearm_at);
        std::printf("  30 -> 15 fps at 10 s: disarmed at %.0f ms; back to 30 at 20 s: re-armed at "
                    "%.0f ms\n",
                    disarm_at, rearm_at);
    }
    // 30 <-> 60 fps every 5 s (menus at 60): off at 60, on at 30.
    {
        const auto T = Frames(
            [](int, double t, Rng& r) {
                const double fps = (int(t / 5000.0) & 1) ? 59.94 : 30.0;
                return (1000.0 / fps) * (1.0 + r.Uniform(-0.03, 0.03));
            },
            40000.0, 5);
        const Result off = Run(T, false), fg = Run(T, true);
        CheckNeverHeld("30/60 fps switching", T, off, fg);
        int armed60 = 0;
        for (size_t k = 0; k < T.size(); k++)
            if ((int(T[k] / 5000.0) & 1) && T[k] - std::floor(T[k] / 5000.0) * 5000.0 > 1200.0 && fg.armed_at[k])
                armed60++;
        if (armed60)
            for (auto& [tt, reason] : fg.transitions)
                std::printf("    %.0f %s\n", tt, ReasonText(reason));
        CHECK(armed60 == 0, "60 fps stretches: armed at %d frames", armed60);
        CHECK(fg.arm_events >= 3, "30 fps stretches: armed %d times", fg.arm_events);
        std::printf("  30/60 fps every 5 s: %d arms, %d disarms\n", fg.arm_events, fg.disarm_events);
    }
    // Random frame times 20-50 ms (very unsteady): never held, never armed.
    {
        const auto T = Frames([](int, double, Rng& r) { return r.Uniform(20.0, 50.0); }, 30000.0, 6);
        const Result off = Run(T, false), fg = Run(T, true);
        CheckNeverHeld("random 20-50 ms", T, off, fg);
        CHECK(fg.arm_events == 0, "random 20-50 ms armed %d times", fg.arm_events);
    }
    // Random frame times with the gate forced open (any input): the pacing rule alone keeps both
    // promises.
    {
        GateConfig cfg;
        cfg.min_fps = 1;
        cfg.max_fps = 1000;
        cfg.steady_ratio = 100;
        cfg.disarm_min_fps = 0.5;
        cfg.disarm_max_fps = 2000;
        cfg.disarm_ratio = 1000;
        cfg.gap_us = 10000000;
        for (uint64_t seed = 1; seed <= 20; seed++) {
            const auto T = Frames([](int, double, Rng& r) { return r.Uniform(8.0, 70.0); }, 30000.0, seed);
            const Result off = Run(T, false), fg = Run(T, true, cfg);
            CheckNeverHeld("random 8-70 ms, gate open", T, off, fg);
        }
        std::printf("  random 8-70 ms with the gate forced open (20 seeds): checked\n");
    }

    std::printf("memory:\n");
    // Pressure at 8 s: disarm at once, history not wanted, no re-arm for 30 s.
    {
        Gate gate;
        int64_t t = 0;
        bool armed_before = false, wanted_after = true, rearmed_early = false, rearmed_late = false;
        for (int k = 0; k < 30 * 60; k++) {
            t += 33333;
            const bool p = t >= 8000000 && t < 8040000;
            const GateEvent ev = gate.OnFrame(t, p);
            if (t > 7000000 && t < 8000000)
                armed_before = armed_before || ev.armed;
            if (p)
                wanted_after = gate.ResourcesWanted();
            if (t > 8040000 && t < 37900000 && ev.armed)
                rearmed_early = true;
            if (t > 38000000 && ev.armed)
                rearmed_late = true;
        }
        CHECK(armed_before, "pressure: was not armed before");
        CHECK(!wanted_after, "pressure: history still wanted");
        CHECK(!rearmed_early, "pressure: re-armed within 30 s");
        CHECK(rearmed_late, "pressure: never re-armed after 30 s");
        std::printf("  pressure at 8 s: disarmed, history freed, re-armed after the 30 s cooldown\n");
    }
    // Disarmed by a drop: history kept for 10 s, then freed.
    {
        Gate gate;
        int64_t t = 0;
        int64_t freed_at = -1, disarmed_at = -1;
        for (int k = 0; k < 2000; k++) {
            t += t < 5000000 ? 33333 : 80000; // 30 fps, then 12.5 fps
            const GateEvent ev = gate.OnFrame(t, false);
            if (ev.changed && !ev.armed)
                disarmed_at = t;
            if (disarmed_at > 0 && freed_at < 0 && !gate.ResourcesWanted())
                freed_at = t;
        }
        CHECK(disarmed_at > 0 && freed_at - disarmed_at >= 10000000 && freed_at - disarmed_at < 10200000,
              "idle free: disarmed at %lld, freed at %lld", (long long)disarmed_at, (long long)freed_at);
        std::printf("  disarmed by a drop: history freed %.1f s later\n", double(freed_at - disarmed_at) / 1e6);
    }
    // Allocation failure: disarm, cooldown.
    {
        Gate gate;
        int64_t t = 0;
        bool failed = false, rearmed_early = false;
        for (int k = 0; k < 600; k++) {
            t += 33333;
            const GateEvent ev = gate.OnFrame(t, false);
            if (ev.changed && ev.armed && !failed) {
                gate.AllocationFailed(t);
                failed = true;
            } else if (failed && ev.armed) {
                rearmed_early = true;
            }
        }
        CHECK(failed && !rearmed_early && gate.LastReason() == Reason::Cooldown, "allocation failure: reason %s",
              ReasonText(gate.LastReason()));
    }

    // Decide truth table.
    {
        DecideInput in;
        CHECK(Decide(in) == Drop::NotArmed, "decide 1");
        in.armed = true;
        CHECK(Decide(in) == Drop::NoHistory, "decide 2");
        in.history_valid = true;
        CHECK(Decide(in) == Drop::StatusUnknown, "decide 3");
        in.pending_flips = 1;
        CHECK(Decide(in) == Drop::FlipPending, "decide 4");
        in.pending_flips = 0;
        in.next_waiting = true;
        CHECK(Decide(in) == Drop::NextWaiting, "decide 5");
        in.next_waiting = false;
        CHECK(Decide(in) == Drop::Show, "decide 6");
    }

    if (g_failures) {
        std::printf("FAILED: %d checks\n", g_failures);
        return 1;
    }
    std::printf("all checks passed\n");
    return 0;
}
