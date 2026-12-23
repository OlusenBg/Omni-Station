// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.8.2 (agent P): cuts to the fixed app-heap baseline found by heap-census (Metroid Dread,
// 0.8.2-dev4). Each cut is a flag file in /data/switch-emu/ (stat() once, cached by the caller in a
// static local, one "memory: 0.8.2 ..." trace line saying on/off). Non-PS4 builds keep upstream sizes.

#pragma once

#include <cstdarg>
#include <cstdio>
#include <cstdlib>

#ifdef __OPENORBIS__
#include <sys/stat.h>
extern "C" __attribute__((weak)) void ps4_boot_trace(const char* line); // externals/ps4sup/crashlog.cpp
#endif

namespace Common::PS4FixedMem {

/// printf-style line into the PS4 boot trace (no-op elsewhere). Short lines only (< 300 chars).
inline void Trace(const char* fmt, ...) {
#ifdef __OPENORBIS__
    if (!ps4_boot_trace) {
        return;
    }
    char line[320];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    ps4_boot_trace(line);
#else
    (void)fmt;
#endif
}

/// Default-ON cut `name`, turned off by the flag file /data/switch-emu/<name>-off. `what` says what
/// the cut does (goes into the trace line). Always false on non-PS4 builds (upstream sizes).
/// Callers cache the result: `static const bool on = FlagDefaultOn(...);`
inline bool FlagDefaultOn(const char* name, const char* what) {
#ifdef __OPENORBIS__
    char path[160];
    std::snprintf(path, sizeof(path), "/data/switch-emu/%s-off", name);
    struct stat st;
    const bool off = stat(path, &st) == 0;
    Trace("memory: 0.8.2 %s %s: %s", name, off ? "off (flag file found)" : "on (default; off: flag file)",
          what);
    return !off;
#else
    (void)name;
    (void)what;
    return false;
#endif
}

/// Default-OFF cut `name`, turned on by the flag file /data/switch-emu/<name>. Always false on
/// non-PS4 builds. Callers cache the result in a static local.
inline bool FlagOptIn(const char* name, const char* what) {
#ifdef __OPENORBIS__
    char path[160];
    std::snprintf(path, sizeof(path), "/data/switch-emu/%s", name);
    struct stat st;
    const bool on = stat(path, &st) == 0;
    Trace("memory: 0.8.2 %s %s: %s", name, on ? "on (flag file found)" : "off (default; on: flag file)", what);
    return on;
#else
    (void)name;
    (void)what;
    return false;
#endif
}

/// Opt-in number from the flag file /data/switch-emu/<name> (decimal text). Returns 0 when the
/// file is missing, empty or the value is outside [min_value, max_value]. PS4 only.
inline long FlagNumber(const char* name, long min_value, long max_value) {
#ifdef __OPENORBIS__
    char path[160];
    std::snprintf(path, sizeof(path), "/data/switch-emu/%s", name);
    std::FILE* f = std::fopen(path, "rb");
    if (!f) {
        return 0;
    }
    char buf[32] = {};
    const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);
    buf[n] = '\0';
    const long v = std::strtol(buf, nullptr, 10);
    if (v < min_value || v > max_value) {
        Trace("memory: 0.8.2 %s: value '%s' ignored (allowed %ld-%ld)", name, buf, min_value, max_value);
        return 0;
    }
    return v;
#else
    (void)name;
    (void)min_value;
    (void)max_value;
    return 0;
#endif
}

} // namespace Common::PS4FixedMem
