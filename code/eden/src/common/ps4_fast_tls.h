// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// 0.5.0 (agent V): a per-thread pointer without emulated TLS, for the hot kernel paths.
//
// The PS4 build uses -femulated-tls (OpenOrbis), so every thread_local read is a call to
// __emutls_get_address (pthread_getspecific + an array lookup), and a thread_local with a dynamic
// initializer adds a guard check (another emutls read) before it. Zelda TotK gameplay profile
// (0.4.0): __emutls_get_address ~1.8% and the kernel's tls_data init wrapper ~0.3% of the game
// cores' wall time, mostly from KernelCore::GetCurrentEmuThread / GetCurrentHostThreadID.
//
// Here a thread is identified by its thread control block: on x86-64 FreeBSD (the PS4 kernel)
// and glibc, %fs points at the TCB and its first word is the TCB's own address, so
// `mov %fs:0, reg` gives a unique per-thread key in one load. A small table maps registered
// threads' keys to a pointer. A thread only ever writes its own slot, and only reads slots, so
// there is no locking; another thread's slot can't match its key. A thread MUST unregister before
// it exits (its TCB address may be reused by a later thread).
//
// Flag: /data/switch-emu/kernel-tls-fast (host builds: EDEN_KERNEL_TLS_FAST=1). Off: Get() always
// returns nullptr and callers use their thread_local as before.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <sys/stat.h>

namespace Common::FastTls {

constexpr std::size_t kSlots = 64; // CPU core threads + HLE service threads, with room

struct Slot {
    std::atomic<std::uintptr_t> key{0};
    void* value = nullptr;
};

inline Slot g_slots[kSlots];
inline std::atomic<bool> g_enabled{false}; // set by Init(), before any Register
inline std::atomic<unsigned> g_registered{0};
inline std::atomic<unsigned> g_full{0}; // registrations refused (table full)

#if defined(__x86_64__) && (defined(__OPENORBIS__) || defined(__linux__) || defined(__FreeBSD__))
#define EDEN_FAST_TLS_SUPPORTED 1
inline std::uintptr_t Self() noexcept {
    std::uintptr_t p;
    asm("mov %%fs:0, %0" : "=r"(p));
    return p;
}
#else
#define EDEN_FAST_TLS_SUPPORTED 0
inline std::uintptr_t Self() noexcept {
    return 0;
}
#endif

inline std::size_t Hash(std::uintptr_t key) noexcept {
    return std::size_t((key * 0x9E3779B97F4A7C15ull) >> 58) % kSlots; // 64 slots: top 6 bits
}

constexpr std::uintptr_t kTombstone = 1; // a removed entry (probe chains continue past it)
constexpr std::uintptr_t kReserved = 2;  // being claimed by a registering thread

/// The calling thread's registered pointer, or nullptr (not registered, or the flag is off).
inline void* Get() noexcept {
    if (!g_enabled.load(std::memory_order_relaxed))
        return nullptr;
    const std::uintptr_t self = Self();
    std::size_t i = Hash(self);
    for (std::size_t probe = 0; probe < kSlots; probe++, i = (i + 1) % kSlots) {
        const std::uintptr_t k = g_slots[i].key.load(std::memory_order_acquire);
        if (k == self)
            return g_slots[i].value;
        if (k == 0)
            return nullptr;
    }
    return nullptr;
}

/// Reads the flag once (first call). Returns whether the fast path is on.
inline bool Init() noexcept {
    static const bool on = [] {
#if EDEN_FAST_TLS_SUPPORTED
#ifdef __OPENORBIS__
        struct stat st;
        const bool f = stat("/data/switch-emu/kernel-tls-fast", &st) == 0;
#else
        const char* e = std::getenv("EDEN_KERNEL_TLS_FAST");
        const bool f = e != nullptr && e[0] == '1';
#endif
        return f && Self() != 0;
#else
        return false;
#endif
    }();
    g_enabled.store(on, std::memory_order_relaxed);
    return on;
}

/// Registers (or updates) the calling thread's pointer. No-op when the flag is off.
inline void Register(void* value) noexcept {
    if (!Init())
        return;
    const std::uintptr_t self = Self();
    std::size_t i = Hash(self);
    std::size_t reuse = kSlots;
    for (std::size_t probe = 0; probe < kSlots; probe++, i = (i + 1) % kSlots) {
        const std::uintptr_t k = g_slots[i].key.load(std::memory_order_acquire);
        if (k == self) { // already registered: update
            g_slots[i].value = value;
            return;
        }
        if (k == kTombstone && reuse == kSlots)
            reuse = i;
        if (k == 0)
            break;
    }
    // Not present: claim the first tombstone on the chain, else the empty slot that ended it
    // (or the next free one). CAS: other threads may be registering at the same time.
    for (std::size_t probe = 0; probe < kSlots; probe++) {
        const std::size_t at = reuse != kSlots && probe == 0 ? reuse : (Hash(self) + probe) % kSlots;
        std::uintptr_t k = g_slots[at].key.load(std::memory_order_acquire);
        if (k != 0 && k != kTombstone)
            continue;
        // Reserve the slot (CAS), fill in the value, then publish the key: a reader that sees
        // the key sees the value, and no other registering thread can take the slot meanwhile.
        if (g_slots[at].key.compare_exchange_strong(k, kReserved, std::memory_order_acquire, std::memory_order_relaxed)) {
            g_slots[at].value = value;
            g_slots[at].key.store(self, std::memory_order_release);
            g_registered.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    g_full.fetch_add(1, std::memory_order_relaxed);
}

/// Removes the calling thread's entry. Must be called by a registered thread before it exits.
inline void Unregister() noexcept {
    if (!g_enabled.load(std::memory_order_relaxed))
        return;
    const std::uintptr_t self = Self();
    std::size_t i = Hash(self);
    for (std::size_t probe = 0; probe < kSlots; probe++, i = (i + 1) % kSlots) {
        const std::uintptr_t k = g_slots[i].key.load(std::memory_order_acquire);
        if (k == self) {
            g_slots[i].key.store(kTombstone, std::memory_order_release);
            g_registered.fetch_sub(1, std::memory_order_relaxed);
            return;
        }
        if (k == 0)
            return;
    }
}

} // namespace Common::FastTls
