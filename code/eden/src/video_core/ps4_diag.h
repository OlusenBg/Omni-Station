// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// PS4 build only: rendering diagnostics written to their own file,
// /data/switch-emu/logs/diag.log, so they don't get lost in (or truncated with) emulator.log.
// Used by the Odyssey-eyes texture diagnostics (diag-textures, tex-null, tex-dump: see
// docs/DEVELOPMENT.md). Everything here runs on the GPU thread.

#pragma once

#ifdef __OPENORBIS__

#include <cstdio>
#include <string>
#include <string_view>

#include "common/common_types.h"

namespace VideoCommon::PS4Diag {

/// Appends text to /data/switch-emu/logs/diag.log (started afresh by the first write of a run),
/// up to 8 MiB per run. Flushed at once, so a crash or kill keeps what was written.
inline void Write(std::string_view text) {
    static std::FILE* file = nullptr;
    static bool failed = false;
    static size_t written = 0;
    constexpr size_t limit = 8u << 20;
    if (failed || written >= limit) {
        return;
    }
    if (!file) {
        file = std::fopen("/data/switch-emu/logs/diag.log", "w");
        if (!file) {
            failed = true;
            return;
        }
    }
    std::fwrite(text.data(), 1, text.size(), file);
    written += text.size();
    if (written >= limit) {
        static constexpr std::string_view full = "diag.log: 8 MiB written, the rest of this run is dropped\n";
        std::fwrite(full.data(), 1, full.size(), file);
    }
    std::fflush(file);
}

/// A flag file that may be created, edited or deleted while a game runs: Poll() re-reads it on its
/// first call and then every `interval` calls (draws), and returns whether it exists. Text()
/// holds its contents from the last read; Changed() is true once after they changed.
class LiveFlag {
public:
    explicit LiveFlag(const char* path_, u32 interval_ = 4096) : path{path_}, interval{interval_} {}

    bool Poll() {
        if (calls++ % interval != 0) {
            return present;
        }
        std::string new_text;
        bool now_present = false;
        if (std::FILE* const f = std::fopen(path, "r")) {
            now_present = true;
            char buffer[1024];
            size_t got;
            while ((got = std::fread(buffer, 1, sizeof(buffer), f)) > 0 && new_text.size() < 16384) {
                new_text.append(buffer, got);
            }
            std::fclose(f);
        }
        if (now_present != present || new_text != text) {
            changed = true;
        }
        present = now_present;
        text = std::move(new_text);
        return present;
    }

    [[nodiscard]] const std::string& Text() const noexcept {
        return text;
    }

    bool Changed() noexcept {
        const bool result = changed;
        changed = false;
        return result;
    }

private:
    const char* path;
    u32 interval;
    u32 calls = 0;
    bool present = false;
    bool changed = false;
    std::string text;
};

/// Splits on spaces, commas, tabs and line breaks.
template <typename Func>
void ForEachWord(std::string_view text, Func&& func) {
    size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && std::string_view{" ,\t\r\n"}.find(text[i]) != std::string_view::npos) {
            ++i;
        }
        size_t j = i;
        while (j < text.size() && std::string_view{" ,\t\r\n"}.find(text[j]) == std::string_view::npos) {
            ++j;
        }
        if (j > i) {
            func(text.substr(i, j - i));
        }
        i = j;
    }
}

} // namespace VideoCommon::PS4Diag

#endif
