// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.8.0 (agent H): finding a USB drive - see usb_drive.h.

#include "usb_drive.h"

#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>

#include <cstdio>
#include <cstring>
#include <string>

extern "C" void ps4_boot_trace(const char* stage);

namespace usb_drive {

bool IsDirectory(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// Entries in a folder ("." and ".." not counted; stops at 100), or -1 if it can't be opened.
int CountEntries(const std::string& path, int& error) {
    DIR* dir = opendir(path.c_str());
    if (!dir) {
        error = errno;
        return -1;
    }
    int n = 0;
    while (dirent* entry = readdir(dir)) {
        if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0 && ++n >= 100)
            break;
    }
    closedir(dir);
    return n;
}

} // namespace usb_drive

std::string ps4_usb_find(const char* folder, bool create) {
    using namespace usb_drive;
    // Outside the sandbox (/mnt/usbN) first, then inside it (/usbN).
    static const char* const kBases[] = {"/mnt/usb", "/usb"};
    static const char* const kParents[] = {"/mnt", "/"};
    std::string found, missing;
    for (int b = 0; b < 2; b++) {
        struct stat parent;
        const bool have_parent = stat(kParents[b], &parent) == 0;
        for (int i = 0; i < 8; i++) {
            const std::string drive = kBases[b] + std::to_string(i);
            struct stat st;
            if (stat(drive.c_str(), &st) != 0) {
                missing += (missing.empty() ? "" : " ") + drive + "(" + std::to_string(errno) + ")";
                continue;
            }
            int open_error = 0;
            const int entries = S_ISDIR(st.st_mode) ? CountEntries(drive, open_error) : -1;
            const bool other_device = have_parent && st.st_dev != parent.st_dev;
            const bool empty_mount_point = entries <= 0 && st.st_size == 0 && (st.st_mode & 0222) == 0;
            const bool mounted = S_ISDIR(st.st_mode) && !empty_mount_point &&
                                 (other_device || entries > 0 || st.st_size > 0);
            std::string result;
            if (!found.empty()) {
                result = "not needed";
            } else if (!mounted) {
                result = "no drive";
            } else {
                const std::string target = drive + "/" + folder;
                if (IsDirectory(target)) {
                    found = drive;
                    result = std::string(folder) + " there";
                } else if (!create) {
                    result = std::string("no ") + folder;
                } else if (mkdir(target.c_str(), 0777) == 0 || IsDirectory(target)) {
                    found = drive;
                    result = std::string(folder) + " made";
                } else {
                    result = std::string("can't make ") + folder + " (errno " + std::to_string(errno) + " " +
                             strerror(errno) + ")";
                }
            }
            char line[400];
            snprintf(line, sizeof(line),
                     "usb: %s: mode %o, size %lld, device %s parent's, %d entries%s -> %s", drive.c_str(),
                     unsigned(st.st_mode & 07777), (long long)st.st_size, other_device ? "differs from" : "same as",
                     entries, entries < 0 ? (" (opendir errno " + std::to_string(open_error) + ")").c_str() : "",
                     result.c_str());
            ps4_boot_trace(line);
        }
    }
    if (!missing.empty())
        ps4_boot_trace(("usb: not visible to the app (errno): " + missing).c_str());
    ps4_boot_trace(found.empty() ? (std::string("usb: no USB drive found for ") + folder).c_str()
                                 : ("usb: using " + found + " for " + folder).c_str());
    return found;
}

// 0.8.3 (agent U): games on a USB drive - see usb_drive.h.

#include <strings.h>
#include <time.h>

#include <algorithm>
#include <mutex>

namespace usb_drive {

std::mutex g_games_mutex;
std::vector<Ps4UsbGame> g_games;
bool g_games_scanned = false;

bool GamesOff() {
    static int cache = -1;
    if (cache < 0) {
        struct stat st;
        cache = stat("/data/switch-emu/usb-games-off", &st) == 0 ? 1 : 0;
        ps4_boot_trace(cache ? "library: 0.8.3 usb-games OFF (usb-games-off)"
                             : "library: 0.8.3 usb-games on (off: usb-games-off)");
    }
    return cache == 1;
}

bool IsGameFile(const char* name) {
    const char* dot = strrchr(name, '.');
    if (name[0] == '.' || !dot)
        return false; // (also macOS's "._Game.nsp" shadow files)
    for (const char* ext : {".nsp", ".xci", ".nro", ".nso", ".nca"})
        if (strcasecmp(dot, ext) == 0)
            return true;
    return false;
}

long long NowMs() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

} // namespace usb_drive

std::vector<Ps4UsbGame> ps4_usb_games_scan() {
    using namespace usb_drive;
    std::vector<Ps4UsbGame> games;
    if (!GamesOff()) {
        constexpr int kMaxFiles = 500;
        constexpr long long kBudgetMs = 1500;
        static const char* const kBases[] = {"/mnt/usb", "/usb"};
        static const char* const kFolders[] = {"/omni-station/games/", "/switch-emu/games/"};
        const long long start = NowMs();
        std::string where;
        bool capped = false;
        for (int b = 0; b < 2 && !capped; b++) {
            for (int i = 0; i < 8 && !capped; i++) {
                const std::string drive = kBases[b] + std::to_string(i);
                if (!IsDirectory(drive))
                    continue;
                for (const char* folder : kFolders) {
                    const std::string dir_path = drive + folder;
                    DIR* dir = opendir(dir_path.c_str());
                    if (!dir)
                        continue;
                    int here = 0;
                    while (dirent* entry = readdir(dir)) {
                        if (int(games.size()) >= kMaxFiles || NowMs() - start > kBudgetMs) {
                            capped = true;
                            break;
                        }
                        if (!IsGameFile(entry->d_name))
                            continue;
                        const std::string path = dir_path + entry->d_name;
                        struct stat st;
                        if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
                            continue;
                        const std::string file = entry->d_name;
                        if (std::any_of(games.begin(), games.end(), [&](const Ps4UsbGame& g) { return g.file == file; }))
                            continue; // (the same name on an earlier drive or folder)
                        games.push_back({file, path});
                        here++;
                    }
                    closedir(dir);
                    where += " " + dir_path + "(" + std::to_string(here) + ")";
                    if (capped)
                        break;
                }
            }
        }
        char line[600];
        snprintf(line, sizeof(line), "library: usb games: %d in %lld ms%s%s", int(games.size()), NowMs() - start,
                 capped ? " (capped)" : "", where.empty() ? " - no games folder on a USB drive" : where.c_str());
        ps4_boot_trace(line);
    }
    std::lock_guard lock(g_games_mutex);
    g_games = games;
    g_games_scanned = true;
    return games;
}

std::string ps4_usb_game_path(const std::string& file) {
    using namespace usb_drive;
    {
        std::lock_guard lock(g_games_mutex);
        if (g_games_scanned) {
            for (const Ps4UsbGame& g : g_games)
                if (g.file == file)
                    return g.path;
            return "";
        }
    }
    for (const Ps4UsbGame& g : ps4_usb_games_scan())
        if (g.file == file)
            return g.path;
    return "";
}
