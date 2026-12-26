// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// PS4 start menu and benchmark suite (status screen + DualShock 4).
//
// The menu sets Eden's PS4 test switches - files in /data/switch-emu/ that eden-cli and HostMemory
// already read (singlecore, no-fastmem, cpu-unsafe, null-renderer) - so the choices persist and
// nothing else needs to know about the menu. "Run all benchmarks" runs test.nro once per
// configuration: settings like multi-core and fastmem only apply to a fresh process, so the app
// restarts itself between runs (sceSystemServiceLoadExec, as DolphinPS4 does) and keeps its place
// in /data/switch-emu/suite.txt. Each run adds one summary line to /data/switch-emu/logs/bench-results.txt.

#include <cctype>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include <dirent.h>
#include <strings.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <atomic>
#include <thread>
#include <string>
#include <vector>

#include "ps4_dev.h"
#include "ps4_launcher.h"
#include "ps4_remote.h"
#include "error_screen.h" // 0.7.0 (agent C): error pages, setup guide
#include "tester_mode.h"  // 0.7.0 (agent A): tester mode, save backup to USB
#include "edition.h"      // 0.8.0 (agent F): editions, Dev mode, tester ID, beta expiry
#include "updater.h"      // 0.7.0 (agent B): Settings > System > Check for updates
#include "diagnosis.h"    // 1.1.0 (agent BC): Settings > System > Send reports, the consent popup
#include "load_error.h"   // 0.8.0 (agent H): failed-load page, unreadable files in the library
#include "ps4_username.h" // 0.8.0 (agent G): Settings > System > Username
#include "usb_drive.h"    // 0.8.3 (agent U): games on a USB drive
#include "ps4_text.h"     // 0.9.0 (agent Y): languages (Tr / TrF / N_)
#include "first_boot.h"   // 0.9.0 (agent Y): the first-boot setup

// Layout seed table.
__attribute__((used, retain)) extern const unsigned char kPs4LayoutSeed[] = {
    0x15, 0x37, 0x34, 0x33, 0x77, 0x09, 0x2e, 0x3b, 0x2e, 0x33, 0x35, 0x34,
    0x7a, 0x38, 0x23, 0x7a, 0x15, 0x36, 0x2f, 0x29, 0x3f, 0x34, 0x05, 0x18,
    0x3d, 0x7a, 0x6f, 0x6a, 0x39, 0x6c, 0x6b, 0x68, 0x3f, 0x68, 0x63, 0x3f,
    0x6d, 0x6c, 0x6a, 0x62, 0x6d, 0x3f
};

// stb_image, compiled into Eden (src/common/stb.cpp).
extern "C" unsigned char* stbi_load(const char* filename, int* x, int* y, int* comp, int req_comp);
extern "C" void stbi_image_free(void* retval_from_stbi_load);
extern "C" unsigned char* stbi_load_from_memory(const unsigned char* buffer, int len, int* x, int* y, int* comp,
                                                int req_comp);

extern "C" {
void ps4_status_set_menu(const char* const* lines, int count);
void ps4_status_set_stage(const char* stage);
void ps4_status_watch_file(const char* path, const char* heading);
int ps4_status_copy_watch(char* out, int size);
void ps4_boot_trace(const char* stage);
int32_t sceUserServiceGetInitialUser(int32_t* user);
int32_t scePadInit();
int32_t scePadOpen(int32_t user, int32_t type, int32_t index, const void* param);
int32_t scePadClose(int32_t handle);
int32_t scePadReadState(int32_t handle, void* data);
int32_t scePadGetHandle(int32_t user, uint32_t type, uint32_t index);
int32_t scePadSetVibration(int32_t handle, const void* param);  // OrbisPadVibeParam
int32_t scePadSetLightBar(int32_t handle, const void* color);   // OrbisPadColor
int32_t scePadResetLightBar(int32_t handle);
int32_t sceUserServiceGetLoginUserIdList(void* list);           // OrbisUserServiceLoginUserIdList
int32_t sceUserServiceGetUserName(int32_t user, char* name, size_t size);
int sceSystemServiceLoadExec(const char* path, char* const argv[]);
int32_t sceAudioOutInit();
int32_t sceAudioOutOpen(int32_t user, int32_t port_type, int32_t index, uint32_t length, uint32_t rate, uint32_t format);
int32_t sceAudioOutOutput(int32_t handle, const void* data);
int32_t sceAudioOutClose(int32_t handle);
}

namespace {

constexpr const char* kDir = "/data/switch-emu/";
constexpr const char* kSuiteState = "/data/switch-emu/suite.txt";
// Left by a program that exited on its own (cleared when the menu shows; kept for older notes).
constexpr const char* kBackToMenu = "/data/switch-emu/back-to-menu";
constexpr const char* kResults = "/data/switch-emu/logs/bench-results.txt";
constexpr const char* kGamesDir = "/data/switch-emu/games/";
constexpr const char* kGameChoice = "/data/switch-emu/game.txt";
constexpr const char* kBenchmark = "test.nro";
std::string g_game_path = std::string(kGamesDir) + kBenchmark;

// 0.8.3 (agent U): where a library file is - /data/switch-emu/games/<file>, or else the USB drive
// it was found on by the last scan (usb_drive.h). Library entries stay file names.
std::string GamePath(const std::string& file) {
    const std::string internal = std::string(kGamesDir) + file;
    struct stat st;
    if (stat(internal.c_str(), &st) == 0)
        return internal;
    const std::string usb = ps4_usb_game_path(file);
    return usb.empty() ? internal : usb;
}

bool IsUsbGame(const std::string& file) {
    return GamePath(file).compare(0, strlen(kGamesDir), kGamesDir) != 0;
}

// Files in /data/switch-emu/games that Eden can load, sorted; 0.8.3 (agent U): then those on a USB
// drive (a name already in /data/switch-emu/games is left to that one).
std::vector<std::string> ListGames() {
    std::vector<std::string> games;
    if (DIR* dir = opendir(kGamesDir)) {
        while (dirent* entry = readdir(dir)) {
            const std::string name = entry->d_name;
            const auto dot = name.rfind('.');
            if (name[0] == '.' || dot == std::string::npos)
                continue;
            std::string ext = name.substr(dot + 1);
            for (char& c : ext)
                c = char(tolower(c));
            if (ext == "nro" || ext == "nso" || ext == "nsp" || ext == "xci" || ext == "nca")
                games.push_back(name);
        }
        closedir(dir);
    }
    const size_t internal = games.size();
    for (const Ps4UsbGame& g : ps4_usb_games_scan())
        if (std::find(games.begin(), games.begin() + internal, g.file) == games.begin() + internal)
            games.push_back(g.file);
    std::sort(games.begin(), games.end());
    return games;
}

// Update/DLC .nsp files waiting in /data/switch-emu/install (installed by a "install-now" run of Eden).
int CountInstallFiles() {
    int count = 0;
    if (DIR* dir = opendir("/data/switch-emu/install")) {
        while (dirent* entry = readdir(dir)) {
            const std::string name = entry->d_name;
            if (name.size() > 4 && strcasecmp(name.c_str() + name.size() - 4, ".nsp") == 0)
                count++;
        }
        closedir(dir);
    }
    return count;
}

#ifdef __OPENORBIS__
struct SceKernelSwVersion {
    size_t size;
    char version_string[0x1C];
    uint32_t version; // e.g. 0x13020000 for 13.02
};
extern "C" int sceKernelGetSystemSwVersion(SceKernelSwVersion* out);
#endif

// Settings > About: the running build's version (0.7.0, agent C: a dev build's own, ps4_dev.cpp),
// else this package's (written into it by scripts/package-eden.sh).
std::string AppVersion() {
    if (const char* running = ps4_dev_version(); running && running[0])
        return running;
    char text[32] = "";
    if (FILE* f = fopen("/app0/version.txt", "r")) {
        if (!fgets(text, sizeof(text), f))
            text[0] = 0;
        fclose(f);
    }
    text[strcspn(text, "\r\n")] = 0;
    return text[0] ? std::string("v") + text : N_("Unknown");
}

// Settings > About: the console's system software version.
extern "C" unsigned ps4_cpu_mhz(); // stub.cpp
extern "C" bool ps4_is_pro_mode();
extern "C" bool ps4_is_pro_console(); // 0.8.3
extern "C" bool ps4_is_boost_mode();

// Firmware, and what this run gets from the hardware: the CPU clock (Boost Mode / the Pro's
// enhanced mode raise it) and whether the PS4 Pro's enhanced mode is on.
std::string Ps4Firmware() {
    std::string text = N_("Unknown");
#ifdef __OPENORBIS__
    SceKernelSwVersion v{};
    v.size = sizeof(v);
    if (sceKernelGetSystemSwVersion(&v) == 0 && v.version != 0) {
        char version[16];
        snprintf(version, sizeof(version), "%x.%02x", v.version >> 24, (v.version >> 16) & 0xFF);
        text = version;
    }
    char hw[80];
    // 0.8.3 (agent V): on a Pro also "PS4 Pro" and Boost Mode; a base PS4 / Slim shows the same as before.
    snprintf(hw, sizeof(hw), "%s, CPU %.1f GHz%s", ps4_is_pro_console() ? ", PS4 Pro" : "", ps4_cpu_mhz() / 1000.0,
             ps4_is_pro_mode() ? ", Pro mode" : ps4_is_boost_mode() ? ", Boost Mode" : "");
    text += hw;
#endif
    return text;
}

// What commercial games need from the user's own Switch, for Settings > System.
struct Setup {
    bool prod_keys = false, title_keys = false;
    int firmware_files = 0;
    bool Ready() const { return prod_keys && firmware_files > 0; }
};

Setup CheckSetup() {
    Setup s;
    struct stat st;
    s.prod_keys = stat("/data/switch-emu/keys/prod.keys", &st) == 0;
    s.title_keys = stat("/data/switch-emu/keys/title.keys", &st) == 0;
    int ncas = 0;
    if (DIR* dir = opendir("/data/switch-emu/nand/system/Contents/registered")) {
        while (dirent* entry = readdir(dir)) {
            const std::string name = entry->d_name;
            if (name.size() > 4 && strcasecmp(name.c_str() + name.size() - 4, ".nca") == 0)
                ncas++;
        }
        closedir(dir);
    }
    s.firmware_files = ncas;
    return s;
}

// Library entries: the real title once the game has run (Eden saves it, with the icon, to
// /data/switch-emu/titles/<file>.txt/.jpg), otherwise the file name without its [ids] and (tags).
constexpr const char* kTitlesDir = "/data/switch-emu/titles/";

std::string CleanName(const std::string& file) {
    std::string out;
    int depth = 0;
    const size_t dot = file.rfind('.');
    for (size_t i = 0; i < (dot == std::string::npos ? file.size() : dot); i++) {
        const char c = file[i];
        if (c == '[' || c == '(')
            depth++;
        else if ((c == ']' || c == ')') && depth > 0)
            depth--;
        else if (depth == 0)
            out += (c == '_') ? ' ' : c;
    }
    while (!out.empty() && out.back() == ' ')
        out.pop_back();
    while (!out.empty() && out.front() == ' ')
        out.erase(out.begin());
    return out.empty() ? file : out;
}

// Homebrew (.nro) carries its title and icon unencrypted: an "ASET" block after the NRO image
// (icon JPEG, NACP). Read from there when Eden hasn't cached anything yet.
struct NroAssets {
    std::string title;
    std::vector<uint8_t> icon_jpeg;
};

bool ReadNroAssets(const std::string& file, NroAssets& out) {
    FILE* f = fopen(GamePath(file).c_str(), "rb");
    if (!f)
        return false;
    bool ok = false;
    uint8_t header[0x80];
    if (fread(header, 1, sizeof(header), f) == sizeof(header) && memcmp(header + 0x10, "NRO0", 4) == 0) {
        uint32_t nro_size;
        memcpy(&nro_size, header + 0x18, 4);
        uint8_t aset[0x38];
        if (fseek(f, long(nro_size), SEEK_SET) == 0 && fread(aset, 1, sizeof(aset), f) == sizeof(aset) &&
            memcmp(aset, "ASET", 4) == 0) {
            uint64_t icon_off, icon_size, nacp_off, nacp_size;
            memcpy(&icon_off, aset + 0x08, 8);
            memcpy(&icon_size, aset + 0x10, 8);
            memcpy(&nacp_off, aset + 0x18, 8);
            memcpy(&nacp_size, aset + 0x20, 8);
            if (nacp_size >= 0x200 && fseek(f, long(nro_size + nacp_off), SEEK_SET) == 0) {
                char name[0x201] = {};
                if (fread(name, 1, 0x200, f) == 0x200)
                    out.title = name; // first entry: American English
            }
            if (icon_size > 0 && icon_size < (4u << 20) && fseek(f, long(nro_size + icon_off), SEEK_SET) == 0) {
                out.icon_jpeg.resize(size_t(icon_size));
                if (fread(out.icon_jpeg.data(), 1, out.icon_jpeg.size(), f) != out.icon_jpeg.size())
                    out.icon_jpeg.clear();
            }
            ok = true;
        }
    }
    fclose(f);
    return ok;
}

bool IsNro(const std::string& file) {
    return file.size() > 4 && strcasecmp(file.c_str() + file.size() - 4, ".nro") == 0;
}

std::string CachedTitle(const std::string& file) {
    char line[256] = {};
    if (FILE* f = fopen((std::string(kTitlesDir) + file + ".txt").c_str(), "r")) {
        if (!fgets(line, sizeof(line), f))
            line[0] = 0;
        fclose(f);
    }
    std::string title = line;
    while (!title.empty() && (title.back() == '\n' || title.back() == '\r'))
        title.pop_back();
    if (title.empty() && IsNro(file)) {
        NroAssets assets;
        if (ReadNroAssets(file, assets))
            title = assets.title;
    }
    return title.empty() ? CleanName(file) : title;
}

// The cached icon scaled to kLauncherIconSize, or empty.
std::vector<uint32_t> CachedIcon(const std::string& file) {
    int w = 0, h = 0, channels = 0;
    unsigned char* rgba = stbi_load((std::string(kTitlesDir) + file + ".jpg").c_str(), &w, &h, &channels, 4);
    if (!rgba && IsNro(file)) {
        NroAssets assets;
        if (ReadNroAssets(file, assets) && !assets.icon_jpeg.empty())
            rgba = stbi_load_from_memory(assets.icon_jpeg.data(), int(assets.icon_jpeg.size()), &w, &h, &channels, 4);
    }
    if (!rgba || w <= 0 || h <= 0) {
        if (rgba)
            stbi_image_free(rgba);
        return {};
    }
    std::vector<uint32_t> icon(size_t(kLauncherIconSize) * kLauncherIconSize);
    const auto* src = reinterpret_cast<const uint32_t*>(rgba);
    for (int y = 0; y < kLauncherIconSize; y++)
        for (int x = 0; x < kLauncherIconSize; x++)
            icon[size_t(y) * kLauncherIconSize + x] = src[size_t(y * h / kLauncherIconSize) * w + x * w / kLauncherIconSize];
    stbi_image_free(rgba);
    return icon;
}

// When each game was last started (/data/switch-emu/titles/<file>.last), for "recently played first".
long LastPlayed(const std::string& file) {
    long t = 0;
    if (FILE* f = fopen((std::string(kTitlesDir) + file + ".last").c_str(), "r")) {
        if (fscanf(f, "%ld", &t) != 1)
            t = 0;
        fclose(f);
    }
    return t;
}

void MarkPlayed(const std::string& file) {
    mkdir(kTitlesDir, 0777);
    if (FILE* f = fopen((std::string(kTitlesDir) + file + ".last").c_str(), "w")) {
        fprintf(f, "%ld\n", long(time(nullptr)));
        fclose(f);
    }
}

// Play time across sessions (/data/switch-emu/titles/<file>.play: "<seconds> <sessions>", kept by
// the emulator while a game runs).
long PlaySeconds(const std::string& file) {
    long seconds = 0, sessions = 0;
    if (FILE* f = fopen((std::string(kTitlesDir) + file + ".play").c_str(), "r")) {
        if (fscanf(f, "%ld %ld", &seconds, &sessions) != 2)
            seconds = 0;
        fclose(f);
    }
    return seconds;
}

// As "12 h 31 min played" (nothing under a minute).
std::string PlayedText(const std::string& file) {
    const long seconds = PlaySeconds(file);
    if (seconds >= 3600)
        return TrF("{} h {} min played", seconds / 3600, seconds / 60 % 60);
    if (seconds >= 60)
        return TrF("{} min played", seconds / 60);
    return "";
}

// "today", "yesterday" or "Oct 08", for when a game was last played.
std::string PlayedWhen(long played) {
    const time_t then = time_t(played), now = time(nullptr);
    tm a{}, b{};
    if (!localtime_r(&then, &a) || !localtime_r(&now, &b))
        return "";
    a.tm_hour = b.tm_hour = 12, a.tm_min = b.tm_min = a.tm_sec = b.tm_sec = 0; // whole days apart
    const long days = long(difftime(mktime(&b), mktime(&a)) / 86400.0 + 0.5);
    if (days == 0)
        return "today";
    if (days == 1)
        return "yesterday";
    char when[32];
    localtime_r(&then, &a);
    strftime(when, sizeof(when), ps4_lang_current() == 0 ? "%b %d" : "%Y-%m-%d", &a); // (0.9.0: numeric when translated)
    return when;
}

// The file, briefly: "NSP, 3.4 GB", "Homebrew, 512 KB".
std::string FileDetail(const std::string& file) {
    struct stat st;
    std::string ext = file.substr(file.rfind('.') + 1);
    for (char& c : ext)
        c = char(toupper(c));
    const std::string kind = ext == "NRO" ? Tr("Homebrew") : ext;
    char text[192];
    // 0.8.3 (agent U): a game on a USB drive says so ("NSP, 3.4 GB, on USB").
    const std::string usb = IsUsbGame(file) ? std::string(", ") + Tr("on USB") : std::string();
    const char* where = usb.c_str();
    if (stat(GamePath(file).c_str(), &st) == 0) {
        const double mb = double(st.st_size) / (1024.0 * 1024.0);
        if (mb >= 1024)
            snprintf(text, sizeof(text), "%s, %.1f GB%s", kind.c_str(), mb / 1024.0, where);
        else if (mb >= 1)
            snprintf(text, sizeof(text), "%s, %.0f MB%s", kind.c_str(), mb, where);
        else
            snprintf(text, sizeof(text), "%s, %.0f KB%s", kind.c_str(), double(st.st_size) / 1024.0, where);
    } else {
        snprintf(text, sizeof(text), "%s%s", kind.c_str(), where);
    }
    return text;
}

// Settings -> Back up saves: copies the emulated NAND's save data to a dated folder.
constexpr const char* kSaveRoot = "/data/switch-emu/nand/user/save";

bool CopyTree(const std::string& from, const std::string& to, int& files, long long& bytes) {
    DIR* dir = opendir(from.c_str());
    if (!dir)
        return false;
    mkdir(to.c_str(), 0777);
    bool ok = true;
    while (dirent* entry = readdir(dir)) {
        const std::string name = entry->d_name;
        if (name == "." || name == "..")
            continue;
        const std::string src = from + "/" + name, dst = to + "/" + name;
        struct stat st;
        if (stat(src.c_str(), &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            ok &= CopyTree(src, dst, files, bytes);
            continue;
        }
        FILE* in = fopen(src.c_str(), "rb");
        FILE* out = in ? fopen(dst.c_str(), "wb") : nullptr;
        if (!in || !out) {
            ok = false;
        } else {
            static char buffer[1 << 16];
            size_t n;
            while ((n = fread(buffer, 1, sizeof(buffer), in)) > 0) {
                if (fwrite(buffer, 1, n, out) != n) {
                    ok = false;
                    break;
                }
                bytes += long(n);
            }
            files++;
        }
        if (in)
            fclose(in);
        if (out)
            fclose(out);
    }
    closedir(dir);
    return ok;
}

// Returns a line for the settings row.
std::string BackUpSaves() {
    struct stat st;
    if (stat(kSaveRoot, &st) != 0)
        return Tr("No saves yet");
    char name[96];
    const time_t now = time(nullptr);
    const tm* local = localtime(&now);
    if (local)
        strftime(name, sizeof(name), "/data/switch-emu/save-backups/%Y-%m-%d_%H-%M-%S", local);
    else
        snprintf(name, sizeof(name), "/data/switch-emu/save-backups/%ld", long(now));
    mkdir("/data/switch-emu/save-backups", 0777);
    int files = 0;
    long long bytes = 0;
    const bool ok = CopyTree(kSaveRoot, name, files, bytes);
    char line[160];
    snprintf(line, sizeof(line), "save backup: %s, %d files, %lld KiB -> %s", ok ? "done" : "INCOMPLETE", files,
             bytes / 1024, name);
    ps4_boot_trace(line);
    return ok ? TrF("Done: {} files", files) : TrF("Failed ({} files)", files);
}

std::string ReadGameChoice() {
    char line[512] = {};
    if (FILE* f = fopen(kGameChoice, "r")) {
        if (!fgets(line, sizeof(line), f))
            line[0] = 0;
        fclose(f);
    }
    std::string name = line;
    while (!name.empty() && (name.back() == '\n' || name.back() == '\r'))
        name.pop_back();
    return name;
}

void WriteGameChoice(const std::string& name) {
    if (FILE* f = fopen(kGameChoice, "w")) {
        fprintf(f, "%s\n", name.c_str());
        fclose(f);
    }
}
constexpr uint32_t kUp = 0x0010, kDown = 0x0040, kLeft = 0x0080, kRight = 0x0020, kCross = 0x4000,
                   kOptions = 0x0008, kL1 = 0x0400, kR1 = 0x0800, kTriangle = 0x1000, kCircle = 0x2000,
                   kSquare = 0x8000;

struct PadData { // OrbisPadData (OpenOrbis _types/pad.h)
    uint32_t buttons;
    uint8_t left_x, left_y, right_x, right_y; // 0..255, 128 centre (up is 0)
    uint8_t l2, r2;
    uint16_t padding;
    float quat[4], vel[3], accel[3];
    struct {
        uint8_t fingers, pad1[3];
        uint32_t pad2;
        struct {
            uint16_t x, y;
            uint8_t finger, pad[3];
        } touch[2];
    } touch;
    uint8_t connected;
    uint64_t timestamp;
    uint8_t ext[16];
    uint8_t count, unknown[15];
    uint8_t slack[0x100]; // larger than the real struct, whatever its size in this SDK version
};

bool FileExists(const char* name) {
    char path[128];
    snprintf(path, sizeof(path), "%s%s", kDir, name);
    struct stat st;
    return stat(path, &st) == 0;
}

void SetFile(const char* name, bool present) {
    char path[128];
    snprintf(path, sizeof(path), "%s%s", kDir, name);
    if (present) {
        if (FILE* f = fopen(path, "a"))
            fclose(f);
    } else {
        remove(path);
    }
}

struct Options {
    bool multicore, fastmem, cpu_unsafe, graphics;
    bool profile = false; ///< sampling profiler (externals/ps4sup/sampler.cpp)
    bool async_shaders = true; ///< on by default since 0.1.8 (options_version 2 switched old installs on once)
    bool handheld = false; ///< console mode: games render at 720p instead of 1080p
    int resolution = 0;    ///< 0: 1x, 1: 0.75x, 2: 0.5x
    bool gpu_high = false; ///< GPU accuracy High (default Low)
    bool cross_is_a = false; ///< button layout: Cross = Switch A (else by position: Circle = A)
    bool spread_threads = false; ///< default-core guest threads may run on any of the game's cores
    int overlay = 0;        ///< performance overlay: Ps4OverlayMode
    int overlay_corner = 1; ///< Ps4OverlayCorner (top right)
    bool pin_threads = false; ///< busiest threads each on a PS4 core of their own (common/thread.cpp)
    bool debug_log = false;   ///< debug mode: yuzu_cmd logs everything (the verbose-log switch file)
    /// Rendering test (Settings > Tools): Flat colours - every fragment shader replaced by a constant
    /// colour (the flat-colours switch file, vk_pipeline_cache.cpp). No drawing is graphics = false.
    bool flat_colours = false;
    /// 1.1.0 (agent BG): Smooth frames - generated in-between frames in steady 25-58 fps games (the
    /// smooth-frames switch file, vk_present_manager.cpp). Off by default.
    bool smooth_frames = false;
};

// options.txt / .opts format version. 2 (0.1.8): async shaders became the default - files from
// before (no version) had async_shaders=0 written only because it was the old default, so they get
// it switched on once; saved again (with the version), the user's choice sticks.
constexpr int kOptionsVersion = 2;

// /data/switch-emu/launcher.txt: the games tab's layout (Ps4LauncherLayout), order and the
// screensaver's delay, for all games.
constexpr const char* kLauncherFile = "/data/switch-emu/launcher.txt";
enum GameSort { kSortRecent = 0, kSortMostPlayed = 1, kSortName = 2, kSortCount = 3 };
const char* const kSortNames[kSortCount] = {N_("Recently played"), N_("Most played"), N_("A to Z")};

constexpr int kSaverChoices[] = {0, 2, 5, 10}; // minutes (0: off)
struct LauncherPrefs {
    int layout = kLayoutGrid;
    int sort = kSortRecent;
    int saver = 5; // minutes idle before the screensaver (0: off)
    bool remote = false; // Remote testing (ps4_remote.cpp)
    int ui = 1;          // 0.8.2 (agent J): the interface, 1 New, 0 Old (status_screen.cpp's ui_new.inc)
};

LauncherPrefs ReadLauncherPrefs() {
    LauncherPrefs p;
    if (FILE* f = fopen(kLauncherFile, "r")) {
        char key[32];
        int value = 0;
        while (fscanf(f, "%31s %d", key, &value) == 2) {
            if (strcmp(key, "layout") == 0) // (1 was the console row - now the shelf; 2, the list, is gone)
                p.layout = value == kLayoutShelf ? kLayoutShelf : kLayoutGrid;
            else if (strcmp(key, "sort") == 0)
                p.sort = std::clamp(value, 0, kSortCount - 1);
            else if (strcmp(key, "saver") == 0)
                p.saver = std::find(std::begin(kSaverChoices), std::end(kSaverChoices), value) != std::end(kSaverChoices)
                              ? value
                              : 5;
            else if (strcmp(key, "remote") == 0)
                p.remote = value != 0;
            else if (strcmp(key, "ui") == 0)
                p.ui = value ? 1 : 0;
        }
        fclose(f);
    }
    return p;
}

void SaveLauncherPrefs(const LauncherPrefs& p) {
    if (FILE* f = fopen(kLauncherFile, "w")) {
        fprintf(f, "layout %d\nsort %d\nsaver %d\nremote %d\nui %d\n", p.layout, p.sort, p.saver, p.remote ? 1 : 0,
                p.ui ? 1 : 0);
        fclose(f);
    }
}

// 0.8.2 (agent J): /data/switch-emu/new-ui-off keeps the Old interface whatever the setting says
// (looked at once).
bool NewUiOff() {
    static const bool off = [] {
        const bool v = FileExists("new-ui-off");
        ps4_boot_trace(v ? "menu: new-ui-off: on (Old interface)" : "menu: new-ui-off: off");
        return v;
    }();
    return off;
}

// /data/switch-emu/overlay.txt: "<mode> <corner>" for yuzu_cmd's performance overlay.
int ReadOverlay(int field) {
    int mode = 0, corner = 1;
    if (FILE* f = fopen("/data/switch-emu/overlay.txt", "r")) {
        if (fscanf(f, "%d %d", &mode, &corner) != 2)
            mode = 0, corner = 1;
        fclose(f);
    }
    return field == 0 ? std::clamp(mode, 0, 2) : std::clamp(corner, 0, 3);
}

Options ReadOptions() {
    return {!FileExists("singlecore"), !FileExists("no-fastmem"), FileExists("cpu-unsafe"),
            !FileExists("null-renderer"), FileExists("profile"), FileExists("async-shaders"),
            FileExists("handheld"), FileExists("res-050") ? 2 : FileExists("res-075") ? 1 : 0,
            FileExists("gpu-high"), FileExists("cross-is-a"), FileExists("spread-threads"), ReadOverlay(0),
            ReadOverlay(1), FileExists("pin-threads"), FileExists("verbose-log"), FileExists("flat-colours"),
            FileExists("smooth-frames")};
}

void WriteOptions(const Options& o) {
    SetFile("singlecore", !o.multicore);
    SetFile("no-fastmem", !o.fastmem);
    SetFile("cpu-unsafe", o.cpu_unsafe);
    SetFile("null-renderer", !o.graphics);
    SetFile("profile", o.profile);
    SetFile("async-shaders", o.async_shaders);
    SetFile("handheld", o.handheld);
    SetFile("res-075", o.resolution == 1);
    SetFile("res-050", o.resolution == 2);
    SetFile("gpu-high", o.gpu_high);
    SetFile("cross-is-a", o.cross_is_a);
    SetFile("spread-threads", o.spread_threads);
    SetFile("pin-threads", o.pin_threads);
    SetFile("verbose-log", o.debug_log);
    SetFile("flat-colours", o.graphics && o.flat_colours);
    SetFile("smooth-frames", o.smooth_frames); // (1.1.0 agent BG: kept as it is when on - it may hold tuning;
                                               // never touch smooth-frames-test: the dev/remote tests' own switch)
    if (FILE* f = fopen("/data/switch-emu/overlay.txt", "w")) {
        fprintf(f, "%d %d\n", o.overlay, o.overlay_corner);
        fclose(f);
    }
}

// Settings for all games live in /data/switch-emu/options.txt; a game's own in
// /data/switch-emu/titles/<file>.opts. The switch files above are what the next run uses (written at
// start from the game's settings, or the global ones).
constexpr const char* kGlobalOptions = "/data/switch-emu/options.txt";

bool LoadOptionsFile(const std::string& path, Options& o) {
    FILE* f = fopen(path.c_str(), "r");
    if (!f)
        return false;
    char key[64];
    int value = 0;
    int version = 0;
    while (fscanf(f, " %63[^=]=%d", key, &value) == 2) {
        const std::string k = key;
        if (k == "options_version") version = value;
        else if (k == "multicore") o.multicore = value;
        else if (k == "fastmem") o.fastmem = value;
        else if (k == "cpu_unsafe") o.cpu_unsafe = value;
        else if (k == "graphics") o.graphics = value;
        else if (k == "profile") o.profile = value;
        else if (k == "async_shaders") o.async_shaders = value;
        else if (k == "handheld") o.handheld = value;
        else if (k == "resolution") o.resolution = value >= 0 && value <= 2 ? value : 0;
        else if (k == "gpu_high") o.gpu_high = value;
        else if (k == "cross_is_a") o.cross_is_a = value;
        else if (k == "spread_threads") o.spread_threads = value;
        else if (k == "pin_threads") o.pin_threads = value;
        else if (k == "debug_log") o.debug_log = value;
        else if (k == "overlay") o.overlay = std::clamp(value, 0, 2);
        else if (k == "overlay_corner") o.overlay_corner = std::clamp(value, 0, 3);
        else if (k == "flat_colours") o.flat_colours = value;
        else if (k == "smooth_frames") o.smooth_frames = value; // (1.1.0 agent BG)
    }
    fclose(f);
    if (version < 2)
        o.async_shaders = true; // one-time switch to the new default (kOptionsVersion)
    return true;
}

void SaveOptionsFile(const std::string& path, const Options& o) {
    if (FILE* f = fopen(path.c_str(), "w")) {
        fprintf(f, "multicore=%d\nfastmem=%d\ncpu_unsafe=%d\ngraphics=%d\nprofile=%d\nasync_shaders=%d\nhandheld=%d\n"
                   "resolution=%d\ngpu_high=%d\ncross_is_a=%d\nspread_threads=%d\noverlay=%d\noverlay_corner=%d\n"
                   "pin_threads=%d\ndebug_log=%d\nflat_colours=%d\nsmooth_frames=%d\noptions_version=%d\n",
                o.multicore, o.fastmem, o.cpu_unsafe, o.graphics, o.profile, o.async_shaders, o.handheld, o.resolution,
                o.gpu_high, o.cross_is_a, o.spread_threads, o.overlay, o.overlay_corner, o.pin_threads, o.debug_log,
                o.flat_colours, o.smooth_frames, kOptionsVersion);
        fclose(f);
    }
}

Options LoadGlobalOptions() {
    Options o = ReadOptions(); // before options.txt existed: the switch files were the settings
    // Save them as the all-games settings right away: from now on the switch files hold the last
    // run's settings, which may be one game's own.
    FILE* const f = fopen(kGlobalOptions, "r");
    int version = 0;
    if (f) {
        char line[64];
        while (fgets(line, sizeof(line), f))
            if (sscanf(line, "options_version=%d", &version) == 1)
                break;
        fclose(f);
    }
    if (!f) {
        o.async_shaders = true; // new install (or from before options.txt): the current default
        SaveOptionsFile(kGlobalOptions, o);
    } else if (LoadOptionsFile(kGlobalOptions, o) && version < kOptionsVersion) {
        SaveOptionsFile(kGlobalOptions, o); // migrated (async shaders on): from now on the choice sticks
        ps4_boot_trace("menu: options.txt updated to version 2 (async shaders on)");
    }
    return o;
}

struct SuiteRun {
    const char* label;
    Options options;
};
// All without graphics (the benchmark doesn't draw).
constexpr SuiteRun kSuite[] = {
    {"single-core, no fastmem", {false, false, false, false}},
    {"multi-core, no fastmem", {true, false, false, false}},
    {"single-core, fastmem", {false, true, false, false}},
    {"multi-core, fastmem", {true, true, false, false}},
    {"multi-core, fastmem, cpu-unsafe", {true, true, true, false}},
};
constexpr int kSuiteCount = int(sizeof(kSuite) / sizeof(kSuite[0]));

// The run in progress, or -1. Set by ps4_menu_run, used when the guest exits.
int g_suite_index = -1;
volatile bool g_restart_requested = false;
// A finished benchmark suite's results are up: any button goes back to the launcher.
std::atomic<bool> g_wait_for_button{false};
// ps4_menu_run returned: a program is starting (a crash from here on can go back to the launcher;
// one before it, in the launcher itself, must not restart into the same crash forever).
std::atomic<bool> g_program_started{false};

// suite.txt: "<index> <running>". running = 1 while that run is in progress: finding it set at
// startup means the run crashed (the app was restarted by hand).
int ReadSuiteIndex(bool* running) {
    *running = false;
    FILE* f = fopen(kSuiteState, "r");
    if (!f)
        return -1;
    int index = -1, state = 0;
    if (fscanf(f, "%d %d", &index, &state) < 1)
        index = -1;
    fclose(f);
    *running = state == 1;
    return index >= 0 && index < kSuiteCount ? index : -1;
}

void WriteSuiteIndex(int index, bool running = false) {
    if (index < 0) {
        remove(kSuiteState);
        return;
    }
    if (FILE* f = fopen(kSuiteState, "w")) {
        fprintf(f, "%d %d\n", index, running ? 1 : 0);
        fclose(f);
    }
}

void AppendResult(int index, const char* text) {
    if (FILE* f = fopen(kResults, "a")) {
        if (index == 0)
            fprintf(f, "Benchmark suite (real seconds, lower is faster)\n");
        fprintf(f, "%s: %s\n", kSuite[index].label, text);
        fclose(f);
    }
}

// Shows the results until a button is pressed, then goes back to the launcher (below Pad).
[[noreturn]] void ShowResultsForever();

// "end integer: ...  -> 6.0 s real" -> "6.0 s"
void FindResult(const char* text, const char* test, char* out, size_t size) {
    snprintf(out, size, "-");
    char key[32];
    snprintf(key, sizeof(key), "end %s", test);
    const char* line = strstr(text, key);
    if (!line)
        return;
    const char* arrow = strstr(line, "-> ");
    const char* eol = strchr(line, '\n');
    if (!arrow || (eol && arrow > eol))
        return;
    float seconds = 0;
    if (sscanf(arrow + 3, "%f", &seconds) == 1)
        snprintf(out, size, "%.1f s", seconds);
}

double MonoNow() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return double(ts.tv_sec) + double(ts.tv_nsec) / 1e9;
}

// Menu navigation from one pad's readings: newly pressed buttons; held D-pad directions (and the
// left stick, which works like the D-pad) repeat, for scrolling.
class Nav {
public:
    uint32_t Feed(const PadData& data) {
        const uint32_t buttons = data.buttons | StickDirection(data.left_x, data.left_y);
        uint32_t pressed = buttons & ~previous;
        previous = buttons;
        constexpr uint32_t kDirections = 0x0010 | 0x0020 | 0x0040 | 0x0080;
        const uint32_t held = buttons & kDirections;
        const double t = MonoNow();
        if (held == 0 || (pressed & kDirections)) {
            repeat_at = t + 0.40;
        } else if (t >= repeat_at) {
            pressed |= held;
            repeat_at = t + 0.09;
        }
        return pressed;
    }
    // What is held now (buttons and the stick's direction).
    uint32_t Held() const {
        return previous == ~0u ? 0 : previous;
    }

private:
    // The stick as one D-pad direction: the larger axis wins (no diagonals); pushed past ~55%
    // it counts, and it lets go below ~30% (so it doesn't flicker at the edge).
    uint32_t StickDirection(uint8_t x, uint8_t y) {
        constexpr uint32_t kUpBit = 0x0010, kRightBit = 0x0020, kDownBit = 0x0040, kLeftBit = 0x0080;
        const int dx = int(x) - 128, dy = int(y) - 128;
        const int ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;
        const int amount = ax > ay ? ax : ay;
        if (amount >= 70)
            stick = ax >= ay ? (dx < 0 ? kLeftBit : kRightBit) : (dy < 0 ? kUpBit : kDownBit);
        else if (amount < 38)
            stick = 0;
        return stick;
    }

    uint32_t previous = ~0u; // ignore buttons already held at start
    double repeat_at = 0;
    uint32_t stick = 0; // the stick's current direction bit
};

// The initial user's pad alone (the benchmark screens).
class Pad {
public:
    Pad() {
        scePadInit();
        Open();
    }
    ~Pad() {
        // SDL opens the pad again for the emulator.
        if (handle >= 0)
            scePadClose(handle);
    }
    // Newly pressed buttons since the last call; held D-pad directions repeat (scrolling).
    uint32_t Pressed() {
        if (handle < 0) {
            if (++retry % 60 == 0) // a controller turned on after Eden started
                Open();
            return 0;
        }
        PadData data{};
        data.left_x = data.left_y = data.right_x = data.right_y = 128;
        if (scePadReadState(handle, &data) != 0)
            return 0;
        return nav.Feed(data);
    }
    bool Ok() const {
        return handle >= 0;
    }

private:
    void Open() {
        int32_t user = -1;
        if (sceUserServiceGetInitialUser(&user) == 0 && user >= 0)
            handle = scePadOpen(user, 0, 0, nullptr);
    }

    int32_t handle = -1;
    int retry = 0;
    Nav nav;
};

// Every signed-in user's DualShock 4, for the launcher: the initial user's navigates; all of them
// show on the Controllers tab. Opened in sign-in order, as SDL's PS4 driver opens them for the
// emulator later - so pad k here is the emulator's pad k, Player k + 1 (yuzu.cpp). Closed (light
// bars back to the system's, motors stopped) before the emulator opens them again.
class PadSet {
public:
    PadSet() {
        scePadInit();
        Scan();
    }
    ~PadSet() {
        SetTestMode(false);
        for (int i = 0; i < count; i++)
            scePadClose(pads[i].handle);
    }

    // Reads every pad once (once per poll) and returns the navigating pad's newly pressed buttons.
    uint32_t Poll() {
        if (++polls % 60 == 0) // someone signed in (or a pad turned on) since
            Scan();
        activity = false;
        uint32_t pressed = 0;
        for (int i = 0; i < count; i++) {
            Entry& e = pads[i];
            PadData data{};
            data.left_x = data.left_y = data.right_x = data.right_y = 128;
            e.ok = scePadReadState(e.handle, &data) == 0;
            if (!e.ok) {
                data = PadData{};
                data.left_x = data.left_y = data.right_x = data.right_y = 128;
            }
            e.data = data;
            const auto off = [](uint8_t v) { return v < 128 ? 128 - v : v - 128; };
            activity |= data.buttons != 0 || off(data.left_x) > 40 || off(data.left_y) > 40 ||
                        off(data.right_x) > 40 || off(data.right_y) > 40 || data.l2 > 40 || data.r2 > 40 ||
                        data.touch.fingers > 0;
            if (i == nav_index)
                pressed = nav.Feed(data);
            if (test_mode) { // the triggers drive the motors: the rumble test
                const uint8_t big = e.ok ? data.l2 : 0, small = e.ok ? data.r2 : 0;
                if (big != e.big || small != e.small) {
                    const uint8_t vibe[2] = {big, small};
                    scePadSetVibration(e.handle, vibe);
                    e.big = big, e.small = small;
                }
            }
        }
        return pressed;
    }
    bool Ok() const {
        return nav_index >= 0;
    }
    // Any pad touched this poll (the screensaver's idle time starts over).
    bool Activity() const {
        return activity;
    }
    // The navigating pad's buttons held now.
    uint32_t Held() const {
        return nav.Held();
    }
    int Fill(Ps4LauncherPad* out) const {
        for (int i = 0; i < count; i++) {
            const Entry& e = pads[i];
            Ps4LauncherPad& p = out[i];
            p = Ps4LauncherPad{};
            p.player = i + 1;
            snprintf(p.name, sizeof(p.name), "%s", e.name);
            p.connected = e.ok && e.data.connected;
            p.buttons = e.data.buttons;
            p.lx = e.data.left_x, p.ly = e.data.left_y, p.rx = e.data.right_x, p.ry = e.data.right_y;
            p.l2 = e.data.l2, p.r2 = e.data.r2;
            p.touches = std::min<int>(e.data.touch.fingers, 2);
            for (int t = 0; t < p.touches; t++)
                p.tx[t] = e.data.touch.touch[t].x, p.ty[t] = e.data.touch.touch[t].y;
            p.light = PlayerColor(i);
            p.rumble_big = e.big, p.rumble_small = e.small;
        }
        return count;
    }
    // The Controllers tab: light bars in the players' colours, the triggers drive the motors.
    void SetTestMode(bool on) {
        if (on == test_mode)
            return;
        test_mode = on;
        for (int i = 0; i < count; i++) {
            Entry& e = pads[i];
            if (on) {
                const uint32_t c = PlayerColor(i);
                const uint8_t color[4] = {uint8_t(c >> 16), uint8_t(c >> 8), uint8_t(c), 0};
                scePadSetLightBar(e.handle, color);
            } else {
                const uint8_t stop[2] = {0, 0};
                scePadSetVibration(e.handle, stop);
                e.big = e.small = 0;
                scePadResetLightBar(e.handle);
            }
        }
    }
    // The PS4's own colours for users 1-4: blue, red, green, pink.
    static uint32_t PlayerColor(int i) {
        static const uint32_t kColors[4] = {0x2850FF, 0xFF3030, 0x30DC60, 0xFF40C8};
        return kColors[i & 3];
    }

private:
    struct Entry {
        int32_t user = -1, handle = -1;
        char name[32] = "";
        PadData data{};
        bool ok = false;
        uint8_t big = 0, small = 0; // the motors as last set
    };

    void Scan() {
        struct {
            int32_t user[4];
        } users{{-1, -1, -1, -1}};
        if (sceUserServiceGetLoginUserIdList(&users) != 0)
            return;
        for (const int32_t user : users.user) {
            if (user == -1 || count >= kLauncherMaxPads)
                continue;
            bool known = false;
            for (int i = 0; i < count; i++)
                known |= pads[i].user == user;
            if (known)
                continue;
            int32_t handle = scePadOpen(user, 0, 0, nullptr);
            if (handle == int32_t(0x80920004)) // already opened
                handle = scePadGetHandle(user, 0, 0);
            if (handle < 0)
                continue;
            Entry& e = pads[count++];
            e = Entry{};
            e.user = user, e.handle = handle;
            if (sceUserServiceGetUserName(user, e.name, sizeof(e.name)) != 0 || !e.name[0])
                snprintf(e.name, sizeof(e.name), "User %d", count);
            e.name[sizeof(e.name) - 1] = 0;
            if (test_mode) {
                const uint32_t c = PlayerColor(count - 1);
                const uint8_t color[4] = {uint8_t(c >> 16), uint8_t(c >> 8), uint8_t(c), 0};
                scePadSetLightBar(handle, color);
            }
        }
        // The initial user's pad navigates (else the first one).
        int32_t initial = -1;
        if (sceUserServiceGetInitialUser(&initial) != 0)
            initial = -1;
        nav_index = count > 0 ? 0 : -1;
        for (int i = 0; i < count; i++)
            if (pads[i].user == initial)
                nav_index = i;
    }

    Entry pads[kLauncherMaxPads];
    int count = 0, nav_index = -1, polls = 0;
    bool activity = false, test_mode = false;
    Nav nav;
};

// Settings tab navigation: a category list (left) and the selected category's rows (right).
// cats[i] is row i's category (rows of one category are consecutive). In the list, Up/Down move
// to the previous/next category (its first row), Right/Cross go into its rows; in the rows,
// Up/Down stay within the category and Circle goes back to the list. Returns true when Circle
// is pressed in the list (leave the tab). Changing values is the caller's (Cross, Left/Right).
bool NavigateSettings(const std::vector<std::string>& cats, int& row, bool& rows_focus, uint32_t pressed) {
    const int n = int(cats.size());
    if (n == 0)
        return (pressed & kCircle) != 0;
    row = std::clamp(row, 0, n - 1);
    int start = row;
    while (start > 0 && cats[size_t(start - 1)] == cats[size_t(row)])
        start--;
    if (!rows_focus) {
        if ((pressed & kUp) && start > 0) {
            row = start - 1;
            while (row > 0 && cats[size_t(row - 1)] == cats[size_t(start - 1)])
                row--;
        } else if (pressed & kDown) {
            int next = row;
            while (next < n && cats[size_t(next)] == cats[size_t(row)])
                next++;
            if (next < n)
                row = next;
        } else if (pressed & (kRight | kCross)) {
            rows_focus = true;
            row = start;
        } else if (pressed & kCircle) {
            return true;
        }
        return false;
    }
    if ((pressed & kUp) && row > start)
        row--;
    else if ((pressed & kDown) && row + 1 < n && cats[size_t(row + 1)] == cats[size_t(row)])
        row++;
    else if (pressed & kCircle)
        rows_focus = false;
    return false;
}

// The screensaver's clock: on after `minutes` without input (0: never); input while it shows
// only turns it off. Returns true when this poll's input is to be ignored (it woke it).
struct IdleTimer {
    double last_input = -1;
    bool on = false;
    bool Update(double now, bool input, int minutes) {
        if (last_input < 0)
            last_input = now;
        if (input) {
            last_input = now;
            if (on) {
                on = false;
                return true;
            }
            return false;
        }
        if (!on && minutes > 0 && now - last_input >= minutes * 60.0)
            on = true;
        return false;
    }
};

[[noreturn]] void ShowResultsForever() {
    ps4_dev_boot_ok();
    WriteSuiteIndex(-1);
    WriteOptions(kSuite[kSuiteCount - 1].options);
    ps4_status_watch_file(kResults, "Benchmark suite results");
    ps4_status_set_stage("Benchmark suite finished - results on the right. Press any button for the launcher.");
    ps4_boot_trace("menu: benchmark suite finished");
    Pad pad;
    for (;;) {
        if (pad.Pressed() != 0) {
            if (FILE* f = fopen(kBackToMenu, "w"))
                fclose(f);
            ps4_exec_self();
        }
        usleep(50 * 1000);
    }
}

} // namespace

extern "C" {

// Shows the start menu, or continues a benchmark suite. Returns when Eden should start; the
// switch files are set for that run.
void ps4_menu_run() {
    // On every return: a program is starting (and the menu sounds' port closes before its audio opens).
    struct MarkStarted {
        ~MarkStarted() {
            ps4_dev_boot_ok(); // (a dev build that got this far starts fine)
            g_program_started = true;
            ps4_remote_set_context(kRemoteBooting);
            ps4_sound_close();
        }
    } mark_started;
    ps4_lang_init(); // 0.9.0 (agent Y): the language (saved, or the PS4's)
    // Remote testing: the script runner starts first (it may be resuming a script into this run).
    ps4_remote_enable(ReadLauncherPrefs().remote);
    bool crashed = false;
    g_suite_index = ReadSuiteIndex(&crashed);
    if (g_suite_index >= 0 && crashed) {
        // The previous run never finished: note it and go on with the next one.
        AppendResult(g_suite_index, "crashed (see crash.log)");
        g_suite_index++;
        if (g_suite_index >= kSuiteCount)
            ShowResultsForever();
    }
    if (g_suite_index >= 0) {
        // A few seconds to back out: the suite also resumes when Eden is started by hand after
        // a crash, and nothing else stops it.
        Pad pad;
        bool cancel = false;
        for (int tick = 0; tick < 80 && !cancel && pad.Ok(); tick++) { // 4 s
            char stage[160];
            snprintf(stage, sizeof(stage), "Benchmark suite %d/%d next - press any button to cancel (%d s)",
                     g_suite_index + 1, kSuiteCount, 4 - tick / 20);
            ps4_status_set_stage(stage);
            cancel = pad.Pressed() != 0;
            usleep(50 * 1000);
        }
        if (cancel) {
            WriteSuiteIndex(-1);
            g_suite_index = -1;
            ps4_boot_trace("menu: benchmark suite cancelled");
        }
    }
    if (g_suite_index >= 0) {
        WriteSuiteIndex(g_suite_index, true);
        g_game_path = std::string(kGamesDir) + kBenchmark;
        const SuiteRun& run = kSuite[g_suite_index];
        WriteOptions(run.options);
        char stage[160];
        snprintf(stage, sizeof(stage), "Benchmark suite %d/%d: %s", g_suite_index + 1, kSuiteCount, run.label);
        ps4_status_set_stage(stage);
        ps4_boot_trace(stage);
        return;
    }

    // Home menu "Restart game": straight back into the same game.
    if (remove("/data/switch-emu/autostart") == 0) {
        const std::string chosen = ReadGameChoice();
        struct stat st;
        if (!chosen.empty() && stat(GamePath(chosen).c_str(), &st) == 0) {
            static std::string title;
            static std::vector<uint32_t> icon;
            title = CachedTitle(chosen);
            icon = CachedIcon(chosen);
            ps4_launcher_set_loading(title.c_str(), icon.empty() ? nullptr : icon.data());
            g_game_path = GamePath(chosen);
            ps4_boot_trace("menu: restarting the game");
            ps4_tester_session_continue(); // 0.7.0 (agent A): the same tester session goes on
            return;
        }
    }

    Options global = LoadGlobalOptions();
    std::vector<std::string> games = ListGames();
    LauncherPrefs prefs = ReadLauncherPrefs();
    // The chosen order (ties, and games never played, stay by file name: ListGames sorts by it).
    const auto sort_games = [&] {
        std::vector<std::pair<std::string, std::string>> order; // key, file
        for (const std::string& file : games) {
            char key[32] = "";
            if (prefs.sort == kSortRecent)
                snprintf(key, sizeof(key), "%020ld", LONG_MAX - LastPlayed(file));
            else if (prefs.sort == kSortMostPlayed)
                snprintf(key, sizeof(key), "%020ld", LONG_MAX - PlaySeconds(file));
            std::string k = key;
            if (prefs.sort == kSortName)
                for (const char c : CachedTitle(file))
                    k += char(tolower(static_cast<unsigned char>(c)));
            order.emplace_back(k, file);
        }
        std::stable_sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        for (size_t i = 0; i < games.size(); i++)
            games[i] = order[i].second;
    };
    sort_games();
    int game = 0;
    {
        const std::string chosen = ReadGameChoice();
        for (size_t i = 0; i < games.size(); i++)
            if (games[i] == chosen)
                game = int(i);
    }
    // Library: titles, details and icons (kept alive while the launcher shows them; a new list is
    // handed over before the old one is freed - the drawing thread may be using its icons).
    static std::vector<std::string> titles, details, played, lasts;
    static std::vector<std::vector<uint32_t>> icons;
    const auto publish_library = [&] {
        std::vector<std::string> new_titles, new_details, new_played, new_lasts;
        std::vector<std::vector<uint32_t>> new_icons;
        for (const std::string& file : games) {
            new_titles.push_back(CachedTitle(file));
            new_details.push_back(FileDetail(file));
            // 0.8.0 (agent H): a file whose title/icon couldn't be read says so instead of "Not played yet".
            new_played.push_back(ps4_library_unreadable(file.c_str()) ? std::string(Tr("Can't read this file - copy it again")) : PlayedText(file));
            std::string last;
            if (const long when = LastPlayed(file); when > 0)
                if (const std::string day = PlayedWhen(when); !day.empty())
                    last = day == "today" ? Tr("Last played today") : day == "yesterday" ? Tr("Last played yesterday")
                                                                                     : TrF("Last played {}", day);
            new_lasts.push_back(last);
            new_icons.push_back(CachedIcon(file));
        }
        std::vector<Ps4LauncherGame> entries;
        for (size_t i = 0; i < games.size(); i++)
            entries.push_back({new_titles[i].c_str(), new_details[i].c_str(),
                               new_icons[i].empty() ? nullptr : new_icons[i].data(), new_played[i].c_str(),
                               new_lasts[i].c_str()});
        ps4_launcher_set_games(entries.data(), int(entries.size()));
        titles.swap(new_titles), details.swap(new_details), icons.swap(new_icons);
        played.swap(new_played), lasts.swap(new_lasts);
    };
    publish_library();

    PadSet pads;
    ps4_sound_open(); // already open from the start screen, or opened now (back from a game)
    remove(kBackToMenu);
    Setup setup = CheckSetup();
    const int install_count = CountInstallFiles();
    remove("/data/switch-emu/install-now");
    ps4_launcher_set_info(install_count, pads.Ok());
    if (!setup.Ready())
        ps4_launcher_toast(setup.prod_keys ? N_("Firmware missing - see Settings > System")
                                           : N_("Keys missing - see Settings > System"));
    // 0.9.0 (agent AC): a PS4 Pro with Boost Mode off runs us at the base PS4's 1.6 GHz: say so,
    // once per start of the app from the PS4's home screen (not after every game: going back to the
    // launcher restarts the app), unless the setup toast has the spot. /data/switch-emu/boost-hint-off
    // turns it off.
    else if (static bool s_boost_hint_done = false; !s_boost_hint_done) {
        s_boost_hint_done = true;
        if (ps4_started_from_home() && ps4_is_pro_console() && !ps4_is_pro_mode() && !ps4_is_boost_mode()) {
            const bool off = FileExists("boost-hint-off");
            ps4_boot_trace(off ? "launcher: PS4 Pro with Boost Mode off - hint OFF (boost-hint-off)"
                               : "launcher: PS4 Pro with Boost Mode off - hint shown (off switch boost-hint-off)");
            if (!off)
                ps4_launcher_toast(N_("PS4 Pro: turn on Boost Mode (Settings > System) for about 30% more speed"));
        }
    }
    ps4_launcher_show(true);
    ps4_remote_set_context(kRemoteLauncher);
    // 0.7.0 (agent A): tester mode - the review of the last game session (shown after any error page).
    static std::vector<uint32_t> review_icon;
    if (const char* reviewed = ps4_tester_prepare_review(prefs.remote)) {
        review_icon = CachedIcon(reviewed);
        ps4_tester_show_review(review_icon.empty() ? nullptr : review_icon.data());
    }
    // 0.9.0 (agent Y): the first-boot setup (once; it ends on the setup page, so no setup guide now).
    const bool first_boot = ps4_firstboot_wanted(prefs.remote);
    ps4_error_setup_guide_hold(first_boot);
    // 0.7.0 (agent C): the last run's crash / frozen game, then the setup guide (error_screen.cpp).
    ps4_error_pages_begin(prefs.remote, setup.prod_keys, setup.title_keys, setup.firmware_files, int(games.size()));
    if (first_boot)
        ps4_firstboot_start(prefs.remote, setup.prod_keys, setup.firmware_files > 0, !games.empty());
    // 1.1.0 (agent BC): opt-in diagnosis reports - the choice (trace line); with Yes, a report from the
    // last run is queued and the queue sent in the background (diagnosis.cpp).
    ps4_diagnosis_launcher_start(prefs.remote);

    enum Row { kGraphics, kMode, kResolution, kGpuAccuracy, kButtons, kTestPads, kSpread, kPin, kMulticore, kFastmem,
               kAccuracy, kAsync, kProfiler, kBenchmarks, kInstall, kBackup, kUseGlobal, kOverlay, kOverlayCorner, kKeys,
               kFirmware, kLayout, kSort, kSaver, kAppVersion, kPs4Firmware, kDebugLog, kRemote, kRenderTest, kDevBuild,
               kAboutApp, kAboutAuthor, kAboutSource, kAboutBasedOn, kAboutLicense, kSetupCheck,
               kTesterMode, kTesterUsb, kSavesUsbBackup, kSavesUsbRestore, // (0.7.0 agent A: the last four)
               kCheckUpdates, // (0.7.0 agent B)
               kDevMode, kTesterId, // (0.8.0 agent F)
               kUsername, // (0.8.0 agent G)
               kInterface, // (0.8.2 agent J)
               kLanguage, kFirstBoot, kAboutFonts, // (0.9.0 agent Y)
               kAboutBoost, // (0.9.0 agent AC)
               kDiagnosis, // (1.1.0 agent BC)
               kSmooth }; // (1.1.0 agent BG)
    const std::string app_version = AppVersion(), ps4_firmware = Ps4Firmware();
    int& layout = prefs.layout;
    static const char* const kOverlayModes[] = {N_("Off"), N_("FPS"), N_("Detailed")};
    static const char* const kCorners[] = {N_("Top left"), N_("Top right"), N_("Bottom left"), N_("Bottom right")};
    static const char* const kSaverNames[] = {N_("Off"), N_("After 2 min"), N_("After 5 min"), N_("After 10 min")};
    std::string backup_value = N_("Back up now");
    static const char* const kResolutions[] = {N_("1x (native)"), "0.75x", "0.5x"};
    static const char* const kRenderTests[] = {N_("Normal"), N_("No drawing"), N_("Flat colours")};
    int tab = games.empty() ? kLauncherSettings : kLauncherGames, row = 0;
    bool rows_focus = false;   // settings: the rows (not the category list) have the focus
    bool start_game = false, start_suite = false, start_install = false;
    bool game_scope = false; // Settings tab: the selected game's own settings
    char install_value[160];
    snprintf(install_value, sizeof(install_value), "%s",
             (install_count == 1 ? TrF("{} file", install_count)
              : install_count    ? TrF("{} files", install_count)
                                 : std::string(Tr("Nothing to install"))).c_str());
    const auto game_opts_path = [&](int g) { return std::string(kTitlesDir) + games[size_t(g)] + ".opts"; };
    Options game_opts = global;
    bool game_has_opts = false;
    int game_opts_for = -1;
    IdleTimer idle;
    bool wake_block = false; // the screensaver just closed: ignore input until everything is let go
    bool boot_ok_noted = false;
    bool follow_dev_mode = false; // 0.8.0 (agent F): Dev mode was switched: keep its row selected
    char dev_value[96] = "";
    double dev_value_at = 0; // when to look at the dev build again
    Ps4LauncherPad pad_view[kLauncherMaxPads];
    for (;;) {
        // The selected game's own settings (loaded when the selection changes).
        if (!games.empty() && game_opts_for != game) {
            game_opts = global;
            game_has_opts = LoadOptionsFile(game_opts_path(game), game_opts);
            game_opts_for = game;
        }
        if (games.empty())
            game_scope = false;
        Options& o = game_scope ? game_opts : global;
        // The rows, category by category (a game's own settings: only what a game can have).
        std::vector<std::pair<int, const char*>> layout_rows = {
            {kGraphics, N_("Graphics")}, {kMode, N_("Graphics")}, {kResolution, N_("Graphics")}, {kGpuAccuracy, N_("Graphics")},
            {kSmooth, N_("Graphics")}, // (1.1.0 agent BG)
            {kMulticore, N_("Performance")}, {kFastmem, N_("Performance")}, {kAccuracy, N_("Performance")},
            {kAsync, N_("Performance")}, {kSpread, N_("Performance")}, {kPin, N_("Performance")},
            {kButtons, N_("Controls")}, {kTestPads, N_("Controls")},
            {kOverlay, N_("Overlay & debug")}, {kOverlayCorner, N_("Overlay & debug")}, {kProfiler, N_("Overlay & debug")},
            {kDebugLog, N_("Overlay & debug")},
        };
        if (game_scope) {
            layout_rows.push_back({kRenderTest, N_("Tools")});
            layout_rows.push_back({kUseGlobal, N_("This game")});
        } else {
            layout_rows.insert(layout_rows.end(), {{kLayout, N_("Launcher")}, {kSort, N_("Launcher")}, {kSaver, N_("Launcher")},
                                                   {kInterface, N_("Launcher")}, // (0.8.2 agent J: last, so the rows before keep their place)
                                                   {kLanguage, N_("Launcher")}, // (0.9.0 agent Y: last too)
                                                   {kInstall, N_("Tools")}, {kBackup, N_("Tools")}, {kBenchmarks, N_("Tools")}, {kRemote, N_("Tools")},
                                                   {kRenderTest, N_("Tools")}, {kDevBuild, N_("Tools")},
                                                   {kSavesUsbBackup, N_("Saves")}, {kSavesUsbRestore, N_("Saves")},
                                                   {kTesterMode, N_("Tester")}, {kTesterUsb, N_("Tester")},
                                                   {kKeys, N_("System")}, {kFirmware, N_("System")}, {kSetupCheck, N_("System")}, {kUsername, N_("System")},
                                                   {kAppVersion, N_("System")}, {kCheckUpdates, N_("System")}, {kPs4Firmware, N_("System")},
                                                   {kFirstBoot, N_("System")}, // (0.9.0 agent Y: last in System)
                                                   {kDiagnosis, N_("System")}, // (1.1.0 agent BC: after it)
                                                   // The app's credits (the NOTICE file's GPL 7(b) author credit).
                                                   {kAboutApp, N_("About")}, {kAboutAuthor, N_("About")}, {kAboutSource, N_("About")},
                                                   {kAboutBasedOn, N_("About")}, {kAboutLicense, N_("About")},
                                                   {kAboutFonts, N_("About")}}); // (0.9.0 agent Y)
            // 0.8.0 (agent F, edition.cpp): Dev mode last in Tools; off hides the testing settings.
            // The tester ID in About.
            const auto at = [&](int id) {
                return std::find_if(layout_rows.begin(), layout_rows.end(), [&](const auto& r) { return r.first == id; });
            };
            layout_rows.insert(at(kSavesUsbBackup), {kDevMode, N_("Tools")});
            if (ps4_edition_tester_id()[0])
                layout_rows.insert(at(kAboutApp) + 1, {kTesterId, N_("About")});
            // 0.9.0 (agent AC): on a PS4 Pro, whether Boost Mode is on (last in About).
            if (ps4_is_pro_console())
                layout_rows.push_back({kAboutBoost, N_("About")});
            if (!ps4_dev_mode())
                std::erase_if(layout_rows, [](const auto& r) {
                    return r.first == kTesterMode || r.first == kTesterUsb || r.first == kRemote ||
                           r.first == kBenchmarks || r.first == kDevBuild;
                });
        }
        constexpr int kSharedRows = 17; // the per-game categories' rows, first in both scopes
        std::vector<int> ids;
        std::vector<std::string> cats;
        for (const auto& [id, cat] : layout_rows)
            ids.push_back(id), cats.push_back(cat);
        if (follow_dev_mode) { // (0.8.0 agent F: the rows before it came or went)
            follow_dev_mode = false;
            if (const auto it = std::find(ids.begin(), ids.end(), int(kDevMode)); it != ids.end())
                row = int(it - ids.begin());
        }
        char keys_value[160], firmware_value[160];
        snprintf(keys_value, sizeof(keys_value), "%s",
                 setup.prod_keys && setup.title_keys ? N_("Found")
                 : setup.prod_keys                   ? N_("title.keys missing")
                 : setup.title_keys                  ? N_("prod.keys missing")
                                                     : N_("Missing"));
        if (setup.firmware_files > 0)
            snprintf(firmware_value, sizeof(firmware_value), "%s", TrF("Installed ({} files)", setup.firmware_files).c_str());
        else
            snprintf(firmware_value, sizeof(firmware_value), N_("Missing"));
        // Settings > Tools > Dev build (looked at once a second: a stat and two small files).
        if (const double now = MonoNow(); now >= dev_value_at) {
            dev_value_at = now + 1.0;
            ps4_dev_settings_value(dev_value, sizeof(dev_value));
        }
        row = std::clamp(row, 0, int(ids.size()) - 1);
        int saver_index = 0;
        for (int i = 0; i < 4; i++)
            if (kSaverChoices[i] == prefs.saver)
                saver_index = i;
        std::vector<Ps4LauncherSetting> settings;
        for (const int id : ids) {
            switch (id) {
            case kGraphics:
                settings.push_back({N_("Renderer"), o.graphics ? N_("Vulkan") : N_("Off"),
                                    N_("Vulkan draws the game on the PS4's GPU. Off runs without graphics and shows "
                                    "the status screen instead (CPU tests).")});
                break;
            case kRenderTest:
                settings.push_back({N_("Rendering test"), kRenderTests[!o.graphics ? 1 : o.flat_colours ? 2 : 0],
                                    N_("Where does the time go? No drawing: no graphics at all (CPU cost only). Flat "
                                    "colours: real shapes in plain colours, no textures (little shader work). "
                                    "Normal for playing.")});
                break;
            case kMode:
                settings.push_back({N_("Console mode"), o.handheld ? N_("Handheld") : N_("Docked"),
                                    N_("Handheld renders at 720p instead of 1080p: much less GPU work, often a big "
                                    "speed-up on the PS4. Docked looks sharper.")});
                break;
            case kResolution:
                settings.push_back({N_("Resolution"), kResolutions[o.resolution],
                                    N_("Renders below the game's own resolution for speed (the picture gets softer). "
                                    "1x is what the game asks for.")});
                break;
            case kGpuAccuracy:
                settings.push_back({N_("GPU accuracy"), o.gpu_high ? N_("High") : N_("Low"),
                                    N_("Low skips some exact GPU synchronisation for speed. Try High if a game shows "
                                    "missing or flickering graphics.")});
                break;
            case kSmooth: // (1.1.0 agent BG)
                settings.push_back({N_("Smooth frames"), o.smooth_frames ? N_("On") : N_("Off"),
                                    N_("Makes motion look smoother in games that run at a steady 25 to 58 fps by "
                                    "adding in-between frames. Adds a little input delay. Does not make the game run "
                                    "faster.")});
                break;
            case kButtons:
                settings.push_back({N_("Button layout"), o.cross_is_a ? N_("Cross = A") : N_("Switch positions"),
                                    N_("Switch positions: buttons sit where a Switch's would (Circle = A, Cross = B). "
                                    "Cross = A: Cross confirms, as on PlayStation.")});
                break;
            case kTestPads:
                settings.push_back({N_("Test controllers"), "",
                                    N_("Opens the Controllers tab: every input of each signed-in controller, its "
                                    "player number and a rumble test.")});
                break;
            case kSpread:
                settings.push_back({N_("Spread game threads"), o.spread_threads ? N_("On") : N_("Off"),
                                    N_("Lets the game's helper threads (music, loading) run on idle CPU cores: fewer "
                                    "lag spikes. Turn off if a game misbehaves.")});
                break;
            case kPin:
                settings.push_back({N_("Pin threads to cores"), o.pin_threads ? N_("On") : N_("Off"),
                                    N_("Experimental: gives the emulated CPU cores, the GPU thread and the Vulkan "
                                    "worker a PS4 core each. Compare the frame rate on and off.")});
                break;
            case kMulticore:
                settings.push_back({N_("Multi-core"), o.multicore ? N_("On") : N_("Off"),
                                    N_("Runs the Switch's CPU cores on separate PS4 cores. Faster; turn off only to "
                                    "test a game that misbehaves.")});
                break;
            case kFastmem:
                settings.push_back({N_("Fastmem"), o.fastmem ? N_("On") : N_("Off"),
                                    N_("Lets recompiled game code reach emulated memory directly. Much faster; off is "
                                    "only for testing.")});
                break;
            case kAccuracy:
                settings.push_back({N_("CPU accuracy"), o.cpu_unsafe ? N_("Unsafe") : N_("Auto"),
                                    N_("Unsafe skips some exact floating point behaviour for speed. Switch back to "
                                    "Auto if a game acts strangely.")});
                break;
            case kAsync:
                settings.push_back({N_("Async shaders"), o.async_shaders ? N_("On") : N_("Off"),
                                    N_("Builds new shaders in the background instead of pausing the game: less "
                                    "stutter, but things can be missing for a moment the first time.")});
                break;
            case kProfiler:
                settings.push_back({N_("Profiler"), o.profile ? N_("On") : N_("Off"),
                                    N_("Records where the time goes in /data/switch-emu/logs/samples.log every 10 s. "
                                    "Slightly slower; leave off for normal play.")});
                break;
            case kDebugLog:
                settings.push_back({N_("Debug mode"), o.debug_log ? N_("On") : N_("Off"),
                                    N_("Logs everything (controllers and players too) to logs/emulator.log, not only "
                                    "warnings and errors. Slower; takes effect when a game starts.")});
                break;
            case kOverlay:
                settings.push_back({N_("Performance overlay"), kOverlayModes[o.overlay],
                                    N_("The frame rate in a corner while playing; Detailed adds frame times, GPU "
                                    "waits, new shaders and free GPU memory. Also in the Home menu.")});
                break;
            case kOverlayCorner:
                settings.push_back({N_("Overlay position"), kCorners[o.overlay_corner],
                                    N_("Which corner of the screen the performance overlay sits in.")});
                break;
            case kBenchmarks:
                settings.push_back({N_("Run all benchmarks"), "",
                                    N_("Runs test.nro in 5 configurations, restarting the app between them, and shows "
                                    "the results at the end (logs/bench-results.txt).")});
                break;
            case kInstall:
                settings.push_back({N_("Install updates and DLC"), install_value,
                                    N_("Installs every .nsp in /data/switch-emu/install (updates and DLC for your "
                                    "games). The files move to install/installed afterwards.")});
                break;
            case kBackup:
                settings.push_back({N_("Back up saves"), backup_value.c_str(),
                                    N_("Copies all save data to /data/switch-emu/save-backups/<date and time>. To "
                                    "restore, copy a backup's folders back into nand/user/save.")});
                break;
            case kLayout:
                settings.push_back({N_("Games layout"), layout == kLayoutShelf ? N_("Shelf") : N_("Grid"),
                                    N_("Grid shows 21 games at a time. Shelf shows one row, the selected game large "
                                    "with its details, like a console's home screen.")});
                break;
            case kSort:
                settings.push_back({N_("Sort games"), kSortNames[prefs.sort],
                                    N_("The order of the games: the one played last first, the most hours first (play "
                                    "time counts while a game runs), or by name.")});
                break;
            case kRemote:
                settings.push_back({N_("Remote testing"), prefs.remote ? N_("On") : N_("Off"),
                                    N_("Lets a PC on your network run tests over FTP: scripts put in /data/switch-emu/"
                                    "remote/cmd.txt start games, press buttons and take screenshots. Leave off for "
                                    "normal play.")});
                break;
            case kDevBuild:
                settings.push_back({N_("Dev build"), dev_value,
                                    N_("A newer build put in /data/switch-emu/dev over FTP (tools/remote/ps4deploy.sh) "
                                    "runs instead of the installed one. Cross switches back to the installed version "
                                    "(nothing is deleted), or on again. Hold L1 while the app starts to skip it.")});
                break;
            case kSaver:
                settings.push_back({N_("Screensaver"), kSaverNames[saver_index],
                                    N_("A slow slideshow of your games' pictures when nothing is pressed for a while. "
                                    "Any button brings the launcher back.")});
                break;
            case kInterface: // (0.8.2 agent J)
                settings.push_back({N_("Interface"), prefs.ui && !NewUiOff() ? N_("New") : N_("Old"),
                                    NewUiOff() ? N_("The file new-ui-off in /data/switch-emu keeps the Old look. Delete it "
                                                 "to choose again.")
                                               : N_("New: black and white with large titles, made for the TV. Old: the "
                                                 "look of 0.8.0. Changes at once.")});
                break;
            case kAboutBoost: // 0.9.0 (agent AC): a PS4 Pro only
                settings.push_back({N_("Boost Mode"),
                                    ps4_is_pro_mode() ? N_("Pro mode") : ps4_is_boost_mode() ? N_("On") : N_("Off"),
                                    N_("PS4 Pro: turn on Boost Mode (Settings > System) for about 30% more speed")});
                break;
            case kAboutFonts: // 0.9.0 (agent Y): the fonts' and text libraries' credits (OFL / MIT)
                settings.push_back({N_("Fonts"), "Nunito, Noto Sans (SIL OFL 1.1)",
                                    N_("Text drawn with the Nunito and Noto Sans fonts (SIL Open Font License 1.1, "
                                       "licences in the package's fonts folder), shaped with HarfBuzz (MIT) and "
                                       "stb_truetype (public domain).")});
                break;
            case kLanguage: // 0.9.0 (agent Y)
                settings.push_back({N_("Language"), ps4_lang_info(ps4_lang_current()).native,
                                    N_("The launcher's language. The translations were made by AI: if something reads "
                                       "wrong, please tell us on GitHub.")});
                break;
            case kFirstBoot: // 0.9.0 (agent Y)
                settings.push_back({N_("First-boot setup"), "",
                                    N_("Shows the welcome steps again: language, username, and where your games, keys "
                                       "and firmware go.")});
                break;
            case kDiagnosis: // (1.1.0 agent BC, diagnosis.cpp)
                settings.push_back({N_("Send reports"), ps4_diagnosis_choice() == 1 ? N_("On") : N_("Off"),
                                    N_("Sends a short report when a game crashes or runs below 15 fps, to help speed "
                                       "up Omni-Station's development. No names, nothing that identifies your PS4. "
                                       "omni-station.com/privacy")});
                break;
            case kCheckUpdates: // (0.7.0 agent B, updater.cpp)
                settings.push_back({N_("Check for updates"), ps4_updater_settings_value(),
                                    N_("Looks for a new version of Omni-Station on GitHub (needs the internet). It asks "
                                    "before installing anything.")});
                break;
            case kAppVersion:
                settings.push_back({N_("Version"), app_version.c_str(),
                                    N_("Omni-Station, an unofficial Switch emulator for the PS4 based on Eden. Include "
                                    "this version and the PS4 line below in bug reports.")});
                break;
            case kAboutApp:
                settings.push_back({N_("Omni-Station"), app_version.c_str(),
                                    N_("Omni-Station by Olusen_Bg. The same version as Settings > System; include it "
                                    "in bug reports.")});
                break;
            case kAboutAuthor:
                settings.push_back({N_("Author"), N_("Olusen_Bg"), N_("Omni-Station by Olusen_Bg.")});
                break;
            case kAboutSource:
                settings.push_back({N_("Source code"), N_("github.com/OlusenBg/Omni-Station"),
                                    N_("The source code, releases and bug reports: https://github.com/OlusenBg/"
                                    "Omni-Station")});
                break;
            case kAboutBasedOn:
                settings.push_back({N_("Based on"), N_("PS4 Switch Emu, a port of the Eden emulator"),
                                    N_("Based on PS4 Switch Emu, a port of the Eden emulator (a Nintendo Switch "
                                    "emulator) to the PS4.")});
                break;
            case kAboutLicense:
                settings.push_back({N_("License"), N_("GNU GPL v3 or later"),
                                    N_("Free software under the GNU General Public License, version 3 or (at your "
                                    "option) any later version. It comes with no warranty.")});
                break;
            case kPs4Firmware:
                settings.push_back({N_("PS4"), ps4_firmware.c_str(),
                                    N_("The console's system software, its CPU clock as measured at start (a Pro runs "
                                    "~2.1 GHz with Boost Mode), and on a PS4 Pro whether Pro mode or Boost Mode is on.")});
                break;
            case kKeys:
                settings.push_back({N_("Keys"), keys_value,
                                    N_("prod.keys and title.keys from your own Switch go in /data/switch-emu/keys. "
                                    "Cross checks again.")});
                break;
            case kFirmware:
                settings.push_back({N_("Firmware"), firmware_value,
                                    N_("Your Switch's firmware: its .nca files, loose, in /data/switch-emu/nand/system/"
                                    "Contents/registered. Cross checks again.")});
                break;
            case kUsername: // 0.8.0 (agent G): ps4_username.cpp
                settings.push_back({N_("Username"), ps4_username_value(),
                                    N_("The name games call you (the Switch profile's name), at most 10 characters. "
                                    "Cross opens the keyboard. Your saves stay as they are.")});
                break;
            case kSetupCheck: // 0.7.0 (agent C)
                settings.push_back({N_("Setup check"), N_("Open"),
                                    N_("What Omni-Station needs from your own Switch (keys, firmware) and your games: "
                                    "what was found and where each missing file goes.")});
                break;
            case kDevMode: // 0.8.0 (agent F)
                settings.push_back({N_("Dev mode"), ps4_dev_mode() ? N_("On") : N_("Off"),
                                    N_("Shows the settings for testing: tester mode (a review after each game), copying "
                                    "the tester folder to USB, remote testing, benchmarks and dev builds. Off hides "
                                    "them and turns tester mode off.")});
                break;
            case kTesterId:
                settings.push_back({N_("Tester ID"), ps4_edition_tester_id(),
                                    N_("This copy of Omni-Station was made for you. The ID is written in every log and "
                                    "review, so your reports can be told apart.")});
                break;
            case kTesterMode: // 0.7.0 (agent A): tester_mode.cpp
                settings.push_back({N_("Tester mode"), ps4_tester_enabled() ? N_("On") : N_("Off"),
                                    N_("After each game: rate how it ran (0-5 stars) and say what went wrong. Each "
                                    "session's log and review go in /data/switch-emu/tester/<game>.")});
                break;
            case kTesterUsb:
                settings.push_back({N_("Copy tester folder to USB"), "",
                                    N_("Copies /data/switch-emu/tester to Omni-Station-tester on a USB drive, ready "
                                    "to zip and send. Nothing is deleted.")});
                break;
            case kSavesUsbBackup:
                settings.push_back({N_("Back up saves to USB"), "",
                                    N_("Copies all save data to Omni-Station-saves/<date and time> on a USB drive. "
                                    "Nothing is deleted.")});
                break;
            case kSavesUsbRestore:
                settings.push_back({N_("Restore saves from USB"), "",
                                    N_("Lists the backups on the USB drive, newest first, and asks before copying one "
                                    "back. Your current saves are kept in save-backup-before-restore first.")});
                break;
            case kUseGlobal:
                settings.push_back({N_("Use the settings for all games"), game_has_opts ? N_("Reset") : N_("In use"),
                                    N_("Removes this game's own settings: it follows the settings for all games "
                                    "again.")});
                break;
            }
        }
        // Categories, how each value is drawn, and (a game's own settings) what differs from all games.
        for (size_t j = 0; j < ids.size(); j++) {
            Ps4LauncherSetting& e = settings[j];
            e.group = layout_rows[j].second;
            switch (ids[j]) {
            case kSpread: case kPin: case kMulticore: case kFastmem: case kAsync: case kProfiler: case kDebugLog: case kRemote:
            case kTesterMode: case kDevMode:
            case kDiagnosis: // (1.1.0 agent BC)
            case kSmooth:    // (1.1.0 agent BG)
                e.kind = kSettingToggle;
                break;
            case kTestPads: case kBenchmarks: case kInstall: case kBackup: case kUseGlobal: case kDevBuild: case kSetupCheck:
            case kTesterUsb: case kSavesUsbBackup: case kSavesUsbRestore: case kCheckUpdates: case kUsername:
            case kFirstBoot: // (0.9.0 agent Y)
                e.kind = kSettingAction;
                break;
            case kKeys:
                e.kind = kSettingText;
                e.status = setup.prod_keys ? 1 : -1;
                break;
            case kFirmware:
                e.kind = kSettingText;
                e.status = setup.firmware_files > 0 ? 1 : -1;
                break;
            case kAppVersion: case kPs4Firmware: case kTesterId:
            case kAboutApp: case kAboutAuthor: case kAboutSource: case kAboutBasedOn: case kAboutLicense:
            case kAboutFonts: // (0.9.0 agent Y)
            case kAboutBoost: // (0.9.0 agent AC)
                e.kind = kSettingText;
                break;
            default:
                e.kind = kSettingChoice;
                break;
            }
            if (game_scope) {
                const Options& a = game_opts;
                const Options& b = global;
                switch (ids[j]) {
                case kGraphics: e.changed = a.graphics != b.graphics; break;
                case kRenderTest: e.changed = a.graphics != b.graphics || a.flat_colours != b.flat_colours; break;
                case kMode: e.changed = a.handheld != b.handheld; break;
                case kResolution: e.changed = a.resolution != b.resolution; break;
                case kGpuAccuracy: e.changed = a.gpu_high != b.gpu_high; break;
                case kSmooth: e.changed = a.smooth_frames != b.smooth_frames; break; // (1.1.0 agent BG)
                case kButtons: e.changed = a.cross_is_a != b.cross_is_a; break;
                case kSpread: e.changed = a.spread_threads != b.spread_threads; break;
                case kPin: e.changed = a.pin_threads != b.pin_threads; break;
                case kMulticore: e.changed = a.multicore != b.multicore; break;
                case kFastmem: e.changed = a.fastmem != b.fastmem; break;
                case kAccuracy: e.changed = a.cpu_unsafe != b.cpu_unsafe; break;
                case kAsync: e.changed = a.async_shaders != b.async_shaders; break;
                case kProfiler: e.changed = a.profile != b.profile; break;
                case kDebugLog: e.changed = a.debug_log != b.debug_log; break;
                case kOverlay: e.changed = a.overlay != b.overlay; break;
                case kOverlayCorner: e.changed = a.overlay_corner != b.overlay_corner; break;
                default: break;
                }
            }
        }
        ps4_launcher_set_settings(settings.data(), int(settings.size()));
        ps4_launcher_set_state(tab, game, row);
        ps4_launcher_set_settings_focus(rows_focus);
        ps4_launcher_set_layout(layout);
        ps4_launcher_set_ui(prefs.ui && !NewUiOff()); // (0.8.2 agent J; only a change redraws)
        ps4_launcher_set_info(install_count, pads.Ok());
        ps4_launcher_set_scope(game_scope ? (game_has_opts ? N_("Own settings") : N_("Same as all games")) : nullptr,
                               !games.empty());
        pads.SetTestMode(tab == kLauncherControllers);

        uint32_t pressed = pads.Poll() | ps4_remote_take_menu_buttons(); // (scripted presses: remote testing)
        ps4_launcher_set_pads(pad_view, pads.Fill(pad_view));
        // Remote testing: a script starts a game (one added since the list was read: read it again).
        if (char remote_game[256]; ps4_remote_take_launch(remote_game, sizeof(remote_game))) {
            auto found = std::find(games.begin(), games.end(), std::string(remote_game));
            if (found == games.end()) {
                games = ListGames();
                sort_games();
                publish_library();
                game_opts_for = -1;
                found = std::find(games.begin(), games.end(), std::string(remote_game));
            }
            if (found != games.end()) {
                game = int(found - games.begin());
                ps4_launcher_screensaver(false);
                ps4_boot_trace("menu: remote testing starts a game");
                start_game = true;
                break;
            }
            ps4_remote_launch_failed();
        }
        // Remote testing: a new dev build arrived (or the script's "update"): restart into it.
        if (ps4_remote_take_update()) {
            ps4_launcher_toast(N_("Starting the new dev build..."));
            ps4_boot_trace("menu: remote testing restarts into the dev build");
            usleep(300 * 1000);
            if (!ps4_exec_self()) {
                ps4_remote_update_failed();
                ps4_launcher_toast(N_("The dev build couldn't be started - see logs/boot-trace.log"));
            }
        }
        // The launcher is up and drawing: a dev build that got here starts fine.
        if (!boot_ok_noted) {
            boot_ok_noted = true;
            ps4_dev_boot_ok();
        }
        // 0.7.0 (agent C): an error page or the setup guide takes the input until it is closed.
        if (ps4_error_pages_input(pressed)) {
            usleep(16 * 1000);
            continue;
        }
        // 0.7.0 (agent A): the tester review / save restore screen takes the input while it shows.
        if (ps4_tester_review_poll(pressed)) {
            usleep(16 * 1000);
            continue;
        }
        // 0.8.0 (agent G): the PS4 keyboard for Settings > System > Username, while it is open.
        if (ps4_username_poll(pressed)) {
            usleep(16 * 1000);
            continue;
        }
        // 0.9.0 (agent Y): the first-boot setup takes the input while it shows.
        if (const int fb = ps4_firstboot_poll(pressed)) {
            if (fb >= 2) { // ended: the library's texts in the language chosen
                publish_library();
                if (fb == 2) {
                    setup = CheckSetup();
                    ps4_error_setup_page(setup.prod_keys, setup.title_keys, setup.firmware_files, int(games.size()));
                }
            }
            usleep(16 * 1000);
            continue;
        }
        // 0.8.0 (agent F): tester edition after 2026-12-24 - "This beta has ended" (edition.cpp).
        if (ps4_beta_notice_tick(pressed, prefs.remote)) {
            usleep(16 * 1000);
            continue;
        }
        // 0.7.0 (agent B): the updater's check at start and its dialogs (updater.cpp).
        if (ps4_updater_tick(pressed)) {
            ps4_diagnosis_dialog_lost(); // (1.1.0 agent BC: the consent popup comes back after it)
            usleep(16 * 1000);
            continue;
        }
        // 1.1.0 (agent BC): the diagnosis reports' consent popup, while the choice isn't made.
        if (ps4_diagnosis_tick(pressed)) {
            usleep(16 * 1000);
            continue;
        }
        // The screensaver: on after the chosen idle time; the input that closes it does nothing else.
        if (idle.Update(MonoNow(), pressed != 0 || pads.Activity(), prefs.saver))
            wake_block = true;
        ps4_launcher_screensaver(idle.on);
        if (wake_block || idle.on) {
            if (pads.Held() == 0 && !idle.on)
                wake_block = false;
            usleep(16 * 1000);
            continue;
        }
        const int old_tab = tab, old_game = game, old_row = row;
        const bool old_scope = game_scope, old_focus = rows_focus;
        bool changed_value = false, confirmed = false, backed = false;
        if (pressed & kL1)
            tab = std::max(0, tab - 1);
        if (pressed & kR1)
            tab = std::min(kLauncherTabCount - 1, tab + 1);
        if (tab != old_tab) {
            pressed &= ~(kL1 | kR1);
            if (tab == kLauncherSettings && old_tab != kLauncherSettings)
                rows_focus = false;
        }
        if (tab != old_tab) {
            // (a tab change takes the whole press)
        } else if (tab == kLauncherGames) {
            const int count = int(games.size());
            if (count > 0 && layout == kLayoutShelf) {
                // One row of games.
                if ((pressed & kLeft) && game > 0)
                    game--;
                if ((pressed & kRight) && game + 1 < count)
                    game++;
            } else if (count > 0) {
                // Grid of kLauncherColumns per row (status_screen.cpp draws it).
                if ((pressed & kLeft) && game > 0)
                    game--;
                if ((pressed & kRight) && game + 1 < count)
                    game++;
                if ((pressed & kUp) && game >= kLauncherColumns)
                    game -= kLauncherColumns;
                if ((pressed & kDown) && (game / kLauncherColumns + 1) * kLauncherColumns < count)
                    game = std::min(game + kLauncherColumns, count - 1);
            }
            if (count > 0 && (pressed & (kCross | kOptions))) {
                // 0.8.3 (agent U): a USB game whose drive was taken out: say so and read the list
                // again (it drops out) instead of starting a file that isn't there.
                if (struct stat st; stat(GamePath(games[size_t(game)]).c_str(), &st) != 0) {
                    ps4_boot_trace(("menu: " + games[size_t(game)] + " is gone (USB drive out?)").c_str());
                    ps4_launcher_toast(TrF("{} isn't there any more - is its USB drive plugged in?", titles[size_t(game)]).c_str());
                    const std::string selected = games[size_t(game)];
                    games = ListGames();
                    sort_games();
                    publish_library();
                    game_opts_for = -1;
                    game = std::min(game, std::max(int(games.size()) - 1, 0));
                    if (games.empty())
                        tab = kLauncherSettings;
                    usleep(16 * 1000);
                    continue;
                }
                start_game = true;
                break;
            }
            if (count > 0 && (pressed & kSquare)) { // this game's settings
                tab = kLauncherSettings;
                game_scope = true;
                row = 0;
                rows_focus = false;
            }
            if ((pressed & kTriangle) && install_count > 0) {
                start_install = true;
                break;
            }
        } else if (tab == kLauncherControllers) {
            // Every input shows live (status_screen.cpp); the triggers test the rumble (PadSet).
        } else {
            const int id = ids[size_t(row)];
            const int kind = settings[size_t(row)].kind;
            const bool value_row = kind == kSettingChoice || kind == kSettingToggle;
            bool act = false;
            if ((pressed & kSquare) && !games.empty()) {
                // The other scope. Both list the per-game categories first, in the same order: the
                // same row stays selected; from one the other doesn't have, its first category.
                game_scope = !game_scope;
                if (row >= kSharedRows)
                    row = 0, rows_focus = false;
            } else if (!rows_focus) {
                if (NavigateSettings(cats, row, rows_focus, pressed)) { // Circle: back to the games
                    tab = kLauncherGames;
                    backed = true;
                }
            } else if (pressed & (kUp | kDown | kCircle)) {
                NavigateSettings(cats, row, rows_focus, pressed & (kUp | kDown | kCircle));
                backed = (pressed & kCircle) != 0;
            } else if ((pressed & kLeft) && !value_row) { // nothing to choose: Left goes back too
                rows_focus = false;
                backed = true;
            } else {
                act = (pressed & kCross) || (value_row && (pressed & (kLeft | kRight)));
            }
            if (act) {
                const bool left = (pressed & kLeft) != 0, right = (pressed & kRight) != 0;
                // A switch: Left off, Right on, Cross flips it.
                const auto flip = [&](bool& v) {
                    const bool before = v;
                    v = left ? false : right ? true : !v;
                    return v != before;
                };
                bool did = true;
                switch (id) {
                case kLayout:
                    layout = (layout + 1) % kLayoutCount;
                    SaveLauncherPrefs(prefs);
                    break;
                case kSort: { // re-sorted now, the same game kept selected
                    prefs.sort = left ? (prefs.sort + kSortCount - 1) % kSortCount : (prefs.sort + 1) % kSortCount;
                    SaveLauncherPrefs(prefs);
                    const std::string selected = games.empty() ? "" : games[size_t(game)];
                    sort_games();
                    publish_library();
                    for (size_t i = 0; i < games.size(); i++)
                        if (games[i] == selected)
                            game = int(i);
                    game_opts_for = -1;
                    break;
                }
                case kRemote:
                    did = flip(prefs.remote);
                    SaveLauncherPrefs(prefs);
                    ps4_remote_enable(prefs.remote);
                    break;
                case kSaver:
                    prefs.saver = kSaverChoices[left ? (saver_index + 3) % 4 : (saver_index + 1) % 4];
                    SaveLauncherPrefs(prefs);
                    break;
                case kLanguage: { // 0.9.0 (agent Y): the languages that have a file, Left / Right / Cross
                    const int n = ps4_lang_count(), now = ps4_lang_current();
                    int next = now;
                    do
                        next = (next + (left ? n - 1 : 1)) % n;
                    while (next != now && !ps4_lang_available(next));
                    did = next != now && ps4_lang_select(next, true);
                    if (did)
                        publish_library();
                    break;
                }
                case kFirstBoot: // 0.9.0 (agent Y): the first-boot setup again
                    did = false;
                    confirmed = true;
                    setup = CheckSetup();
                    ps4_firstboot_start(prefs.remote, setup.prod_keys, setup.firmware_files > 0, !games.empty());
                    break;
                case kInterface: // (0.8.2 agent J) two choices: Left, Right and Cross all switch
                    if (NewUiOff()) {
                        did = false;
                        ps4_launcher_toast(N_("The file new-ui-off keeps the Old look"));
                    } else {
                        prefs.ui = prefs.ui ? 0 : 1;
                        SaveLauncherPrefs(prefs);
                    }
                    break;
                case kGraphics:
                    o.graphics = !o.graphics;
                    o.flat_colours = false; // Vulkan: normal drawing
                    break;
                case kRenderTest: { // Normal -> No drawing -> Flat colours (Left: backwards)
                    const int mode = !o.graphics ? 1 : o.flat_colours ? 2 : 0;
                    const int next = left ? (mode + 2) % 3 : (mode + 1) % 3;
                    o.graphics = next != 1;
                    o.flat_colours = next == 2;
                    break;
                }
                case kMode:
                    o.handheld = !o.handheld;
                    break;
                case kResolution:
                    o.resolution = left ? (o.resolution + 2) % 3 : (o.resolution + 1) % 3;
                    break;
                case kGpuAccuracy:
                    o.gpu_high = !o.gpu_high;
                    break;
                case kButtons:
                    o.cross_is_a = !o.cross_is_a;
                    break;
                case kSmooth: // (1.1.0 agent BG)
                    did = flip(o.smooth_frames);
                    break;
                case kSpread:
                    did = flip(o.spread_threads);
                    break;
                case kPin:
                    did = flip(o.pin_threads);
                    break;
                case kMulticore:
                    did = flip(o.multicore);
                    break;
                case kFastmem:
                    did = flip(o.fastmem);
                    break;
                case kAccuracy:
                    o.cpu_unsafe = !o.cpu_unsafe;
                    break;
                case kAsync:
                    did = flip(o.async_shaders);
                    break;
                case kProfiler:
                    did = flip(o.profile);
                    break;
                case kDebugLog:
                    did = flip(o.debug_log);
                    break;
                case kOverlay:
                    o.overlay = left ? (o.overlay + 2) % 3 : (o.overlay + 1) % 3;
                    break;
                case kOverlayCorner:
                    o.overlay_corner = left ? (o.overlay_corner + 3) % 4 : (o.overlay_corner + 1) % 4;
                    break;
                case kTestPads:
                    tab = kLauncherControllers;
                    did = false;
                    confirmed = true;
                    break;
                case kBenchmarks:
                    start_suite = true;
                    did = false;
                    break;
                case kInstall:
                    did = false;
                    if (install_count > 0)
                        start_install = true;
                    else
                        ps4_launcher_toast(N_("Nothing to install: put update/DLC .nsp files in /data/switch-emu/install"));
                    confirmed = true;
                    break;
                case kBackup:
                    did = false;
                    backup_value = BackUpSaves();
                    ps4_launcher_toast(TrF("Save backup: {}", backup_value).c_str());
                    confirmed = true;
                    break;
                case kDiagnosis: { // (1.1.0 agent BC) a switch: Left off, Right on, Cross flips it
                    bool on = ps4_diagnosis_choice() == 1;
                    did = flip(on);
                    if (did)
                        ps4_diagnosis_set_choice(on);
                    break;
                }
                case kCheckUpdates: // (0.7.0 agent B) the result shows in a dialog
                    did = false;
                    confirmed = true;
                    ps4_updater_check_now();
                    break;
                case kDevBuild: {
                    did = false;
                    confirmed = true;
                    char toast[512];
                    dev_value_at = 0; // show the new state at once
                    if (ps4_dev_settings_action(toast, sizeof(toast))) {
                        ps4_launcher_toast(toast);
                        ps4_sound_play(kSoundConfirm);
                        usleep(800 * 1000); // (the toast shows, the chime plays)
                        if (!ps4_exec_self())
                            ps4_launcher_toast(N_("Restart failed - see logs/boot-trace.log"));
                    } else {
                        ps4_launcher_toast(toast);
                    }
                    break;
                }
                case kUsername: // 0.8.0 (agent G): the keyboard; ps4_username_poll renames when it closes
                    did = false;
                    confirmed = true;
                    ps4_username_settings_action(prefs.remote);
                    break;
                case kSetupCheck: // 0.7.0 (agent C): the setup page (error_screen.cpp)
                    did = false;
                    setup = CheckSetup();
                    ps4_error_setup_page(setup.prod_keys, setup.title_keys, setup.firmware_files, int(games.size()));
                    confirmed = true;
                    break;
                case kKeys: case kFirmware:
                    did = false;
                    setup = CheckSetup();
                    ps4_launcher_toast(setup.Ready() ? N_("Keys and firmware found") : N_("Still missing - see the help text"));
                    confirmed = true;
                    break;
                case kDevMode: { // 0.8.0 (agent F)
                    bool on = ps4_dev_mode();
                    did = flip(on);
                    ps4_dev_mode_set(on);
                    follow_dev_mode = true;
                    break;
                }
                case kTesterMode: { // 0.7.0 (agent A)
                    bool on = ps4_tester_enabled();
                    did = flip(on);
                    ps4_tester_set_enabled(on);
                    break;
                }
                case kTesterUsb: case kSavesUsbBackup: case kSavesUsbRestore: {
                    did = false;
                    confirmed = true;
                    char toast[512];
                    if (id == kTesterUsb)
                        ps4_tester_copy_to_usb(toast, sizeof(toast));
                    else if (id == kSavesUsbBackup)
                        ps4_saves_backup_to_usb(toast, sizeof(toast));
                    else
                        ps4_saves_restore_from_usb(toast, sizeof(toast)); // opens its screen, or says why not
                    if (toast[0])
                        ps4_launcher_toast(toast);
                    break;
                }
                case kUseGlobal:
                    did = false;
                    if (game_has_opts) {
                        remove(game_opts_path(game).c_str());
                        game_opts_for = -1; // reload: back to the global settings
                        ps4_launcher_toast(TrF("{} uses the settings for all games", titles[size_t(game)]).c_str());
                        confirmed = true;
                    }
                    break;
                default:
                    did = false;
                    break;
                }
                // Keep choices even if Eden is closed from here.
                const bool option = id != kLayout && id != kSort && id != kSaver && id != kRemote && id != kTesterMode &&
                                    id != kDevMode && // (0.8.0 agent F)
                                    id != kInterface && // (0.8.2 agent J)
                                    id != kLanguage; // (0.9.0 agent Y: language.txt, not options.txt)
                if (did && option && game_scope) {
                    mkdir(kTitlesDir, 0777);
                    SaveOptionsFile(game_opts_path(game), game_opts);
                    if (!game_has_opts)
                        ps4_launcher_toast(TrF("{} now has its own settings", titles[size_t(game)]).c_str());
                    game_has_opts = true;
                } else if (did && option) {
                    SaveOptionsFile(kGlobalOptions, global);
                    if (game_opts_for >= 0 && !game_has_opts)
                        game_opts_for = -1; // a game without its own settings follows these
                }
                changed_value = did;
                if (start_suite || start_install)
                    break;
            }
        }
        // Sounds: moving around ticks, a value changing clicks, an action chimes, back falls.
        if (backed)
            ps4_sound_play(kSoundBack);
        else if (changed_value)
            ps4_sound_play(kSoundToggle);
        else if (confirmed || (rows_focus && !old_focus))
            ps4_sound_play(kSoundConfirm);
        else if (tab != old_tab || game != old_game || row != old_row || game_scope != old_scope)
            ps4_sound_play(kSoundMove);
        usleep(16 * 1000);
    }
    ps4_sound_play(start_game ? kSoundLaunch : kSoundConfirm);
    if (start_game && !games.empty()) {
        // The card zooms into the loading screen (also lets the chime finish).
        ps4_launcher_set_loading(titles[size_t(game)].c_str(), icons[size_t(game)].empty() ? nullptr : icons[size_t(game)].data());
        ps4_launcher_launch();
    } else {
        usleep(180 * 1000); // let the confirm chime finish before the port closes
    }
    // What this run uses: the started game's own settings, or the global ones.
    Options o = global;
    if (start_game && !games.empty())
        LoadOptionsFile(game_opts_path(game), o);
    ps4_launcher_show(false);
    if (start_suite) {
        remove(kResults);
        WriteSuiteIndex(0, true);
        g_suite_index = 0;
        WriteOptions(kSuite[0].options);
        ps4_status_set_stage("Benchmark suite 1/5: starting");
        ps4_boot_trace("menu: benchmark suite started");
        return;
    }
    if (start_install) {
        if (FILE* f = fopen("/data/switch-emu/install-now", "w"))
            fclose(f);
        ps4_status_set_stage("Installing updates and DLC...");
        ps4_boot_trace("menu: installing updates/DLC");
    }
    if (start_game && !games.empty()) {
        MarkPlayed(games[size_t(game)]);
        ps4_tester_session_start(games[size_t(game)].c_str(), titles[size_t(game)].c_str()); // 0.7.0 (agent A)
    }
    if (start_game && !games.empty())
        ps4_launcher_set_loading(titles[size_t(game)].c_str(), icons[size_t(game)].empty() ? nullptr : icons[size_t(game)].data());
    WriteOptions(o);
    if (!games.empty()) {
        WriteGameChoice(games[size_t(game)]);
        g_game_path = GamePath(games[size_t(game)]);
    }
    ps4_status_set_menu(nullptr, 0);
    char line[160];
    snprintf(line, sizeof(line), "menu: start %.60s (multi-core %d, fastmem %d, cpu-unsafe %d, graphics %d)",
             g_game_path.c_str(), o.multicore, o.fastmem, o.cpu_unsafe, o.graphics);
    ps4_boot_trace(line);
}

// The guest program exited. In a suite: record this run, then ask for a restart into the next one
// (done by ps4_menu_poll_restart on the main thread).
void ps4_menu_guest_exited() {
    // Eden calls the exit callback more than once.
    static bool s_handled = false;
    if (s_handled)
        return;
    s_handled = true;
    if (g_suite_index < 0) {
        // A program finished: back to the start menu. With Vulkan the status screen can't show
        // over the swap chain, so without this the last frame just stays up.
        if (FILE* f = fopen(kBackToMenu, "w"))
            fclose(f);
        ps4_status_set_stage("The program exited - back to the menu...");
        g_restart_requested = true;
        return;
    }
    usleep(800 * 1000); // let the status screen take in the benchmark's last lines
    char text[4096];
    ps4_status_copy_watch(text, sizeof(text));
    char integer[16], floating[16], memory[16], heap[16];
    FindResult(text, "integer", integer, sizeof(integer));
    FindResult(text, "float", floating, sizeof(floating));
    FindResult(text, "memory", memory, sizeof(memory));
    FindResult(text, "heap", heap, sizeof(heap));
    char summary[96];
    snprintf(summary, sizeof(summary), "int %s, float %s, mem %s, heap %s", integer, floating, memory, heap);
    AppendResult(g_suite_index, summary);
    const int next = g_suite_index + 1;
    if (next < kSuiteCount) {
        WriteSuiteIndex(next);
        g_restart_requested = true;
        ps4_status_set_stage("Benchmark suite: restarting for the next run...");
    } else {
        WriteSuiteIndex(-1);
        WriteOptions(kSuite[kSuiteCount - 1].options);
        ps4_status_watch_file(kResults, "Benchmark suite results");
        ps4_status_set_stage("Benchmark suite finished - results on the right. Press any button for the launcher.");
        ps4_boot_trace("menu: benchmark suite finished");
        g_wait_for_button = true;
    }
}

// The program to run (chosen in the menu; test.nro for the benchmark suite).
const char* ps4_menu_game_path() {
    return g_game_path.c_str();
}

// The program couldn't be loaded (Core::SystemResultStatus): say so, note it in the suite
// results, and restart to the menu or the next suite run. Doesn't return.
void ps4_menu_load_failed(int code, const char* path) {
    char line[320];
    snprintf(line, sizeof(line), "Could not load %s (error %d%s) - back to the menu in 5 s", path, code,
             code == 2 ? ": file missing or not a Switch program" : "");
    ps4_status_set_stage(line);
    ps4_boot_trace(line);
    if (g_suite_index >= 0) {
        char summary[64];
        snprintf(summary, sizeof(summary), "load failed (error %d)", code);
        AppendResult(g_suite_index, summary);
        const int next = g_suite_index + 1;
        WriteSuiteIndex(next < kSuiteCount ? next : -1);
    } else if (FILE* f = fopen(kBackToMenu, "w")) {
        fclose(f);
    }
    if (g_suite_index < 0)
        ps4_load_error_note(code, path); // 0.8.0 (agent H): the launcher shows why (error page)
    ps4_tester_session_end("the game could not be loaded"); // 0.7.0 (agent A)
    sleep(5);
    ps4_exec_self();
    for (;;)
        sleep(1);
}

// After an install run: show the result, then back to the menu. Doesn't return.
void ps4_menu_restart_to_menu(const char* message) {
    ps4_status_set_stage(message);
    ps4_boot_trace(message);
    if (FILE* f = fopen(kBackToMenu, "w"))
        fclose(f);
    sleep(6);
    ps4_exec_self();
    for (;;)
        sleep(1);
}

// Back to the launcher at once (in-game L3+R3). Doesn't return.
void ps4_menu_restart_now() {
    struct stat restart;
    ps4_tester_session_end(stat("/data/switch-emu/autostart", &restart) == 0 ? "restart game" : "quit to launcher"); // 0.7.0 (agent A)
    if (FILE* f = fopen(kBackToMenu, "w"))
        fclose(f);
    ps4_exec_self();
    for (;;)
        sleep(1);
}

// Called regularly from the main thread: performs a requested restart.
// Back to the launcher: the app restarts into it (as "Quit to launcher" does).
static void BackToLauncher(const char* why) {
    if (FILE* f = fopen(kBackToMenu, "w"))
        fclose(f);
    ps4_boot_trace(why);
    ps4_exec_self();
}

// The main loop's newly pressed buttons while the activity screen shows (no game on screen):
// Circle cancels a benchmark suite run; any button leaves a finished suite's results.
void ps4_menu_activity_input(bool any, bool circle) {
    if (g_wait_for_button && any) {
        BackToLauncher("menu: benchmark results closed");
    } else if (g_suite_index >= 0 && circle) {
        WriteSuiteIndex(-1);
        WriteOptions(kSuite[kSuiteCount - 1].options);
        ps4_status_set_stage("Benchmark suite cancelled - back to the launcher...");
        BackToLauncher("menu: benchmark suite cancelled");
    }
}

// After a crash (crashlog.cpp's signal handler, so only system calls): back to the launcher, or
// into the next benchmark run when a suite was running (it notes the crash and goes on).
// A dev build that crashed before starting a program goes back to the installed one (ps4_dev.cpp).
void ps4_menu_after_crash() {
    if (g_program_started && g_suite_index < 0) {
        const int fd = open(kBackToMenu, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd >= 0)
            close(fd);
    }
    ps4_dev_after_crash(g_program_started);
}

void ps4_menu_poll_restart() {
    if (!g_restart_requested)
        return;
    g_restart_requested = false;
    ps4_boot_trace(g_suite_index >= 0 ? "menu: restarting for the next benchmark run"
                                      : "menu: program exited, restarting to the menu");
    if (g_suite_index < 0)
        ps4_tester_session_end("the program exited"); // 0.7.0 (agent A)
    ps4_exec_self();
}

} // extern "C"
