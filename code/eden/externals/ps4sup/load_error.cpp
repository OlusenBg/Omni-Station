// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.8.0 (agent H): the failed-load page and the library's unreadable mark - see load_error.h.

#include "load_error.h"
#include "ps4_text.h" // 0.9.0 (agent Y)
#include "usb_drive.h" // 0.8.3 (agent U): games on a USB drive

#include <strings.h>
#include <sys/stat.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

extern "C" {
void ps4_boot_trace(const char* stage);
void ps4_error_note_load(const char* what); // error_screen.cpp
}

namespace load_error {

constexpr const char* kTitles = "/data/switch-emu/titles/";
constexpr const char* kGames = "/data/switch-emu/games/";
constexpr const char* kProdKeys = "/data/switch-emu/keys/prod.keys";
constexpr int kSystemErrorLoader = 7;                       // Core::SystemResultStatus::ErrorLoader
constexpr int kSystemErrorFiles = 3, kSystemErrorFont = 4;  // ErrorSystemFiles, ErrorSharedFont
constexpr int kSystemErrorGetLoader = 2;                    // not a file Eden knows

// Loader::ResultStatus names worth showing (the rest show as a number).
const char* LoaderName(int code) {
    switch (code) {
    case 10: return "bad PFS header";
    case 11: return "wrong PFS file size";
    case 12: return "bad NCA header";
    case 13: return "prod.keys missing";
    case 14: return "header key missing";
    case 15: return "wrong header key";
    case 18: return "title key missing";
    case 19: return "title kek missing";
    case 21: return "key area key missing";
    case 22: return "wrong key area key";
    case 23: return "wrong title key";
    case 27: return "bad XCI header";
    case 29: return "empty file";
    case 31: return "32-bit game";
    case 52: return "no program in the NSP";
    case 67: return "integrity check failed";
    default: return "";
    }
}

std::string FileName(const std::string& path) {
    const size_t slash = path.rfind('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

bool HasGameExtension(const std::string& name) {
    if (name.size() < 5)
        return false;
    const char* ext = name.c_str() + name.size() - 4;
    return strcasecmp(ext, ".nsp") == 0 || strcasecmp(ext, ".xci") == 0;
}

// The off switch (stat once, cached, traced).
bool MarkOff() {
    static int cache = -1;
    if (cache < 0) {
        struct stat st;
        cache = stat("/data/switch-emu/unreadable-mark-off", &st) == 0 ? 1 : 0;
        ps4_boot_trace(cache ? "library: 0.8.0 unreadable-file mark OFF (unreadable-mark-off)"
                             : "library: 0.8.0 unreadable-file mark on (off switch unreadable-mark-off)");
    }
    return cache == 1;
}

// "<size> <mtime> <keys size> <keys mtime>" for the game file and prod.keys now.
bool Stamp(const std::string& game_path, long long out[4]) {
    struct stat st;
    if (stat(game_path.c_str(), &st) != 0)
        return false;
    out[0] = (long long)st.st_size, out[1] = (long long)st.st_mtime;
    if (stat(kProdKeys, &st) == 0)
        out[2] = (long long)st.st_size, out[3] = (long long)st.st_mtime;
    else
        out[2] = out[3] = -1;
    return true;
}

// 0.9.0 (agent AC): the folder the game file is in - /data/switch-emu/games/, or the USB drive's
// folder ("/usb0/omni-station/games/") when it isn't there but on a drive.
std::string GameFolder(const std::string& file) {
    struct stat st;
    if (file.empty() || stat((std::string(kGames) + file).c_str(), &st) == 0)
        return kGames;
    const std::string usb = ps4_usb_game_path(file);
    const size_t slash = usb.rfind('/');
    return slash == std::string::npos ? std::string(kGames) : usb.substr(0, slash + 1);
}

} // namespace load_error

int ps4_load_error_loader_code(int system_code) {
    return system_code > load_error::kSystemErrorLoader ? system_code - load_error::kSystemErrorLoader : -1;
}

int ps4_load_error_kind(int system_code) {
    using namespace load_error;
    if (system_code == kSystemErrorFiles || system_code == kSystemErrorFont)
        return kLoadErrorFirmware;
    if (system_code == kSystemErrorGetLoader)
        return kLoadErrorDamaged;
    const int loader = ps4_load_error_loader_code(system_code);
    if (loader < 0)
        return kLoadErrorOther;
    // Keys: prod.keys / header key / title key / key area key / title kek, and the SD-card keys.
    if ((loader >= 13 && loader <= 15) || (loader >= 18 && loader <= 23) || (loader >= 46 && loader <= 51))
        return kLoadErrorKeys;
    // The file's own data is unreadable: headers, sizes, missing parts, failed checks.
    if ((loader >= 4 && loader <= 12) || loader == 24 || (loader >= 26 && loader <= 30) ||
        (loader >= 32 && loader <= 34) || (loader >= 52 && loader <= 60) || loader == 67)
        return kLoadErrorDamaged;
    return kLoadErrorOther;
}

namespace load_error {
int g_subprogram = -1; // 0.9.0-dev3: ps4_load_error_set_subprogram
}

Ps4LoadErrorText ps4_load_error_text(const std::string& what_in, const std::string& game, bool prod_keys) {
    using namespace load_error;
    // 0.9.0-dev3 (agent AB): "sub<index> <code> <file>" - a sub-program relaunch failed.
    int sub = -1;
    std::string what = what_in;
    if (what.compare(0, 3, "sub") == 0 && what.find(' ') != std::string::npos) {
        sub = atoi(what.c_str() + 3);
        what = what.substr(what.find(' ') + 1);
    }
    const int code = atoi(what.c_str());
    const size_t space = what.find(' ');
    const std::string file = space == std::string::npos ? std::string() : what.substr(space + 1);
    const int loader = ps4_load_error_loader_code(code);
    int kind = ps4_load_error_kind(code);
    if (kind == kLoadErrorDamaged && !prod_keys)
        kind = kLoadErrorKeys; // without keys nothing can be read: say that, not "copy again"
    const std::string name = !game.empty() ? game : !file.empty() ? file : std::string(Tr("the game"));

    char number[192];
    if (loader >= 0)
        snprintf(number, sizeof(number), "%s%s%s%s", TrF("Error {}", loader).c_str(), LoaderName(loader)[0] ? " (" : "",
                 LoaderName(loader), LoaderName(loader)[0] ? ")" : "");
    else
        snprintf(number, sizeof(number), "%s", TrF("Error {} (system)", code).c_str());
    const std::string file_line = (file.empty() ? std::string() : TrF("File: {}", file) + "  -  ") + number;

    Ps4LoadErrorText t;
    // 0.9.0 (agent Y): translated here (the page translates whole texts only).
    t.heading = Tr("COULDN'T START THE GAME");
    switch (kind) {
    case kLoadErrorDamaged:
        t.title = Tr("This game file couldn't be read");
        // 0.9.0 (agent AC): a file on a USB drive names the drive's folder, not the internal one.
        t.body = TrF("This game file couldn't be read. It may be damaged or incomplete - copy it again.\n"
                     "Copy it to {} again and wait until the copy has fully finished, then "
                     "start it from the library.", GameFolder(file));
        t.detail = file_line + "\n" + Tr("If every game shows this, check your keys in Settings > System > Setup check.");
        break;
    case kLoadErrorKeys:
        t.title = Tr("Keys missing or don't match");
        t.body = TrF("{} needs keys that weren't found, or the keys don't match it. Newer games need the keys "
                     "from a Switch with newer firmware.\n"
                     "Open Settings > System > Setup check to see what is missing, then copy prod.keys and "
                     "title.keys from your own Switch into /data/switch-emu/keys/ again.", name);
        t.detail = file_line;
        break;
    case kLoadErrorFirmware:
        t.title = Tr("Firmware missing");
        t.body = TrF("{} needs your Switch's firmware.\n"
                     "Copy its .nca files into /data/switch-emu/nand/system/Contents/registered/ - Settings > "
                     "System > Setup check shows what is found.", name);
        t.detail = file_line;
        break;
    default:
        t.title = Tr("The game couldn't be started");
        t.body = TrF("Omni-Station couldn't start {} ({}).\n"
                     "Please report it with the logs, and say which game it was.", name, number);
        t.detail = file_line + "\n" + Tr("The logs: /data/switch-emu/logs/emulator.log and logs/boot-trace.prev.log.");
        break;
    }
    if (sub >= 0 && (kind == kLoadErrorOther || kind == kLoadErrorDamaged)) {
        t.title = Tr("This part of the game couldn't be started");
        t.body = TrF("{} asked to start another of its programs (program {}), and it couldn't be started.\n"
                     "Start the game again from the library. If it keeps happening, please report it with the logs. "
                     "Creating /data/switch-emu/exec-program-off turns this relaunch off.", name, sub);
        t.detail = file_line + "\n" + Tr("The logs: /data/switch-emu/logs/emulator.log and logs/boot-trace.prev.log.");
    }
    return t;
}

extern "C" {

void ps4_load_error_set_subprogram(int index) {
    load_error::g_subprogram = index;
}

void ps4_load_error_note(int system_code, const char* path) {
    using namespace load_error;
    const std::string file = FileName(path ? path : "");
    if (g_subprogram >= 0) { // 0.9.0-dev3: a sub-program relaunch; the file itself isn't marked
        ps4_boot_trace(("load error: " + file + ": sub-program " + std::to_string(g_subprogram) + ", system " +
                        std::to_string(system_code)).c_str());
        ps4_error_note_load(("sub" + std::to_string(g_subprogram) + " " + std::to_string(system_code) + " " + file).c_str());
        return;
    }
    char trace[400];
    snprintf(trace, sizeof(trace), "load error: %s: system %d, loader %d, kind %d", file.c_str(), system_code,
             ps4_load_error_loader_code(system_code), ps4_load_error_kind(system_code));
    ps4_boot_trace(trace);
    ps4_error_note_load((std::to_string(system_code) + " " + file).c_str());
    if (ps4_load_error_kind(system_code) == kLoadErrorDamaged && path)
        ps4_library_note_read(path, false);
}

void ps4_library_note_read(const char* path, bool readable) {
    using namespace load_error;
    if (!path || MarkOff())
        return;
    const std::string file = FileName(path);
    const std::string marker = std::string(kTitles) + file + ".bad";
    struct stat st;
    if (readable) {
        if (stat(marker.c_str(), &st) == 0) {
            remove(marker.c_str());
            ps4_boot_trace(("library: " + file + " can be read now; unreadable mark removed").c_str());
        }
        return;
    }
    if (!HasGameExtension(file))
        return; // homebrew without a title isn't damaged
    long long stamp[4];
    if (!Stamp(path, stamp))
        return;
    mkdir(kTitles, 0777);
    if (FILE* f = fopen(marker.c_str(), "w")) {
        fprintf(f, "%lld %lld %lld %lld\n", stamp[0], stamp[1], stamp[2], stamp[3]);
        fclose(f);
        ps4_boot_trace(("library: " + file + " can't be read (no title, no icon); marked").c_str());
    }
}

bool ps4_library_unreadable(const char* file) {
    using namespace load_error;
    if (!file)
        return false;
    const std::string marker = std::string(kTitles) + file + ".bad";
    struct stat st;
    if (stat(marker.c_str(), &st) != 0)
        return false;
    if (MarkOff())
        return false;
    long long saved[4] = {-2, -2, -2, -2}, now[4];
    if (FILE* f = fopen(marker.c_str(), "r")) {
        if (fscanf(f, "%lld %lld %lld %lld", &saved[0], &saved[1], &saved[2], &saved[3]) != 4)
            saved[0] = -2;
        fclose(f);
    }
    std::string path = std::string(kGames) + file;
    if (stat(path.c_str(), &st) != 0) // 0.8.3 (agent U): or the USB drive's copy
        if (const std::string usb = ps4_usb_game_path(file); !usb.empty())
            path = usb;
    if (!Stamp(path, now))
        return false;
    return memcmp(saved, now, sizeof(now)) == 0; // copied again, or new keys: read it again
}

} // extern "C"
