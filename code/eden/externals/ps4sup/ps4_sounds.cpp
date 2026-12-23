// SPDX-FileCopyrightText: Copyright 2026 PS4 Switch Emu
// SPDX-License-Identifier: GPL-3.0-or-later

// The app's own sounds (start screen, launcher, Home menu): synthesized on an audio port of their
// own, mixed from a few voices so they can overlap. The port is open only while menus show -
// ps4_sound_close() before a game starts its audio, and around the in-game Home menu.

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <thread>

#include "ps4_launcher.h"

extern "C" {
int32_t sceAudioOutInit();
int32_t sceAudioOutOpen(int32_t user, int32_t type, int32_t index, uint32_t frames, uint32_t rate, uint32_t format);
int32_t sceAudioOutOutput(int32_t handle, const void* data);
int32_t sceAudioOutClose(int32_t handle);
}

namespace {

constexpr uint32_t kFrames = 256; // 5.3 ms at 48 kHz
constexpr float kRate = 48000.0f, kTau = 6.28318530718f;

// One voice for every sound: a soft mallet - a sine with a little of its 4th partial (the
// "wood" of a marimba bar) that dies away faster than the note, a short attack (no click) and an
// exponential decay. Pitches come from E major (E, G#, B), so any two sounds overlapping agree.
float Tone(float t, float freq, float decay, float volume, float attack = 0.003f) {
    if (t < 0)
        return 0;
    const float env = std::min(1.0f, t / attack) * std::exp(-t / decay);
    const float wood = 0.16f * std::exp(-t / (decay * 0.3f)) * std::sin(kTau * 4 * freq * t);
    return volume * env * (std::sin(kTau * freq * t) + wood);
}

// A pad: a pure tone swelling in (attack seconds) and fading out (decay).
float Swell(float t, float freq, float attack, float decay, float volume) {
    if (t < 0)
        return 0;
    return volume * (1.0f - std::exp(-t / attack)) * std::exp(-t / decay) * std::sin(kTau * freq * t);
}

constexpr float kE4 = 329.63f, kB4 = 493.88f, kE5 = 659.25f, kGs5 = 830.61f, kB5 = 987.77f,
                kE6 = 1318.51f, kGs6 = 1661.22f, kB6 = 1975.53f, kE7 = 2637.02f;

// A sound's sample at time t (seconds), and whether it has ended.
float Sample(int sound, float t, bool& done) {
    done = false;
    switch (sound) {
    case kSoundMove: // a soft, high tick
        done = t > 0.04f;
        return Tone(t, kE7, 0.006f, 0.030f, 0.001f) + Tone(t, kE6, 0.010f, 0.020f, 0.001f);
    case kSoundToggle: // a light "tock"
        done = t > 0.08f;
        return Tone(t, kB5, 0.018f, 0.055f, 0.002f) + Tone(t, kB6, 0.008f, 0.020f, 0.001f);
    case kSoundConfirm: // select: up a fifth, quickly
        done = t > 0.22f;
        return Tone(t, kE6, 0.035f, 0.050f) + Tone(t - 0.045f, kB6, 0.050f, 0.050f);
    case kSoundBack: // down a fifth, a little lower and softer
        done = t > 0.22f;
        return Tone(t, kB5, 0.035f, 0.045f) + Tone(t - 0.045f, kE5, 0.050f, 0.045f);
    case kSoundMenuOpen: // the Home menu: three notes up
        done = t > 0.3f;
        return Tone(t, kE5, 0.04f, 0.045f) + Tone(t - 0.04f, kGs5, 0.045f, 0.045f) + Tone(t - 0.08f, kB5, 0.07f, 0.05f);
    case kSoundMenuClose: // ...and down
        done = t > 0.3f;
        return Tone(t, kB5, 0.04f, 0.045f) + Tone(t - 0.04f, kGs5, 0.045f, 0.045f) + Tone(t - 0.08f, kE5, 0.07f, 0.045f);
    case kSoundError: // two low, muted notes falling
        done = t > 0.45f;
        return Tone(t, kB4, 0.06f, 0.08f, 0.004f) + Tone(t - 0.13f, kE4, 0.09f, 0.08f, 0.004f);
    case kSoundStartup: { // the start screen: E major rising, ringing out over a soft chord
        done = t > 2.2f;
        const float notes[] = {kE5, kB5, kE6, kGs6};
        float v = 0;
        for (int i = 0; i < 4; i++)
            v += Tone(t - 0.12f * float(i), notes[i], 0.5f, 0.040f);
        for (const float f : {kE4, kB4, kGs5}) // the chord, swelling in under the last notes
            v += Swell(t - 0.3f, f, 0.35f, 0.7f, 0.022f);
        return v;
    }
    case kSoundLaunch: { // a game starts: a chord swells, a high note sparkles on top
        done = t > 1.3f;
        float v = 0;
        for (const float f : {kE5, kB5, kE6})
            v += Swell(t, f, 0.09f, 0.35f, 0.028f);
        return v + Tone(t - 0.16f, kB6, 0.25f, 0.035f) + Tone(t - 0.26f, kE7, 0.22f, 0.020f);
    }
    default:
        done = true;
        return 0;
    }
}

class Mixer {
public:
    void Open() {
        std::scoped_lock lk{mutex};
        if (port > 0)
            return;
        (void)sceAudioOutInit(); // already initialised is fine
        port = sceAudioOutOpen(0xFF /* system user */, 0 /* main */, 0, kFrames, 48000, 1 /* S16 stereo */);
        if (port <= 0)
            return;
        stop = false;
        thread = std::thread([this] { Run(); });
    }

    // Waits (up to a second) for the sounds playing to end, then closes the port.
    void Close() {
        std::scoped_lock lk{mutex};
        if (port <= 0)
            return;
        for (int i = 0; i < 100 && busy.load(); i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        stop = true;
        if (thread.joinable())
            thread.join();
        sceAudioOutClose(port);
        port = -1;
    }

    void Play(int sound) {
        for (auto& p : pending) {
            int expected = 0;
            if (p.compare_exchange_strong(expected, sound))
                return;
        }
    }

private:
    struct Voice {
        int sound = 0;
        uint32_t t = 0;
    };

    void Run() {
        int16_t block[kFrames * 2];
        Voice voices[4];
        while (!stop) {
            for (auto& p : pending) // new sounds take a free voice, or the oldest one
                if (const int s = p.exchange(0); s != 0) {
                    Voice* v = std::max_element(std::begin(voices), std::end(voices), [](const Voice& a, const Voice& b) {
                        return (a.sound == 0 ? UINT32_MAX : a.t) < (b.sound == 0 ? UINT32_MAX : b.t);
                    });
                    *v = Voice{s, 0};
                }
            bool any = false;
            for (uint32_t i = 0; i < kFrames; i++) {
                float mix = 0;
                for (auto& v : voices) {
                    if (v.sound == 0)
                        continue;
                    bool done = false;
                    mix += Sample(v.sound, float(v.t) / kRate, done);
                    v.t++;
                    if (done)
                        v.sound = 0;
                    else
                        any = true;
                }
                mix = std::tanh(mix * 1.5f) / 1.5f; // overlapping sounds never clip harshly
                block[i * 2] = block[i * 2 + 1] = int16_t(mix * 32767.0f);
            }
            busy = any;
            sceAudioOutOutput(port, block); // blocks until the port takes it: paces this loop
        }
        sceAudioOutOutput(port, nullptr);
    }

    std::mutex mutex;
    int32_t port = -1;
    std::thread thread;
    std::atomic<bool> stop{false}, busy{false};
    std::atomic<int> pending[4]{};
};

Mixer& GetMixer() {
    static Mixer mixer;
    return mixer;
}

} // namespace

extern "C" {

void ps4_sound_open() {
    GetMixer().Open();
}

void ps4_sound_play(int sound) {
    GetMixer().Play(sound);
}

void ps4_sound_close() {
    GetMixer().Close();
}

} // extern "C"
