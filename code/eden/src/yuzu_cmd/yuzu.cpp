// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2014 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <iostream>
#include <memory>
#include <mutex>
#include <regex>
#include <functional>
#include <chrono>
#include <cstdio>
#include <string>
#include "common/settings_enums.h"
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif
#define SDL_MAIN_USE_CALLBACKS 1
#include <SDL3/SDL_main.h>

#include <fmt/ostream.h>

#include "common/cityhash.h"
#include "common/fs/file.h"
#include "common/logging.h"
#include "common/param_package.h"
#include "common/scm_rev.h"
#include "common/settings.h"
#include "common/settings_enums.h"
#include "common/string_util.h"
#include "common/thread.h"
#include "common/sparse_large_vector.h"
#include "common/cpu_features.h"
#include "common/x64/rdtsc.h"
#include "core/core.h"
#include "core/file_sys/romfs.h"
#include "core/file_sys/vfs/vfs.h"
#include "core/file_sys/control_metadata.h" // 1.1.0 (agent BC): the game's version for diagnosis reports
#include "core/file_sys/patch_manager.h"
#include "core/hle/service/acc/profile_manager.h"
#include "core/perf_stats.h"
#include "core/core_timing.h"
#include "core/cpu_manager.h"
#include "core/crypto/key_manager.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/hle/service/am/applet_manager.h"
#include "core/device_memory.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/hle/service/filesystem/romfs_controller.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/svc.h"
#include "core/arm/debug.h"
#include "video_core/host1x/host1x.h"
#include "core/hle/kernel/k_thread.h"
#include "core/loader/loader.h"
#include "frontend_common/config.h"
#include <algorithm>
#include <strings.h>
#include <dirent.h>
#include "common/stb.h"
#include "frontend_common/content_manager.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "input_common/main.h"
#include "input_common/drivers/virtual_gamepad.h"
#include <cmath>
#include <cstdlib>
#include <condition_variable>
#include <fstream>
#include <sstream>
#include <thread>
#include "network/network.h"
#include "sdl_config.h"
#include "video_core/gpu.h"
#include "video_core/rasterizer_interface.h"
#include "video_core/renderer_base.h"
#include "video_core/upload_stats.h"
#include "core/frontend/framebuffer_layout.h"
#include "yuzu_cmd/emu_window/emu_window_sdl3.h"
#ifdef HAS_OPENGL
#include "yuzu_cmd/emu_window/emu_window_sdl3_gl.h"
#endif
#include "yuzu_cmd/emu_window/emu_window_sdl3_null.h"
#include "yuzu_cmd/emu_window/emu_window_sdl3_vk.h"

#ifdef _WIN32
// windows.h needs to be included before shellapi.h
#include <windows.h>
#include <shellapi.h>
#include "common/windows/timer_resolution.h"
#endif

#undef _UNICODE
#include <getopt.h>
#ifndef _MSC_VER
#include <unistd.h>
#endif

#if !defined(__OPENORBIS__)
#define PS4_TRACE(...) ((void)0)
#define PS4_STAGE(...) ((void)0)
#endif
#if defined(__OPENORBIS__)
#include <orbis/libkernel.h>
#include <orbis/SystemService.h>
#include <orbis/AudioOut.h>
#include <orbis/Pad.h>
#include <orbis/UserService.h>
#include <sys/stat.h>
#include <pthread.h>
#include <pthread_np.h>
extern "C" void ps4_boot_trace(const char* stage); // externals/ps4sup/crashlog.cpp
extern "C" void ps4_heartbeat();            // externals/ps4sup/sampler.cpp: the hang watchdog
extern "C" void ps4_hang_watchdog_start();
extern "C" void ps4_dump_host_threads(unsigned seconds);
extern "C" int ps4_thread_cpu_report(char* out, int cap); // externals/ps4sup/sampler.cpp (0.8.3)
extern "C" void ps4_heap_usage(unsigned long long* main_used, unsigned long long* main_size,
                               unsigned long long* overflow_used, unsigned long long* overflow_size); // dps4/ps4_runtime.cpp
extern "C" void ps4_heap_census_dump(const char* why); // dps4/ps4_runtime.cpp (0.8.2 heap-census; no-op without the flag)
extern "C" void ps4_dmem_top_report(const char* why); // dps4/ps4_runtime.cpp (1.1.0 dmem-top / heap-mid-map)
// externals/ps4sup/dps4/ps4_runtime.cpp (DolphinPS4)
extern "C" int ps4_exec_probe();
extern "C" const char* ps4rt_heap_source(void);
extern "C" size_t ps4rt_heap_size(void);
#define PS4_TRACE(...) ps4_boot_trace(fmt::format(__VA_ARGS__).c_str())
// externals/ps4sup/status_screen.cpp: on-screen status while there is no renderer.
extern "C" void ps4_status_start(const char* title);
extern "C" void ps4_status_stop();
extern "C" void ps4_status_set_stage(const char* stage);
extern "C" void ps4_status_watch_file(const char* path, const char* heading);
// externals/ps4sup/ps4_menu.cpp: start menu (DualShock 4) and the automatic benchmark suite.
extern "C" void ps4_menu_run();
void PS4ProfileAttach(Core::System& system); // ps4_profile.cpp (0.8.0 agent G): Username, first-start name
extern "C" void ps4_menu_activity_input(bool any, bool circle); // ps4_menu.cpp
extern "C" void ps4_menu_guest_exited();
extern "C" void ps4_menu_poll_restart();
extern "C" void ps4_menu_load_failed(int code, const char* path);
extern "C" void ps4_sampler_start(); // externals/ps4sup/sampler.cpp
extern "C" void ps4_menu_restart_to_menu(const char* message);
extern "C" void ps4_menu_restart_now();
extern "C" bool ps4_swapchain_overlay_begin();
extern "C" void ps4_swapchain_overlay_draw(void (*draw)(uint32_t*, const uint32_t*, int, void*), void* ctx);
extern "C" void ps4_swapchain_overlay_end();
extern "C" bool ps4_status_home_animating(); // status_screen.cpp
extern std::atomic<unsigned long long> ps4_fastmem_faults; // externals/ps4sup/stub.cpp
extern "C" unsigned long long ps4_gpu_wait_us(); // vk_swapchain.cpp
extern "C" void ps4_overlay_configure(int mode, int corner); // vk_present_manager.cpp
extern "C" int ps4_overlay_mode();
extern "C" void ps4_swapchain_show_loading(const char* progress); // vk_swapchain.cpp
extern "C" void ps4_loading_cache(unsigned done, unsigned total);    // status_screen.cpp
extern "C" void ps4_loading_starting_game();
extern "C" void ps4_loading_failed(const char* detail); // status_screen.cpp
extern "C" bool ps4_first_frame_shown();               // vk_swapchain.cpp
#include "ps4_remote.h"                                 // externals/ps4sup: remote testing
#include "ps4_dev.h"                                    // externals/ps4sup: dev builds
#include "error_screen.h"                               // externals/ps4sup: 0.7.0 frozen-game page
#include "load_error.h"                                 // externals/ps4sup: 0.8.0 unreadable game files
#include "usb_drive.h"                                  // externals/ps4sup: 0.8.3 games on a USB drive
static bool g_ps4_boot_stalled = false;                // the loading screen says so; Circle leaves
extern "C" unsigned ps4_cpu_mhz();   // externals/ps4sup/stub.cpp
extern "C" void ps4_trace_klog_start(); // externals/ps4sup/crashlog.cpp (0.8.2)
extern "C" bool ps4_is_pro_mode();
extern "C" bool ps4_is_pro_console(); // 0.8.3
extern "C" bool ps4_is_boost_mode();
static u64 g_ps4_session_start = 0; // SDL ticks when the game started, for the Home menu's play time

// Play time across sessions: /data/switch-emu/titles/<file>.play holds "<seconds> <sessions>" (the
// launcher shows it). Added to every 30 s while a game runs - leaving through the launcher (a
// LoadExec) or a crash loses at most that much; time in the Home menu doesn't count.
static struct {
    std::string path;
    long seconds = 0, sessions = 0;
    u64 counted_to = 0; // SDL ticks up to which time is counted
} g_ps4_play;

static void PS4PlaySave() {
    if (g_ps4_play.path.empty())
        return;
    const u64 now = SDL_GetTicks();
    const u64 whole = (now - g_ps4_play.counted_to) / 1000;
    g_ps4_play.seconds += long(whole);
    g_ps4_play.counted_to += whole * 1000;
    if (FILE* f = fopen(g_ps4_play.path.c_str(), "w")) {
        fprintf(f, "%ld %ld\n", g_ps4_play.seconds, g_ps4_play.sessions);
        fclose(f);
    }
}

static void PS4PlayStart(const std::string& filepath) {
    mkdir("/data/switch-emu/titles", 0777);
    g_ps4_play.path = "/data/switch-emu/titles/" + filepath.substr(filepath.rfind('/') + 1) + ".play";
    if (FILE* f = fopen(g_ps4_play.path.c_str(), "r")) {
        if (fscanf(f, "%ld %ld", &g_ps4_play.seconds, &g_ps4_play.sessions) != 2)
            g_ps4_play.seconds = g_ps4_play.sessions = 0;
        fclose(f);
    }
    g_ps4_play.sessions++;
    g_ps4_play.counted_to = SDL_GetTicks();
    PS4PlaySave();
}

// 0.9.0-dev3 (agent AB): a game that starts another of its programs (ExecuteProgram: Super Mario 3D
// All-Stars' collection menu starts each game as program 1..3, and they go back with program 0).
// Qt shuts the game down and boots the same file with the program index; here the request goes the
// way of the Home menu's "Restart game": the callback (a guest service thread) writes
// /data/switch-emu/exec-program (index, previous program id, the file, and the user channel the
// game hands over), creates autostart, and the main loop restarts the app (ps4_menu_restart_now);
// the launcher starts the same game again at once and SDL_AppInit takes the note (one use, at most
// 2 min old, same file). A sub-program that then can't be loaded gets the failed-load page.
// Off switch: /data/switch-emu/exec-program-off (the old "must be initialized by the frontend" freeze).
constexpr const char* kPs4ExecProgramNote = "/data/switch-emu/exec-program";
static std::atomic<int> g_ps4_exec_program{-1}; // the requested program index; -1 none, -2 failed, -3 busy
static int g_ps4_exec_failed_index = 0;          // with -2: the index that was asked for

static bool PS4ExecProgramOff() {
    struct stat st;
    return stat("/data/switch-emu/exec-program-off", &st) == 0;
}

static bool PS4ExecProgramWrite(int index, u64 previous_program_id, const std::string& path,
                                const std::vector<std::vector<u8>>& channel) {
    FILE* f = fopen(kPs4ExecProgramNote, "wb");
    if (!f)
        return false;
    bool ok = fprintf(f, "OSEP1 %d %llx %lld\n%s\n%u\n", index, (unsigned long long)previous_program_id,
                      (long long)time(nullptr), path.c_str(), unsigned(channel.size())) > 0;
    for (const auto& entry : channel) {
        const unsigned size = unsigned(entry.size());
        ok = ok && fprintf(f, "%u\n", size) > 0 && (size == 0 || fwrite(entry.data(), 1, size, f) == size);
    }
    ok = (fclose(f) == 0) && ok;
    if (!ok)
        remove(kPs4ExecProgramNote);
    return ok;
}

// The note left by the last process for this file: fills params and the user channel, removes the
// note. The program index, or -1 (no note / not this file / too old / unreadable).
static int PS4ExecProgramTake(Core::System& system, const std::string& path,
                              Service::AM::FrontendAppletParameters& params) {
    FILE* f = fopen(kPs4ExecProgramNote, "rb");
    if (!f)
        return -1;
    int index = -1;
    unsigned long long previous_id = 0;
    long long written = 0;
    unsigned count = 0;
    char file[1024] = "";
    bool ok = fscanf(f, "OSEP1 %d %llx %lld\n", &index, &previous_id, &written) == 3 &&
              fgets(file, sizeof(file), f) != nullptr && fscanf(f, "%u\n", &count) == 1 && count <= 64;
    if (ok) {
        file[strcspn(file, "\n")] = 0;
        ok = path == file && index >= 0 && index < 16 && llabs((long long)time(nullptr) - written) <= 120;
    }
    std::vector<std::vector<u8>> channel;
    for (unsigned i = 0; ok && i < count; i++) {
        unsigned size = 0;
        ok = fscanf(f, "%u", &size) == 1 && fgetc(f) == '\n' && size <= (1u << 20);
        if (ok) {
            channel.emplace_back(size);
            ok = size == 0 || fread(channel.back().data(), 1, size, f) == size;
        }
    }
    fclose(f);
    remove(kPs4ExecProgramNote);
    if (!ok) {
        PS4_TRACE("game: exec-program note ignored (another file, too old or unreadable)");
        return -1;
    }
    params.program_index = index;
    params.launch_type = Service::AM::LaunchType::ApplicationInitiated;
    if (previous_id > u64(Service::AM::AppletProgramId::MaxProgramId)) {
        params.previous_program_index = s32(previous_id - FileSys::GetBaseTitleID(previous_id));
        params.program_id = previous_id;
    }
    system.GetUserChannel() = std::move(channel);
    PS4_TRACE("game: starting sub-program {} (previous program {:016X}, {} user channel entries)", index,
              previous_id, count);
    return index;
}
#define PS4_STAGE(...) ps4_status_set_stage(fmt::format(__VA_ARGS__).c_str())

// The launcher's library: a game's real title and icon, read from its file into
// /data/switch-emu/titles/<file>.txt and .jpg (what ps4_menu.cpp shows). False: neither could be read.
static bool PS4CacheTitle(Core::System& system, const std::string& filepath) {
    const auto file = system.GetFilesystem()->OpenFile(filepath, FileSys::OpenMode::Read);
    if (!file)
        return true; // (gone: nothing to mark)
    const auto loader = Loader::GetLoader(system, file);
    if (!loader)
        return false;
    const std::string base = filepath.substr(filepath.rfind('/') + 1);
    mkdir("/data/switch-emu/titles", 0777);
    std::string title;
    if (loader->ReadTitle(title) == Loader::ResultStatus::Success && !title.empty()) {
        if (FILE* f = fopen(("/data/switch-emu/titles/" + base + ".txt").c_str(), "w")) {
            fputs(title.c_str(), f);
            fclose(f);
        }
    }
    std::vector<u8> icon;
    if (loader->ReadIcon(icon) == Loader::ResultStatus::Success && !icon.empty()) {
        if (FILE* f = fopen(("/data/switch-emu/titles/" + base + ".jpg").c_str(), "wb")) {
            fwrite(icon.data(), 1, icon.size(), f);
            fclose(f);
        }
    }
    PS4_TRACE("library: {}: \"{}\", icon {} bytes", base, title, icon.size());
    return !title.empty() || !icon.empty();
}

// Before the launcher: reads the title and icon of every game (.nsp, .xci) not read yet, so the
// library shows them before a game's first start. Reading a file runs behind a marker
// (titles/<file>.scanning); if it crashed the app, the next start marks that file .unreadable and
// skips it from then on.
static void PS4ScanLibrary(Core::System& system) {
    constexpr const char* kGames = "/data/switch-emu/games/";
    constexpr const char* kTitles = "/data/switch-emu/titles/";
    struct stat st;
    if (stat("/data/switch-emu/keys/prod.keys", &st) != 0)
        return; // .nsp and .xci can't be read without the keys
    std::vector<std::string> todo, todo_paths;
    // 0.8.3 (agent U): the games on a USB drive too (read only; their titles go to titles/ as usual).
    std::vector<std::pair<std::string, std::string>> files; // name, full path
    if (DIR* dir = opendir(kGames)) {
        while (dirent* entry = readdir(dir))
            files.emplace_back(entry->d_name, kGames + std::string(entry->d_name));
        closedir(dir);
    }
    for (const Ps4UsbGame& g : ps4_usb_games_scan())
        if (std::none_of(files.begin(), files.end(), [&](const auto& f) { return f.first == g.file; }))
            files.emplace_back(g.file, g.path);
    std::sort(files.begin(), files.end());
    {
        for (const auto& [name, path] : files) {
            if (name.size() < 5)
                continue;
            std::string ext = name.substr(name.size() - 4);
            for (char& c : ext)
                c = char(tolower(c));
            if (ext != ".nsp" && ext != ".xci")
                continue;
            const std::string base = kTitles + name;
            if (stat((base + ".scanning").c_str(), &st) == 0) {
                rename((base + ".scanning").c_str(), (base + ".unreadable").c_str());
                PS4_TRACE("library: {} crashed the app while being read; skipped from now on", name);
                continue;
            }
            if (stat((base + ".txt").c_str(), &st) != 0 && stat((base + ".unreadable").c_str(), &st) != 0 &&
                !ps4_library_unreadable(name.c_str())) // 0.8.0: unreadable, unchanged since
                todo.push_back(name), todo_paths.push_back(path);
        }
    }
    if (todo.empty())
        return;
    mkdir(kTitles, 0777);
    system.SetContentProvider(std::make_unique<FileSys::ContentProviderUnion>());
    system.SetFilesystem(std::make_shared<FileSys::RealVfsFilesystem>());
    system.GetFileSystemController().CreateFactories(*system.GetFilesystem());
    for (size_t i = 0; i < todo.size(); i++) {
        PS4_STAGE("Reading game info ({} of {})", i + 1, todo.size());
        const std::string marker = kTitles + todo[i] + ".scanning";
        if (FILE* f = fopen(marker.c_str(), "w"))
            fclose(f);
        bool readable = false;
        try {
            readable = PS4CacheTitle(system, todo_paths[i]);
        } catch (const std::exception& e) {
            PS4_TRACE("library: {}: {}", todo[i], e.what());
        }
        ps4_library_note_read(todo_paths[i].c_str(), readable); // 0.8.0: marks / unmarks
        remove(marker.c_str());
    }
}

// Menu "Install updates/DLC": installs every .nsp in /data/switch-emu/install into the emulated user
// NAND (Eden applies updates and DLC from there when the base game starts), moves the installed
// files to /data/switch-emu/install/installed/, then restarts to the menu. Doesn't return.
static void PS4InstallPending(Core::System& system) {
    constexpr const char* kDir = "/data/switch-emu/install";
    std::vector<std::string> files;
    if (DIR* dir = opendir(kDir)) {
        while (dirent* entry = readdir(dir)) {
            const std::string name = entry->d_name;
            if (name.size() > 4 && strcasecmp(name.c_str() + name.size() - 4, ".nsp") == 0)
                files.push_back(name);
        }
        closedir(dir);
    }
    std::sort(files.begin(), files.end());
    mkdir("/data/switch-emu/install/installed", 0777);
    int ok = 0, failed = 0, base = 0;
    for (size_t i = 0; i < files.size(); i++) {
        const std::string path = std::string(kDir) + "/" + files[i];
        int last_percent = -1;
        const auto progress = [&](size_t total, size_t done) {
            const int percent = total ? int(done * 100 / total) : 0;
            if (percent != last_percent) {
                last_percent = percent;
                PS4_STAGE("Installing {} ({}/{}): {}%", files[i], i + 1, files.size(), percent);
            }
            return false; // never cancel
        };
        const auto result = ContentManager::InstallNSP(system, *system.GetFilesystem(), path, progress);
        const char* what = "failed";
        switch (result) {
        case ContentManager::InstallResult::Success:
        case ContentManager::InstallResult::Overwrite:
            what = result == ContentManager::InstallResult::Success ? "installed" : "reinstalled";
            ok++;
            rename(path.c_str(), (std::string(kDir) + "/installed/" + files[i]).c_str());
            break;
        case ContentManager::InstallResult::BaseInstallAttempted:
            what = "is a base game - put it in /data/switch-emu/games instead";
            base++;
            break;
        default:
            failed++;
            break;
        }
        PS4_TRACE("install: {} {}", files[i], what);
    }
    char summary[200];
    snprintf(summary, sizeof(summary),
             "Install finished: %d installed, %d failed, %d base games (belong in /data/switch-emu/games). Back to the menu...",
             ok, failed, base);
    ps4_menu_restart_to_menu(summary);
}
extern "C" const char* ps4_menu_game_path();
#elif defined(_WIN32)
extern "C" {
// tells Nvidia and AMD drivers to use the dedicated GPU by default on laptops with switchable
// graphics
__declspec(dllexport) unsigned long NvOptimusEnablement = 0x00000001;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
}
#endif

// RomFS self-test (debugging): every file of the game's RomFS read the way a game reads it - through
// the decrypting storage layers, in 2 MiB pieces - with a hash per file, so two machines' lists can
// be diffed (a PS4-only data corruption shows up as the files that differ). PS4: an empty file
// /data/switch-emu/romfs-test (output logs/romfs-hashes.txt); PC: EDEN_ROMFS_TEST=<output path>.
static void RomfsSelfTest(Core::System& system, const std::string& filepath, const std::string& out_path) {
    // The RomFS the game itself sees: the base with the installed update applied.
    FileSys::VirtualFile romfs;
    std::shared_ptr<Service::FileSystem::RomFsController> romfs_controller;
    std::shared_ptr<Service::FileSystem::SaveDataController> save_controller;
    u64 program_id = 0;
    if (const auto* process = system.ApplicationProcess(); process &&
        system.GetFileSystemController().OpenProcess(&program_id, &save_controller, &romfs_controller,
                                                     process->GetProcessId()) == ResultSuccess &&
        romfs_controller)
        romfs = romfs_controller->OpenRomFSCurrentProcess();
    {
        // Which RomFS is this: the base's or an update's? (Sizes and the first 512 bytes of each.)
        const auto file = system.GetFilesystem()->OpenFile(filepath, FileSys::OpenMode::Read);
        const auto loader = file ? Loader::GetLoader(system, file) : nullptr;
        FileSys::VirtualFile base;
        if (loader)
            loader->ReadRomFS(base);
        const auto head = [](const FileSys::VirtualFile& f) -> u64 {
            if (!f) return 0;
            std::array<u8, 512> b{};
            return Common::CityHash64(reinterpret_cast<const char*>(b.data()), f->Read(b.data(), b.size(), 0));
        };
        const auto base_nca = system.GetContentProvider().GetEntry(program_id, FileSys::ContentRecordType::Program);
        LOG_WARNING(Loader, "romfs-test: program {:016X}; base romfs size {:#x} head {:016x}; patched size {:#x} head {:016x}; "
                    "provider's program NCA {} (romfs size {:#x}, update {})", program_id,
                    base ? base->GetSize() : 0, head(base), romfs ? romfs->GetSize() : 0, head(romfs),
                    base_nca ? base_nca->GetName() : "none", base_nca && base_nca->GetRomFS() ? base_nca->GetRomFS()->GetSize() : 0,
                    base_nca ? base_nca->IsUpdate() : false);
    }
    if (!romfs) {
        const auto file = system.GetFilesystem()->OpenFile(filepath, FileSys::OpenMode::Read);
        const auto loader = file ? Loader::GetLoader(system, file) : nullptr;
        if (!loader || loader->ReadRomFS(romfs) != Loader::ResultStatus::Success || !romfs)
            return;
    }
    const auto root = FileSys::ExtractRomFS(romfs);
    std::FILE* out = std::fopen(out_path.c_str(), "w");
    if (!root || !out)
        return;
    std::vector<u8> chunk(2u << 20);
    u64 files = 0, bytes = 0;
    const auto start = std::chrono::steady_clock::now();
    std::function<void(const FileSys::VirtualDir&, const std::string&)> walk = [&](const FileSys::VirtualDir& dir,
                                                                                   const std::string& path) {
        auto subdirs = dir->GetSubdirectories();
        std::sort(subdirs.begin(), subdirs.end(), [](const auto& a, const auto& b) { return a->GetName() < b->GetName(); });
        auto entries = dir->GetFiles();
        std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) { return a->GetName() < b->GetName(); });
        for (const auto& f : entries) {
            const u64 size = f->GetSize();
            u64 h = 0;
            size_t short_reads = 0;
            char magic[9] = "-";
            if (u8 head[4]{}; size >= 4 && f->Read(head, 4, 0) == 4)
                std::snprintf(magic, sizeof(magic), "%02x%02x%02x%02x", head[0], head[1], head[2], head[3]);
            for (u64 off = 0; off < size; off += chunk.size()) {
                const size_t want = size_t(std::min<u64>(chunk.size(), size - off));
                const size_t got = f->Read(chunk.data(), want, off);
                short_reads += got != want;
                h = Common::CityHash64WithSeed(reinterpret_cast<const char*>(chunk.data()), got, h);
            }
            std::fprintf(out, "%s/%s %llu %016llx %s%s\n", path.c_str(), f->GetName().c_str(), (unsigned long long)size,
                         (unsigned long long)h, magic, short_reads ? " SHORT" : "");
            files++, bytes += size;
        }
        for (const auto& d : subdirs)
            walk(d, path + "/" + d->GetName());
    };
    walk(root, "");
    std::fclose(out);
    PS4_TRACE("romfs-test: {} files, {} MiB hashed in {:.0f} s -> {}", files, bytes >> 20,
              std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), out_path);
}


static void PrintHelp(const char* argv0) {
    std::cout << "Usage: " << argv0
              << " [options] <filename>\n"
                 "-c, --config          Load the specified configuration file\n"
                 "-f, --fullscreen      Start in fullscreen mode\n"
                 "-g, --game            File path of the game to load\n"
                 "-h, --help            Display this help and exit\n"
                 "-m, --multiplayer=nick:password@address:port"
                 " Nickname, password, address and port for multiplayer\n"
                 "-p, --program         Pass following string as arguments to executable\n"
                 "-u, --user            Select a specific user profile from 0 to 7\n"
                 "-d, --debug           Run the GDB stub on a port from 1 to 65535\n"
                 "-v, --version         Output version information and exit\n";
}

static void PrintVersion() {
    std::cout << "Eden " << Common::g_scm_branch << " " << Common::g_scm_desc << std::endl;
}

static void OnStateChanged(const Network::RoomMember::State& state) {
    switch (state) {
    case Network::RoomMember::State::Idle:
        LOG_DEBUG(Network, "Network is idle");
        break;
    case Network::RoomMember::State::Joining:
        LOG_DEBUG(Network, "Connection sequence to room started");
        break;
    case Network::RoomMember::State::Joined:
        LOG_DEBUG(Network, "Successfully joined to the room");
        break;
    case Network::RoomMember::State::Moderator:
        LOG_DEBUG(Network, "Successfully joined the room as a moderator");
        break;
    default:
        break;
    }
}

static void OnNetworkError(const Network::RoomMember::Error& error) {
    switch (error) {
    case Network::RoomMember::Error::LostConnection:
        LOG_DEBUG(Network, "Lost connection to the room");
        break;
    case Network::RoomMember::Error::CouldNotConnect:
        LOG_ERROR(Network, "Error: Could not connect");
        exit(1);
        break;
    case Network::RoomMember::Error::NameCollision:
        LOG_ERROR(
            Network,
            "You tried to use the same nickname as another user that is connected to the Room");
        exit(1);
        break;
    case Network::RoomMember::Error::IpCollision:
        LOG_ERROR(Network, "You tried to use the same fake IP-Address as another user that is "
                           "connected to the Room");
        exit(1);
        break;
    case Network::RoomMember::Error::WrongPassword:
        LOG_ERROR(Network, "Room replied with: Wrong password");
        exit(1);
        break;
    case Network::RoomMember::Error::WrongVersion:
        LOG_ERROR(Network,
                  "You are using a different version than the room you are trying to connect to");
        exit(1);
        break;
    case Network::RoomMember::Error::RoomIsFull:
        LOG_ERROR(Network, "The room is full");
        exit(1);
        break;
    case Network::RoomMember::Error::HostKicked:
        LOG_ERROR(Network, "You have been kicked by the host");
        break;
    case Network::RoomMember::Error::HostBanned:
        LOG_ERROR(Network, "You have been banned by the host");
        break;
    case Network::RoomMember::Error::UnknownError:
        LOG_ERROR(Network, "UnknownError");
        break;
    case Network::RoomMember::Error::PermissionDenied:
        LOG_ERROR(Network, "PermissionDenied");
        break;
    case Network::RoomMember::Error::NoSuchUser:
        LOG_ERROR(Network, "NoSuchUser");
        break;
    }
}

static void OnMessageReceived(const Network::ChatEntry& msg) {
    std::cout << std::endl << msg.nickname << ": " << msg.message << std::endl << std::endl;
}

static void OnStatusMessageReceived(const Network::StatusMessageEntry& msg) {
    std::string message = [&]() {
        switch (msg.type) {
        case Network::IdMemberJoin:
            return fmt::format("{} has joined", msg.nickname);
        case Network::IdMemberLeave:
            return fmt::format("{} has left", msg.nickname);
        case Network::IdMemberKicked:
            return fmt::format("{} has been kicked", msg.nickname);
        case Network::IdMemberBanned:
            return fmt::format("{} has been banned", msg.nickname);
        case Network::IdAddressUnbanned:
            return fmt::format("{} has been unbanned", msg.nickname);
        default:
            return std::string{};
        }
    }();
    if (!message.empty())
        std::cout << std::endl << "* " << message << std::endl << std::endl;
}

// Local multiplayer: SDL gamepad k (in Eden's order - pads of one kind numbered by port, as the
// PS4's DualShock 4s all are) drives Player k+1 as a Pro Controller. Player 1 is mapped as before.
constexpr std::size_t kLocalPlayers = 8;

// Into the settings as well (connection included): Eden's HID reloads every controller from the
// settings when the game starts using it, as for player 1 and StartAutopress.
static void MapLocalPlayer(Core::HID::EmulatedController* controller, const InputCommon::ButtonMapping& buttons,
                           const InputCommon::AnalogMapping& analogs, const InputCommon::MotionMapping& motions,
                           bool connect) {
    for (const auto& pair : buttons)
        controller->SetButtonParam(pair.first, pair.second);
    for (const auto& pair : analogs)
        controller->SetStickParam(pair.first, pair.second);
    for (const auto& pair : motions)
        controller->SetMotionParam(pair.first, pair.second);
    controller->SetNpadStyleIndex(Core::HID::NpadStyleIndex::Fullkey);
    if (connect)
        controller->Connect();
    else
        controller->Disconnect();
    controller->SaveCurrentConfig();
    controller->ReloadFromSettings();
}

// The same mapping for another pad of the same kind (it differs only in the port).
template <typename Mapping>
static Mapping MappingOnPort(Mapping mapping, int port) {
    for (auto& pair : mapping)
        if (pair.second.Has("port"))
            pair.second.Set("port", port);
    return mapping;
}

#ifdef __OPENORBIS__
// Players 2-4 mapped at boot to a DualShock 4 that wasn't there yet (its user not signed in): they
// connect when SDL reports that pad (the PS4 driver opens one pad per signed-in user, at most 4).
constexpr std::size_t kPs4MaxPads = 4;
static std::array<bool, kPs4MaxPads> g_ps4_mp_waiting{};
static int g_ps4_mp_pads = -1; // SDL gamepads seen so far; -1 until the controllers are set up

// For the log: the PS4 user whose pad has this scePad handle (SDL's joystick id on the PS4).
static int PS4PadUser(int handle) {
    OrbisUserServiceLoginUserIdList users;
    if (sceUserServiceGetLoginUserIdList(&users) != ORBIS_OK)
        return -1;
    for (int i = 0; i < ORBIS_USER_SERVICE_MAX_LOGIN_USERS; i++)
        if (users.userId[i] != ORBIS_USER_SERVICE_USER_ID_INVALID &&
            scePadGetHandle(users.userId[i], ORBIS_PAD_PORT_TYPE_STANDARD, 0) == handle)
            return int(users.userId[i]);
    return -1;
}

static void PS4LogPads(const char* why) {
    int count = 0;
    if (SDL_JoystickID* ids = SDL_GetGamepads(&count)) {
        for (int i = 0; i < count; i++)
            LOG_INFO(Input, "multiplayer: {}: pad {} = scePad handle {}, PS4 user {:#x}", why, i, ids[i],
                     PS4PadUser(int(ids[i])));
        SDL_free(ids);
    }
}

// Called with the SDL gamepad count from the main loop: connects waiting players whose pad arrived.
// Only reacts to new pads, so it never undoes a game's own choice of players (controller applet).
static void PS4ConnectNewPads(Core::System& system, int pads) {
    if (g_ps4_mp_pads < 0 || pads <= g_ps4_mp_pads)
        return;
    PS4LogPads("pad added");
    for (int k = g_ps4_mp_pads; k < pads && k < int(kPs4MaxPads); k++) {
        if (!g_ps4_mp_waiting[k])
            continue;
        g_ps4_mp_waiting[k] = false;
        auto* const controller = system.HIDCore().GetEmulatedControllerByIndex(std::size_t(k));
        controller->Connect();
        controller->SaveCurrentConfig();
        LOG_INFO(Input, "multiplayer: Player {} connected (pad {}): {}", k + 1, k,
                 controller->IsConnected() ? "ok" : "refused (style not supported by the game)");
        PS4_TRACE("multiplayer: player {} connected late: {}", k + 1, controller->IsConnected());
    }
    g_ps4_mp_pads = pads;
}
#endif

// EDEN_AUTOPRESS=<file>: player 1 becomes a virtual controller that presses buttons from a script,
// so a game can be driven without a controller (profiling gameplay on a PC, scripts/profile-pc.sh).
// One instruction per line, times in seconds from the start, '#' starts a comment:
//   at <time> <button> [hold ms]
//   every <period> <button> [hold ms] from <time> [until <time>]
//   hold <button> from <time> until <time>
// Buttons: A B X Y L R ZL ZR PLUS MINUS LEFT UP RIGHT DOWN.
static void StartAutopress(InputCommon::InputSubsystem& input, Core::HID::EmulatedController* controller,
                           const char* path) {
    static const char* const kNames[] = {"A", "B", "X", "Y", "", "", "L", "R", "ZL", "ZR",
                                         "PLUS", "MINUS", "LEFT", "UP", "RIGHT", "DOWN"};
    constexpr int kButtons = 16; // Settings::NativeButton and VirtualButton agree up to DDown
    for (int b = 0; b < kButtons; b++) {
        Common::ParamPackage param;
        param.Set("engine", "virtual_gamepad");
        param.Set("port", 0);
        param.Set("button", b);
        controller->SetButtonParam(b, param);
    }
    controller->SaveCurrentConfig(); // as for a real controller: settings reloads keep the mapping
    controller->ReloadFromSettings();
    struct Press {
        double from, until, period, hold;
        int button;
    };
    std::vector<Press> presses;
    std::ifstream file(path);
    std::string line;
    const auto button_of = [&](const std::string& name) {
        for (int b = 0; b < kButtons; b++)
            if (name == kNames[b])
                return b;
        return -1;
    };
    while (std::getline(file, line)) {
        line = line.substr(0, line.find('#'));
        std::istringstream in(line);
        std::string kind, name, word;
        if (!(in >> kind))
            continue;
        Press p{0, 0, 0, 0.1, -1};
        if (kind == "at") {
            in >> p.from >> name;
            if (in >> word)
                p.hold = std::stod(word) / 1000.0;
            p.until = p.from + p.hold;
        } else if (kind == "every") {
            in >> p.period >> name;
            p.until = 1e9;
            while (in >> word) {
                if (word == "from")
                    in >> p.from;
                else if (word == "until")
                    in >> p.until;
                else
                    p.hold = std::stod(word) / 1000.0;
            }
        } else if (kind == "hold") {
            in >> name >> word >> p.from >> word >> p.until;
            p.hold = p.until - p.from;
        }
        p.button = button_of(name);
        if (p.button < 0) {
            LOG_ERROR(Input, "autopress: can't read \"{}\"", line);
            continue;
        }
        presses.push_back(p);
    }
    LOG_INFO(Input, "autopress: {} instructions from {}", presses.size(), path);
    std::thread([pad = input.GetVirtualGamepad(), controller, presses] {
        const auto start = std::chrono::steady_clock::now();
        bool down[kButtons] = {};
        for (;;) {
            const double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            bool want[kButtons] = {};
            for (const Press& p : presses) {
                if (now < p.from || now >= p.until)
                    continue;
                want[p.button] |= p.period > 0 ? std::fmod(now - p.from, p.period) < p.hold : true;
            }
            for (int b = 0; b < kButtons; b++)
                if (want[b] != down[b]) {
                    pad->SetButtonState(0, b, down[b] = want[b]);
                    if (std::getenv("EDEN_AUTOPRESS_TRACE"))
                        LOG_WARNING(Input, "autopress: {:.2f} s {} {} (controller sees {}, connected {})", now,
                                    kNames[b], want[b] ? "down" : "up", controller->GetButtonsValues()[b].value,
                                    controller->IsConnected());
                }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }).detach();
}

#ifdef __OPENORBIS__
// Remote testing (externals/ps4sup/ps4_remote.cpp): scripted input reaches Player 1 through the
// virtual gamepad, which every emulated controller listens to next to its real mapping (as Android's
// touch overlay does) - the DualShock 4 keeps working. Only changes are sent.
static InputCommon::VirtualGamepad* g_ps4_remote_pad = nullptr;
static void PS4RemoteInput(uint32_t buttons, float lx, float ly, float rx, float ry) {
    static uint32_t s_buttons = 0;
    static float s_axes[4] = {};
    InputCommon::VirtualGamepad* const pad = g_ps4_remote_pad;
    if (!pad)
        return;
    for (int b = 0; b < 16; b++)
        if (((buttons ^ s_buttons) >> b) & 1)
            pad->SetButtonState(0, b, ((buttons >> b) & 1) != 0);
    s_buttons = buttons;
    if (lx != s_axes[0] || ly != s_axes[1])
        pad->SetStickPosition(0, InputCommon::VirtualGamepad::VirtualStick::Left, lx, ly);
    if (rx != s_axes[2] || ry != s_axes[3])
        pad->SetStickPosition(0, InputCommon::VirtualGamepad::VirtualStick::Right, rx, ry);
    s_axes[0] = lx, s_axes[1] = ly, s_axes[2] = rx, s_axes[3] = ry;
}
static bool PS4RemoteReady() {
    return Settings::values.renderer_backend.GetValue() == Settings::RendererBackend::Null || ps4_first_frame_shown();
}
#endif

struct SdlState {
    // The booted file's contents (declared first: the system keeps a pointer to it until it's gone).
    std::unique_ptr<FileSys::ManualContentProvider> manual_provider;
    Core::System system{};
    std::unique_ptr<EmuWindow_SDL3> emu_window;
};

extern "C" SDL_AppResult SDL_AppInit(void **appstate, int argc, char **argv) {
#ifdef __OPENORBIS__
    // 0.8.2 (agent K): the boot trace's kernel-log writer thread starts here, so the lines before
    // this one were queued instead of costing ~10 ms each (off switch trace-klog-early-off).
    ps4_trace_klog_start();
    // Dev builds (externals/ps4sup/ps4_dev.cpp): notes which program this is, and the installed one
    // switches to a newer build in /data/switch-emu/dev before anything heavy starts.
    ps4_dev_startup(argc, argv);
    // 1.2.0 (agent BJ): core6-off also covers the main thread and the threads it creates.
    Common::Ps4MainThreadStart();
    {
        pthread_attr_t attr;
        void* stack_addr = nullptr;
        size_t stack_size = 0;
        int here = 0;
        pthread_attr_init(&attr);
        pthread_attr_get_np(pthread_self(), &attr);
        pthread_attr_getstack(&attr, &stack_addr, &stack_size);
        pthread_attr_destroy(&attr);
        PS4_TRACE("main: SDL_AppInit on stack {} + {} KiB, sp {} ({} KiB left)", stack_addr, stack_size >> 10,
                  static_cast<void*>(&here), (uintptr_t(&here) - uintptr_t(stack_addr)) >> 10);
    }
#endif
    PS4_TRACE("main: SDL_AppInit, constructing Core::System");
    SdlState* state = new SdlState();
    // Handed back to SDL_AppIterate/AppEvent/AppQuit (was never stored: they got nullptr).
    *appstate = state;
    PS4_TRACE("main: Core::System constructed");

#ifdef _WIN32
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        freopen("CONOUT$", "wb", stdout);
        freopen("CONOUT$", "wb", stderr);
    }
#endif
#ifdef __OPENORBIS__
    // May prevent spurious crashes on swap handlers...
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);

    ps4_status_start("Omni-Station");
    // A fresh run: drop the previous run's output so its lines aren't taken as already seen.
    remove("/data/switch-emu/sdmc/cpu-benchmark.txt");
    ps4_status_watch_file("/data/switch-emu/sdmc/cpu-benchmark.txt", "test.nro output");
    PS4_STAGE("Starting up");
    PS4_TRACE("main: eden-cli starting, heap {} MiB from {}", ps4rt_heap_size() >> 20, ps4rt_heap_source());
    PS4_TRACE("main: CPU clock ~{} MHz, PS4 Pro enhanced mode {}", ps4_cpu_mhz(), ps4_is_pro_mode() ? "ON" : "off");
    // How this jailbreak lets us map JIT code (0 = plain RWX mmap ... 4 = JIT shared memory,
    // -1 = none works); dynarmic's PS4ExecAllocator maps through the method found here.
    PS4_TRACE("main: executable memory method {}", ps4_exec_probe());
    PS4_TRACE("main: clock {}", Common::g_wall_clock.IsNative() ? "TSC (fast)" : "clock_gettime (slow)");
    {
        // How fast this PS4 runs us: a PS4 Pro gives an app that doesn't declare Pro support the
        // base PS4's clocks (CPU 1.6 instead of 2.13 GHz) unless Boost Mode is on.
        // 0.8.2 (agent K): the clock measured once by ps4_cpu_mhz() (the "CPU clock" line above,
        // a dependent-add chain); a second, 100M-iteration TSC loop here cost ~130 ms per start
        // and measured the same thing.
        const u64 tsc = sceKernelGetTscFrequency();
        PS4_TRACE("main: cpu {:.0f} MHz measured, {} MHz reported, Pro mode {} (has {}), cpu mode {}, TSC {} MHz",
                  double(ps4_cpu_mhz()), u32(sceKernelGetCpuFrequency()) / 1000000,
                  sceKernelIsNeoMode(), sceKernelHasNeoMode(), sceKernelGetCpumode(), tsc / 1000000);
        // 0.8.3 (agent V): which console, in one line (stub.cpp: sceKernelHasNeoMode = Pro hardware,
        // Boost Mode = a Pro in base mode with the CPU at ~2.1 GHz). Log only: nothing else changes.
        if (ps4_is_pro_console())
            PS4_TRACE("system: PS4 Pro (enhanced mode {}, Boost Mode {}, CPU {} MHz, GPU {} CUs)",
                      ps4_is_pro_mode() ? "on" : "off",
                      ps4_is_pro_mode() ? "n/a" : ps4_is_boost_mode() ? "on" : "off", ps4_cpu_mhz(),
                      ps4_is_pro_mode() ? "36 (layout per gpu-pro.txt, see radv/ps4 line)" : "18");
        else
            PS4_TRACE("system: base PS4 / Slim (CPU {} MHz, GPU 18 CUs)", ps4_cpu_mhz());
    }
    {
        // How precisely a timed wait wakes up (the emulated timers - vsync among them - fire from
        // one): average and worst lateness of 10 waits of 1 ms (0.8.2: was 20, ~45 ms per start).
        constexpr int kWaits = 10;
        std::mutex mutex;
        std::condition_variable cv;
        double total_us = 0, worst_us = 0;
        for (int i = 0; i < kWaits; i++) {
            std::unique_lock lock{mutex};
            const auto t0 = std::chrono::steady_clock::now();
            cv.wait_for(lock, std::chrono::milliseconds(1));
            const double late = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() - 1000.0;
            total_us += late;
            worst_us = std::max(worst_us, late);
        }
        PS4_TRACE("main: 1 ms timed waits late by {:.0f} us on average, {:.0f} us at worst", total_us / kWaits, worst_us);
    }
    {
        // What the JIT can use on this CPU (dynarmic picks slower fallbacks for what's missing).
        const auto& c = Common::g_cpu_caps;
        PS4_TRACE("main: cpu features: sse4.1 {} sse4.2 {} avx {} avx2 {} bmi1 {} bmi2 {} fma {} f16c {} lzcnt {} "
                  "popcnt {} movbe {} aes {} pclmul {}",
                  bool(c.sse4_1), bool(c.sse4_2), bool(c.avx), bool(c.avx2), bool(c.bmi1), bool(c.bmi2),
                  bool(c.fma), bool(c.f16c), bool(c.lzcnt), bool(c.popcnt), bool(c.movbe), bool(c.aes),
                  bool(c.pclmulqdq));
    }
    if (struct stat st; stat("/data/switch-emu/test-crash", &st) == 0) {
        // Test switch: checks that crash.log gets written.
        PS4_TRACE("main: test-crash: writing to address 0x10");
        *reinterpret_cast<volatile int*>(0x10) = 1;
    }
    if (struct stat st; stat("/data/switch-emu/skip-userservice", &st) == 0) {
        PS4_TRACE("main: skip-userservice: not calling sceUserServiceInitialize");
    } else {
        PS4_TRACE("main: calling sceUserServiceInitialize");
        PS4_TRACE("main: user service init: {:#x}", u32(sceUserServiceInitialize(nullptr)));
    }
    Common::InitSwap();
    PS4_TRACE("main: swap handler installed");
    // Titles and icons for games added since the last start, then the launcher (or the next run
    // of a benchmark suite); the launcher sets the switch files read below.
    PS4ScanLibrary(state->system);
    PS4ProfileAttach(state->system);
    ps4_menu_run();
#endif

    Common::Log::Initialize();
    Common::Log::SetColorConsoleBackendEnabled(true);
    Common::Log::Start();

    int option_index = 0;
#ifdef _WIN32
    int argc_w;
    auto argv_w = CommandLineToArgvW(GetCommandLineW(), &argc_w);
    if (argv_w == nullptr) {
        LOG_CRITICAL(Frontend, "Failed to get command line arguments");
        return SDL_APP_FAILURE;
    }
#endif
    std::string filepath;
    std::optional<std::string> config_path{};
    std::string program_args;
    std::optional<int> selected_user{};
    std::optional<u16> override_gdb_port{};
    bool use_multiplayer = false;
    // Platforms that start with fullscreen
#if defined(__OPENORBIS__) || defined(__ANDROID__)
    bool fullscreen = true;
#else
    bool fullscreen = false;
#endif
    bool force_null_render = false;
    bool force_single_core = false;
    std::string nickname{};
    std::string password{};
    std::string address{};
    std::string input_profile{};
    std::optional<std::string> log_filter{};
    u16 port = Network::DefaultRoomPort;

    static struct option long_options[] = {
        // clang-format off
        {"debug", no_argument, 0, 'd'},
        {"config", required_argument, 0, 'c'},
        {"fullscreen", no_argument, 0, 'f'},
        {"help", no_argument, 0, 'h'},
        {"game", required_argument, 0, 'g'},
        {"multiplayer", required_argument, 0, 'm'},
        {"program", optional_argument, 0, 'p'},
        {"user", required_argument, 0, 'u'},
        {"version", no_argument, 0, 'v'},
        {"input-profile", no_argument, 0, 'i'},
        {"null-render", no_argument, 0, 'n'},
        {"singlecore", no_argument, 0, 's'},
        {"filter", no_argument, 0, 'x'},
        {0, 0, 0, 0},
        // clang-format on
    };
#ifdef __OPENORBIS__
    // PS4 will use this path by default UNLESS overriden; this is so users
    // can quickly launch whatever they want.
    filepath = ps4_menu_game_path(); // chosen in the start menu (default test.nro)
#endif
    while (optind < argc) {
        int arg = getopt_long(argc, argv, "g:fhvcip::c:u:d:", long_options, &option_index);
        if (arg != -1) {
            switch (char(arg)) {
            case 'd':
                override_gdb_port = uint16_t(atoi(optarg));
                break;
            case 'c':
                config_path = optarg;
                break;
            case 'f':
                fullscreen = true;
                LOG_INFO(Frontend, "Starting in fullscreen mode...");
                break;
            case 'h':
                PrintHelp(argv[0]);
                return SDL_APP_FAILURE;
            case 'g':
                filepath = std::string(optarg);
                break;
            case 'i': {
                input_profile = std::string(optarg);
                break;
            }
            case 'm': {
                use_multiplayer = true;
                const std::string str_arg(optarg);
                // regex to check if the format is nickname:password@ip:port
                // with optional :password
                const std::regex re("^([^:]+)(?::(.+))?@([^:]+)(?::([0-9]+))?$");
                if (!std::regex_match(str_arg, re)) {
                    std::cout << "Wrong format for option --multiplayer\n";
                    PrintHelp(argv[0]);
                    return SDL_APP_FAILURE;
                }

                std::smatch match;
                std::regex_search(str_arg, match, re);
                ASSERT(match.size() == 5);
                nickname = match[1];
                password = match[2];
                address = match[3];
                if (!match[4].str().empty()) {
                    port = u16(std::strtoul(match[4].str().c_str(), nullptr, 0));
                }
                std::regex nickname_re("^[a-zA-Z0-9._\\- ]+$");
                if (!std::regex_match(nickname, nickname_re)) {
                    LOG_ERROR(Frontend, "Nickname is not valid. Must be 4 to 20 alphanumeric characters");
                    return SDL_APP_FAILURE;
                }
                if (address.empty()) {
                    LOG_ERROR(Frontend, "Address to room must not be empty");
                    return SDL_APP_FAILURE;
                }
                break;
            }
            case 'p':
                program_args = argv[optind];
                ++optind;
                break;
            case 'u':
                selected_user = atoi(optarg);
                break;
            case 'v':
                PrintVersion();
                return SDL_APP_FAILURE;
            case 'n':
                force_null_render = true;
                break;
            case 's':
                force_single_core = true;
                break;
            case 'x':
                log_filter = argv[optind];
                ++optind;
                break;
            }
        } else {
#ifdef _WIN32
            filepath = Common::UTF16ToUTF8(argv_w[optind]);
#else
            filepath = argv[optind];
#endif
            optind++;
        }
    }

    SdlConfig config{config_path};

    // apply the log_filter setting
    // the logger was initialized before and doesn't pick up the filter on its own
    Common::Log::Filter filter;
    filter.ParseFilterString(log_filter.value_or(Settings::values.log_filter.GetValue()));
    Common::Log::SetGlobalFilter(filter);

    if (!program_args.empty()) {
        Settings::values.program_args = program_args;
    }

    if (!input_profile.empty()) {
        auto& players = Settings::values.players.GetValue();
        players[0].profile_name = input_profile;
    }

    if (selected_user.has_value()) {
        Settings::values.current_user = std::clamp(*selected_user, 0, 7);
    }

    if (override_gdb_port.has_value()) {
        Settings::values.use_gdbstub = true;
        Settings::values.gdbstub_port = *override_gdb_port;
    }

    if (force_single_core) {
        Settings::values.use_multi_core = false;
    }

    if (force_null_render) {
        Settings::values.renderer_backend = Settings::RendererBackend::Null;
    }

#ifdef _WIN32
    LocalFree(argv_w);
#endif

    if (filepath.empty()) {
        LOG_CRITICAL(Frontend, "Failed to load ROM: No ROM specified");
        return SDL_APP_FAILURE;
    }

#ifdef __OPENORBIS__
    // Test switches, applied before System::Initialize (changing multi-core afterwards makes Eden
    // re-create the whole emulated system): /data/switch-emu/cpu-unsafe (faster, less exact floating
    // point) and /data/switch-emu/singlecore (multi-core is the default).
    // Set explicitly both ways: Eden's saved config (sdl2-config.ini) would otherwise keep values
    // from earlier runs (seen: multi-core stayed off after its default changed).
    {
        struct stat st;
        Settings::values.cpu_accuracy.SetValue(stat("/data/switch-emu/cpu-unsafe", &st) == 0
                                                   ? Settings::CpuAccuracy::Unsafe
                                                   : Settings::CpuAccuracy::Auto);
        Settings::values.use_multi_core.SetValue(stat("/data/switch-emu/singlecore", &st) != 0);
        Settings::values.cpuopt_unsafe_host_mmu.SetValue(true);
        // /data/switch-emu/async-shaders: draw without a pipeline until it's built in the background
        // (less stutter, brief glitches).
        Settings::values.use_asynchronous_shaders.SetValue(stat("/data/switch-emu/async-shaders", &st) == 0);
        // Performance overlay (launcher: Debug): /data/switch-emu/overlay.txt "<mode> <corner>".
        if (FILE* f = fopen("/data/switch-emu/overlay.txt", "r")) {
            int mode = 0, corner = 1;
            if (fscanf(f, "%d %d", &mode, &corner) == 2)
                ps4_overlay_configure(mode, corner);
            fclose(f);
        }
        // GPU: the mobile defaults (Android's) suit the PS4 - set explicitly, the saved config
        // would keep desktop values. /data/switch-emu/gpu-high: High accuracy for a game that needs it.
        Settings::values.gpu_accuracy.SetValue(stat("/data/switch-emu/gpu-high", &st) == 0 ? Settings::GpuAccuracy::High
                                                                                    : Settings::GpuAccuracy::Low);
        Settings::values.use_reactive_flushing.SetValue(false);
        Settings::values.max_anisotropy.SetValue(Settings::AnisotropyMode::Default);
        // Rendering diagnostics (garbled character/kart materials in MK8D, eyes in Odyssey); none
        // of these files present = the normal behaviour.
        // ASTC textures (the PS4's GPU has no ASTC): decoded on the CPU, in a background thread -
        // Eden's compute-shader decoder produces garbage on the PS4's GPU (MK8D's karts and coins).
        // /data/switch-emu/astc-cpu: decode on the CPU but synchronously (no texture shows up blank
        // for a frame or two; stalls the GPU thread instead); /data/switch-emu/astc-gpu: the old
        // compute-shader decoder, for testing.
        // /data/switch-emu/shader-stats: log the graphics pipelines RADV compiles with scratch
        // memory or register spills (vk_graphics_pipeline.cpp); /data/switch-emu/skip-scratch: the
        // same, and skip their draws.
        Settings::values.accelerate_astc.SetValue(stat("/data/switch-emu/astc-gpu", &st) == 0   ? Settings::AstcDecodeMode::Gpu
                                                  : stat("/data/switch-emu/astc-cpu", &st) == 0 ? Settings::AstcDecodeMode::Cpu
                                                                                                : Settings::AstcDecodeMode::CpuAsynchronous);
        // 0.3.0 (memory): decoded ASTC textures are recompressed to BC3 (1 byte per texel, keeps
        // alpha) by default instead of RGBA8 (4): TotK's loading screen made a ~645 MiB RGBA8 image
        // (and a 1 GiB staging buffer for it) and ran the PS4 out of memory; with BC3 it reaches
        // gameplay. /data/switch-emu/astc-rgba8: RGBA8 as before; astc-bc1: BC1 (0.5, 1-bit alpha).
        // Costs CPU time in the decode thread (stb_dxt).
        Settings::values.astc_recompression.SetValue(stat("/data/switch-emu/astc-bc1", &st) == 0     ? Settings::AstcRecompression::Bc1
                                                     : stat("/data/switch-emu/astc-rgba8", &st) == 0 ? Settings::AstcRecompression::Uncompressed
                                                                                                     : Settings::AstcRecompression::Bc3);
        PS4_TRACE("main: ASTC recompression {} (0 RGBA8 = astc-rgba8, 1 BC1 = astc-bc1, 2 BC3 = default)",
                  int(Settings::values.astc_recompression.GetValue()));
        // Diagnostics (Odyssey's eyes: per-triangle garbage UVs?): no-vi-dyn turns off
        // VK_EXT_vertex_input_dynamic_state (RADV then builds vertex fetch into the pipeline instead
        // of its separate "VS prolog"); eds0 turns off all extended dynamic state.
        if (stat("/data/switch-emu/no-vi-dyn", &st) == 0)
            Settings::values.vertex_input_dynamic_state.SetValue(false);
        if (stat("/data/switch-emu/eds0", &st) == 0)
            Settings::values.dyna_state.SetValue(Settings::ExtendedDynamicState::Disabled);
        Settings::values.renderer_shader_feedback.SetValue(stat("/data/switch-emu/shader-stats", &st) == 0 ||
                                                           stat("/data/switch-emu/skip-scratch", &st) == 0);
        // Launcher: console mode (handheld renders at 720p) and resolution scale.
        Settings::values.use_docked_mode.SetValue(stat("/data/switch-emu/handheld", &st) == 0 ? Settings::ConsoleMode::Handheld
                                                                                       : Settings::ConsoleMode::Docked);
        Settings::values.resolution_setup.SetValue(stat("/data/switch-emu/res-050", &st) == 0   ? Settings::ResolutionSetup::Res1_2X
                                                   : stat("/data/switch-emu/res-075", &st) == 0 ? Settings::ResolutionSetup::Res3_4X
                                                                                          : Settings::ResolutionSetup::Res1X);
    }
    PS4_TRACE("main: cpu accuracy {}, multi-core {}, fastmem enabled {}, console mode {}, resolution setup {}",
              int(Settings::values.cpu_accuracy.GetValue()), Settings::values.use_multi_core.GetValue(),
              Settings::IsFastmemEnabled(), int(Settings::values.use_docked_mode.GetValue()),
              int(Settings::values.resolution_setup.GetValue()));
    {
        struct stat st;
        // Settings > Tools > Rendering test: No drawing is the null renderer (null-renderer),
        // Flat colours replaces every fragment shader (flat-colours, vk_pipeline_cache.cpp).
        const char* const render_test = stat("/data/switch-emu/null-renderer", &st) == 0 ? "no drawing"
                                        : stat("/data/switch-emu/flat-colours", &st) == 0 ? "flat colours"
                                                                                          : "normal";
        // shader-threads: the pipeline builder count, when the file holds one (vk_pipeline_cache.cpp).
        int shader_threads = 0;
        if (FILE* f = fopen("/data/switch-emu/shader-threads", "r")) {
            if (fscanf(f, "%d", &shader_threads) != 1)
                shader_threads = 0;
            fclose(f);
        }
        PS4_TRACE("main: render diagnostics: render test {}, async shaders {}, shader-threads {}, astc mode {} (0 cpu, "
                  "1 gpu, 2 cpu async), shader-stats {}, "
                  "skip-scratch {}, tex-lod0 {}, tex-no-aniso {}, "
                  "skip-features {}, shfl-off {}, shfl-swizzle {}, diag-textures {}, tex-null {}, tex-dump {} "
                  "(the last three live, output in logs/diag.log), vertex input dynamic state {}, "
                  "extended dynamic state level {}",
                  render_test, Settings::values.use_asynchronous_shaders.GetValue(),
                  shader_threads > 0 ? std::to_string(shader_threads) : std::string("default"),
                  int(Settings::values.accelerate_astc.GetValue()), stat("/data/switch-emu/shader-stats", &st) == 0,
                  stat("/data/switch-emu/skip-scratch", &st) == 0,
                  stat("/data/switch-emu/tex-lod0", &st) == 0, stat("/data/switch-emu/tex-no-aniso", &st) == 0,
                  // skip-features is re-read every 4096 draws (0.1.8: also when created mid-game).
                  stat("/data/switch-emu/skip-features", &st) == 0 ? "on" : "off (live, create it any time)",
                  // shfl-off / shfl-swizzle: fragment-shader SHFL diagnostics (emit_spirv_warp.cpp).
                  stat("/data/switch-emu/shfl-off", &st) == 0, stat("/data/switch-emu/shfl-swizzle", &st) == 0,
                  // diag-textures / tex-null / tex-dump: texture diagnostics (texture_cache.h,
                  // vk_graphics_pipeline.cpp PS4DiagTextures).
                  stat("/data/switch-emu/diag-textures", &st) == 0, stat("/data/switch-emu/tex-null", &st) == 0,
                  stat("/data/switch-emu/tex-dump", &st) == 0,
                  Settings::values.vertex_input_dynamic_state.GetValue(),
                  int(Settings::values.dyna_state.GetValue()));
    }
#endif
    PS4_TRACE("main: game path {}", filepath);
    // /data/switch-emu/io-test: read 1 MiB of the game file at several offsets through Eden's file
    // code and trace an FNV-1a hash of each (compare with the same file on a PC): large-offset
    // reads going wrong on the PS4 would feed a game corrupt data.
#ifdef __OPENORBIS__
    if (struct stat st; stat("/data/switch-emu/io-test", &st) == 0) {
        Common::FS::IOFile file{filepath, Common::FS::FileAccessMode::Read, Common::FS::FileType::BinaryFile};
        const u64 size = file.GetSize();
        std::vector<u8> buf(1u << 20);
        for (const u64 off : {u64(0), u64(0x7F000000), u64(0x81000000), u64(0xFF000000), u64(0x101000000),
                              u64(0x147FE0000), u64(0x170000000)}) {
            if (off + buf.size() > size)
                continue;
            const bool sought = file.Seek(s64(off));
            const size_t got = file.ReadSpan(std::span<u8>(buf));
            u64 h = 1469598103934665603ULL;
            for (size_t i = 0; i < got; i++)
                h = (h ^ buf[i]) * 1099511628211ULL;
            PS4_TRACE("io-test: offset {:#x}: seek {}, read {} bytes, fnv1a {:016x}", off, sought, got, h);
        }
    }
#endif
    PS4_STAGE("Initializing the emulated Switch");
    state->system.Initialize();
    PS4_TRACE("main: system initialized");

    InputCommon::InputSubsystem input_subsystem{};

    // Apply the command line arguments
    state->system.ApplySettings();
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Vulkan);
    // EDEN_NULL_RENDERER=1: run without graphics (PC baseline runs of the PS4 benchmark).
    if (getenv("EDEN_NULL_RENDERER"))
        Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
#ifdef __OPENORBIS__
    // Test switch: create /data/switch-emu/null-renderer to run without graphics (CPU/memory bring-up).
    // Install runs keep the status screen (no renderer) to show progress.
    if (struct stat st; stat("/data/switch-emu/null-renderer", &st) == 0 || stat("/data/switch-emu/install-now", &st) == 0)
        Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
    PS4_TRACE("main: renderer backend {}", int(Settings::values.renderer_backend.GetValue()));
    // A real renderer needs VideoOut; the status screen only runs without one.
    if (Settings::values.renderer_backend.GetValue() != Settings::RendererBackend::Null)
        ps4_status_stop();
#endif
#ifdef __OPENORBIS__
    // Warnings and errors only: thousands of debug lines a second cost the PS4's CPU real time.
    // /data/switch-emu/verbose-log brings back everything (for chasing a bug).
    if (struct stat st; stat("/data/switch-emu/verbose-log", &st) == 0)
        Common::Log::SetGlobalFilter(Common::Log::Filter(Common::Log::Level::Trace));
    else
        Common::Log::SetGlobalFilter(Common::Log::Filter(Common::Log::Level::Warning));
#else
    Common::Log::SetGlobalFilter(Common::Log::Filter(Common::Log::Level::Trace));
#endif

    switch (Settings::values.renderer_backend.GetValue()) {
#ifdef HAS_OPENGL
    case Settings::RendererBackend::OpenGL_GLSL:
    case Settings::RendererBackend::OpenGL_GLASM:
    case Settings::RendererBackend::OpenGL_SPIRV:
        state->emu_window = std::make_unique<EmuWindow_SDL3_GL>(&input_subsystem, state->system, fullscreen);
        break;
#endif
    case Settings::RendererBackend::Vulkan:
        state->emu_window = std::make_unique<EmuWindow_SDL3_VK>(&input_subsystem, state->system, fullscreen);
        break;
    case Settings::RendererBackend::Null:
        state->emu_window = std::make_unique<EmuWindow_SDL3_Null>(&input_subsystem, state->system, fullscreen);
        break;
    default:
        LOG_CRITICAL(Frontend, "Invalid renderer backend");
        return SDL_APP_FAILURE;
    }

#ifdef _WIN32
    Common::Windows::SetCurrentTimerResolutionToMaximum();
    state->system.CoreTiming().SetTimerResolutionNs(Common::Windows::GetCurrentTimerResolution());
#endif

    PS4_TRACE("main: window created");
    state->system.SetContentProvider(std::make_unique<FileSys::ContentProviderUnion>());
    state->system.SetFilesystem(std::make_shared<FileSys::RealVfsFilesystem>());
    state->system.GetFileSystemController().CreateFactories(*state->system.GetFilesystem());
    state->manual_provider = std::make_unique<FileSys::ManualContentProvider>();
    state->system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::FrontendManual,
                                          state->manual_provider.get());
    state->system.GetUserChannel().clear();
#ifdef __OPENORBIS__
    if (struct stat st; stat("/data/switch-emu/install-now", &st) == 0) {
        remove("/data/switch-emu/install-now");
        PS4InstallPending(state->system);
    }
#else
    // EDEN_INSTALL_NSP=<file>: install an update/DLC into the NAND first (a PC running a game with
    // the same update as a console).
    if (const char* nsp = std::getenv("EDEN_INSTALL_NSP")) {
        const auto result = ContentManager::InstallNSP(state->system, *state->system.GetFilesystem(), nsp,
                                                       [](size_t, size_t) { return false; });
        std::fprintf(stderr, "EDEN_INSTALL_NSP %s: result %d\n", nsp, int(result));
    }
#endif

    // The game file's own NCAs go in the content provider (as on Android, and the Qt game list). An
    // update installed in the NAND patches the RomFS on top of the base program NCA, and finds it
    // there: without it the update's code ran on the original data and a game with
    // its update crashed on a null object while loading.
    // An update packed in the file (some cartridge dumps carry one) is only used when it's newer
    // than the one installed in the NAND: the patch manager prefers this provider's updates.
    if (const auto game_file = state->system.GetFilesystem()->OpenFile(filepath, FileSys::OpenMode::Read)) {
        FileSys::ManualContentProvider packed;
        u64 program_id = 0;
        const auto loader = Loader::GetLoader(state->system, game_file);
        if (packed.AddEntriesFromContainer(game_file) && loader &&
            loader->ReadProgramId(program_id) == Loader::ResultStatus::Success) {
            const u64 update_id = FileSys::GetUpdateTitleID(program_id);
            u32 packed_version = 0;
            for (const auto& entry : packed.ListUpdateVersions(update_id))
                packed_version = std::max(packed_version, entry.version);
            const auto installed_version = state->system.GetContentProvider().GetEntryVersion(update_id);
            if (installed_version && *installed_version >= packed_version) {
                LOG_INFO(Frontend, "Using the installed update (v{}) over the game file's (v{})",
                         *installed_version, packed_version);
                for (const auto type : {FileSys::ContentRecordType::Meta, FileSys::ContentRecordType::Program,
                                        FileSys::ContentRecordType::Data, FileSys::ContentRecordType::Control,
                                        FileSys::ContentRecordType::HtmlDocument,
                                        FileSys::ContentRecordType::LegalInformation})
                    for (u64 index = 0; index < 16; index++) { // 0.9.0-dev3: and the sub-programs (ExecuteProgram)
                        const u64 id = FileSys::GetBaseTitleIDWithProgramIndex(program_id, index);
                        if (auto file = packed.GetEntryRaw(id, type))
                            state->manual_provider->AddEntry(FileSys::TitleType::Application, type, id, file);
                    }
            } else {
                state->manual_provider->AddEntriesFromContainer(game_file);
            }
        }
    }

    Service::AM::FrontendAppletParameters load_parameters{
        .applet_id = Service::AM::AppletId::Application,
    };
#ifdef __OPENORBIS__
    // 0.9.0-dev3 (agent AB): started again for a sub-program (ExecuteProgram)?
    const int ps4_program_index = PS4ExecProgramOff() ? -1 : PS4ExecProgramTake(state->system, filepath, load_parameters);
#endif
    PS4_TRACE("main: loading game");
    PS4_STAGE("Loading {}", filepath);
    const Core::SystemResultStatus load_result = state->system.Load(*state->emu_window, filepath, load_parameters);
    PS4_TRACE("main: load result {}", int(load_result));
#ifndef __OPENORBIS__
    if (const char* out = std::getenv("EDEN_ROMFS_TEST"); out && load_result == Core::SystemResultStatus::Success)
        RomfsSelfTest(state->system, filepath, out);
#endif
#ifdef __OPENORBIS__
    if (load_result == Core::SystemResultStatus::Success) {
        // The launcher's library: remember this game's real title and icon.
        if (ps4_program_index <= 0) // a sub-program's title isn't the file's (0.9.0-dev3)
            PS4CacheTitle(state->system, filepath);
        ps4_library_note_read(filepath.c_str(), true); // 0.8.0: it loaded - not unreadable
        // 1.1.0 (agent BC): the game's title ID, version (with its update) and name, for the opt-in
        // diagnosis reports (ps4sup/diagnosis.cpp reads this line back from boot-trace.prev.log).
        {
            const u64 diag_id = state->system.GetApplicationProcessProgramID();
            const FileSys::PatchManager diag_pm(diag_id, state->system.GetFileSystemController(),
                                                state->system.GetContentProvider());
            const auto diag_meta = diag_pm.GetControlMetadata();
            const std::string diag_version = diag_meta.first ? diag_meta.first->GetVersionString() : std::string();
            const std::string diag_title = diag_meta.first ? diag_meta.first->GetApplicationName() : std::string();
            PS4_TRACE("diagnosis: game {:016X} version {} title {}", diag_id,
                      diag_version.empty() ? std::string("unknown") : diag_version,
                      diag_title.empty() ? std::string("unknown") : diag_title);
        }
#ifdef __OPENORBIS__
        if (struct stat st; stat("/data/switch-emu/romfs-test", &st) == 0)
            RomfsSelfTest(state->system, filepath, "/data/switch-emu/logs/romfs-hashes.txt");
#endif
        // Saves live per user and title: show which user is active and whether this game has saved
        // before (so a missing save after a restart can be told apart from a changed user).
        const auto user = state->system.GetProfileManager().GetUser(Settings::values.current_user.GetValue());
        if (user) {
            const u128 id = user->AsU128();
            const std::string save = fmt::format("/data/switch-emu/nand/user/save/0000000000000000/{:016X}{:016X}/{:016X}",
                                                 id[1], id[0], state->system.GetApplicationProcessProgramID());
            struct stat st;
            PS4_TRACE("saves: user {}, {} at {}", user->FormattedString(),
                      stat(save.c_str(), &st) == 0 ? "existing save" : "no save yet", save);
        } else {
            PS4_TRACE("saves: no user profile {}", Settings::values.current_user.GetValue());
        }
    }
#endif
    if (load_result != Core::SystemResultStatus::Success) {
        PS4_STAGE("Loading failed (error {})", int(load_result));
#ifdef __OPENORBIS__
        // Back to the menu (or on with the benchmark suite) instead of shutting down a system
        // that never started - that crashed in InputSubsystem::Shutdown on hardware.
        if (ps4_program_index >= 0) // 0.9.0-dev3: a sub-program relaunch failed - the page says so
            ps4_load_error_set_subprogram(ps4_program_index);
        ps4_menu_load_failed(int(load_result), filepath.c_str());
#endif
    }
    switch (load_result) {
    case Core::SystemResultStatus::Success:
        break; // Expected case
    case Core::SystemResultStatus::ErrorGetLoader:
        LOG_CRITICAL(Frontend, "Failed to obtain loader for {}!", filepath);
        return SDL_APP_FAILURE;
    case Core::SystemResultStatus::ErrorLoader:
        LOG_CRITICAL(Frontend, "Failed to load ROM!");
        return SDL_APP_FAILURE;
    case Core::SystemResultStatus::ErrorNotInitialized:
        LOG_CRITICAL(Frontend, "CPUCore not initialized");
        return SDL_APP_FAILURE;
    case Core::SystemResultStatus::ErrorVideoCore:
        LOG_CRITICAL(Frontend, "Failed to initialize VideoCore!");
        return SDL_APP_FAILURE;
    default:
        const u16 loader_id = u16(Core::SystemResultStatus::ErrorLoader);
        const u16 error_id = u16(load_result) - loader_id;
        LOG_CRITICAL(Frontend,
            "While attempting to load the ROM requested, an error occurred. Check that "
            "the keys and firmware are installed (see the README).\n\nError Code: "
            "{:04X}-{:04X}\nError Description: {}",
            loader_id, error_id, Loader::ResultStatus(error_id));
        return SDL_APP_FAILURE;
    }

    if (use_multiplayer) {
        if (auto member = Network::GetRoomMember().lock()) {
            member->BindOnChatMessageReceived(OnMessageReceived);
            member->BindOnStatusMessageReceived(OnStatusMessageReceived);
            member->BindOnStateChanged(OnStateChanged);
            member->BindOnError(OnNetworkError);
            LOG_DEBUG(Network, "Start connection to {}:{} with nickname {}", address, port, nickname);
            member->Join(nickname, address.c_str(), port, 0, Network::NoPreferredIP, password);
        } else {
            LOG_ERROR(Network, "Could not access RoomMember");
            return SDL_APP_FAILURE;
        }
    }

    {
        auto emulated_controller = state->system.HIDCore().GetEmulatedController(Core::HID::NpadIdType::Player1);
        // Players 2-8 only connect below for a pad that is here now: the saved settings would
        // otherwise reconnect an earlier session's extra players (only those mapped to a gamepad).
        for (std::size_t k = 1; k < kLocalPlayers; ++k) {
            auto& player = Settings::values.players.GetValue()[k];
            if (player.connected && Common::ParamPackage(player.buttons[0]).Get("engine", "") == "sdl") {
                player.connected = false;
                state->system.HIDCore().GetEmulatedControllerByIndex(k)->Disconnect();
            }
        }
        if (const char* script = getenv("EDEN_AUTOPRESS")) {
            StartAutopress(input_subsystem, emulated_controller, script);
            goto skip_controller_mapping;
        }
        auto const input_devices = input_subsystem.GetInputDevices();
        for (const auto& e : input_devices) {
            LOG_INFO(Input, "FOUND=Device -> {} {}", e.Get("display", "Unknown"), e.Serialize());
        }
        // First SDL gamepad (the DualShock 4 on the PS4); was a fixed input_devices[3], which is
        // out of range without a controller (crash on a headless PC).
        auto const it = std::find_if(input_devices.begin(), input_devices.end(),
                                     [](const auto& e) { return e.Get("engine", "") == "sdl"; });
        if (it == input_devices.end()) {
            LOG_WARNING(Input, "No SDL gamepad found; controller not auto-mapped");
            goto skip_controller_mapping;
        }
        auto const& device = *it;
        LOG_INFO(Input, "selected? {}", device.Serialize());
        auto const button_mappings = input_subsystem.GetButtonMappingForDevice(device);
        auto const analog_mappings = input_subsystem.GetAnalogMappingForDevice(device);
        auto const motion_mappings = input_subsystem.GetMotionMappingForDevice(device);
        for (const auto& pair : button_mappings)
            emulated_controller->SetButtonParam(pair.first, pair.second);
        for (const auto& pair : analog_mappings)
            emulated_controller->SetStickParam(pair.first, pair.second);
        for (const auto& pair : motion_mappings)
            emulated_controller->SetMotionParam(pair.first, pair.second);

        for (const auto& pair : button_mappings)
            LOG_INFO(Input, "btn:{}:{}", pair.first, pair.second.Serialize());
        for (const auto& pair : analog_mappings)
            LOG_INFO(Input, "ang:{}:{}", pair.first, pair.second.Serialize());
        for (const auto& pair : motion_mappings)
            LOG_INFO(Input, "mot:{}:{}", pair.first, pair.second.Serialize());

        emulated_controller->SaveCurrentConfig();
        emulated_controller->ReloadFromSettings();

        auto const mapped_devices = emulated_controller->GetMappedDevices();
        LOG_INFO(Input, "AND SO, WHAT MAPPED DEVICES WE GOT?");
        for (const auto& e : mapped_devices) {
            LOG_INFO(Input, "Mapped=Device? -> {}", e.Get("display", "Unknown"));
        }

        // Local multiplayer: the other SDL gamepads become Players 2..8 (Pro Controllers).
        std::vector<Common::ParamPackage> pads;
        for (const auto& e : input_devices)
            if (e.Get("engine", "") == "sdl")
                pads.push_back(e); // pads[0] is the device player 1 got
        LOG_INFO(Input, "multiplayer: {} gamepad(s) at boot", pads.size());
        for (std::size_t k = 1; k < pads.size() && k < kLocalPlayers; ++k) {
            MapLocalPlayer(state->system.HIDCore().GetEmulatedControllerByIndex(k),
                           input_subsystem.GetButtonMappingForDevice(pads[k]),
                           input_subsystem.GetAnalogMappingForDevice(pads[k]),
                           input_subsystem.GetMotionMappingForDevice(pads[k]), true);
            LOG_INFO(Input, "multiplayer: Player {} <- {} (port {}), connected: {}", k + 1,
                     pads[k].Get("display", "Unknown"), pads[k].Get("port", -1),
                     state->system.HIDCore().GetEmulatedControllerByIndex(k)->IsConnected());
        }
#ifdef __OPENORBIS__
        PS4_TRACE("multiplayer: {} DualShock 4(s) at boot, players 1-{} connected", pads.size(),
                  std::min(pads.size(), kLocalPlayers));
        PS4LogPads("at boot");
        // A user signing in later: their pad gets the next port of the same kind. Map the players
        // for those ports now (player 1's mapping on that port), connected once the pad appears.
        bool same_kind = true;
        for (std::size_t i = 0; i < pads.size(); ++i)
            same_kind = same_kind && pads[i].Get("guid", "") == pads[0].Get("guid", "") &&
                        pads[i].Get("port", -1) == int(i);
        for (std::size_t k = pads.size(); same_kind && k < kPs4MaxPads; ++k) {
            MapLocalPlayer(state->system.HIDCore().GetEmulatedControllerByIndex(k),
                           MappingOnPort(button_mappings, int(k)), MappingOnPort(analog_mappings, int(k)),
                           MappingOnPort(motion_mappings, int(k)), false);
            g_ps4_mp_waiting[k] = true;
            LOG_INFO(Input, "multiplayer: Player {} waits for a pad on port {}", k + 1, k);
        }
        g_ps4_mp_pads = int(pads.size());
#endif
    }
skip_controller_mapping:
#ifdef __OPENORBIS__
    g_ps4_remote_pad = input_subsystem.GetVirtualGamepad(); // (the engine outlives this function)
    ps4_remote_attach_game(&PS4RemoteInput, &PS4RemoteReady);
#endif

    // Core is loaded, start the GPU (makes the GPU contexts current to this thread)
    PS4_TRACE("main: starting GPU");
    state->system.GPU().Start();
    state->system.GetCpuManager().OnGpuReady();
    PS4_TRACE("main: GPU started");

    if (Settings::values.use_disk_shader_cache.GetValue()) {
        const u64 load_start = SDL_GetTicks();
        static size_t s_pipelines = 0;
        state->system.Renderer().ReadRasterizer()->LoadDiskResources(
            state->system.GetApplicationProcessProgramID(), std::stop_token{},
            [](VideoCore::LoadCallbackStage stage, size_t value, size_t total) {
                if (stage == VideoCore::LoadCallbackStage::Build)
                    s_pipelines = total;
#ifdef __OPENORBIS__
                // The loading screen (redrawn by the swap chain) shows how many are loaded.
                if (stage == VideoCore::LoadCallbackStage::Build)
                    ps4_loading_cache(unsigned(value), unsigned(total));
#endif
            });
        PS4_TRACE("shader cache: {} pipelines built from disk in {:.1f} s (async shaders {})", s_pipelines,
                  (SDL_GetTicks() - load_start) / 1000.0, Settings::values.use_asynchronous_shaders.GetValue());
    }
#ifdef __OPENORBIS__
    ps4_loading_starting_game(); // until the first frame
    g_ps4_session_start = SDL_GetTicks();
    if (Settings::values.renderer_backend.GetValue() != Settings::RendererBackend::Null)
        PS4PlayStart(filepath); // games, not benchmarks or test programs
#endif

    // don't do anything, SDL3 already exists for us :D
#ifdef __OPENORBIS__
    if (PS4ExecProgramOff()) {
        PS4_TRACE("game: 0.9.0 sub-program relaunch OFF (exec-program-off)");
    } else {
        // 0.9.0-dev3 (agent AB): see PS4ExecProgramWrite. Runs on a guest service thread; the
        // restart itself happens on the main thread (SDL_AppIterate).
        state->system.RegisterExecuteProgramCallback([state, filepath](std::size_t program_index) {
            int expected = -1;
            if (!g_ps4_exec_program.compare_exchange_strong(expected, -3))
                return; // already on its way
            PS4_TRACE("game: sub-program {} requested, relaunching", program_index);
            const u64 previous = state->system.GetApplicationProcessProgramID();
            if (program_index < 16 &&
                PS4ExecProgramWrite(int(program_index), previous, filepath, state->system.GetUserChannel())) {
                if (FILE* f = fopen("/data/switch-emu/autostart", "w"))
                    fclose(f);
                g_ps4_exec_program = int(program_index);
            } else {
                PS4_TRACE("game: sub-program {}: couldn't write the relaunch note", program_index);
                g_ps4_exec_failed_index = int(program_index);
                g_ps4_exec_program = -2;
            }
        });
    }
#endif
    state->system.RegisterExitCallback([state] {
#ifdef __OPENORBIS__
        if (g_ps4_exec_program != -1) { // a sub-program relaunch is on its way: not back to the launcher
            PS4_TRACE("main: guest exit during a sub-program relaunch (ignored)");
            return;
        }
#endif
        state->system.DeviceMemory().buffer.LogFastmemStats("guest exit");
        PS4_TRACE("main: guest program exited");
        PS4_STAGE("Finished - the program exited. Back to the launcher...");
#ifdef __OPENORBIS__
        ps4_menu_guest_exited();
#endif
    });

    // QLaunch launched applications (should) now reload shader cache.
    static std::mutex shader_cache_reload_mutex;
    state->system.RegisterApplicationChangedCallback([&state](u64 changed_program_id) {
        if (!Settings::values.use_disk_shader_cache.GetValue()) {
            return;
        }

        std::scoped_lock lk{shader_cache_reload_mutex};

        LOG_INFO(Frontend, "Reloading disk shader cache for {:016X}", changed_program_id);

        state->system.Pause();
        state->system.GPU().WaitForIdle();
        state->system.GPU().ObtainContext();

        state->system.Renderer().ReadRasterizer()->LoadDiskResources(
            changed_program_id, std::stop_token{},
            [](VideoCore::LoadCallbackStage, size_t, size_t) {});

        state->system.GPU().ReleaseContext();
        state->system.Run();
    });

    PS4_TRACE("main: running emulation");
#ifdef __OPENORBIS__
    {
        // The launcher's Profiler setting writes "profile" (rewritten at every game start); 1.1.0
        // (agent AG): "profiler-on" turns it on too and is never rewritten by the launcher, so a
        // remote script can use it ("flag profiler-on on" before "launch").
        struct stat st;
        const bool setting = stat("/data/switch-emu/profile", &st) == 0;
        const bool flag = stat("/data/switch-emu/profiler-on", &st) == 0;
        PS4_TRACE("profiler: {} (setting {}, flag file profiler-on {})", setting || flag ? "on" : "off",
                  setting ? "on" : "off", flag ? "on" : "off");
        if (setting || flag)
            ps4_sampler_start();
    }
#endif
    state->system.DeviceMemory().buffer.LogFastmemStats("emulation start");
    PS4_STAGE("Running {} (null renderer: no picture, output on the right)", filepath);
    void(state->system.Run());
    if (state->system.DebuggerEnabled())
        state->system.InitializeDebugger();
    // SDL3 main callbacks: SDL_APP_SUCCESS here would mean "quit now"; keep iterating.
    return SDL_APP_CONTINUE;
}
#ifdef __OPENORBIS__
#include "ps4_launcher.h"
static std::string g_ps4_last_perf = "Frame rate: measuring...";

// Every connected gamepad's buttons as one bit set (SDL_GamepadButton bits): any local player can
// work the Home menu (one pad: as before).
static u32 PS4GamepadButtons() {
    u32 bits = 0;
    int count = 0;
    if (SDL_JoystickID* ids = SDL_GetGamepads(&count)) {
        static u32 s_stick[8] = {}; // per pad (the PS4 driver never removes one, so indices stay put)
        for (int i = 0; i < count && i < 8; i++)
            if (SDL_Gamepad* gp = SDL_GetGamepadFromID(ids[i])) {
                for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT && b < 32; b++)
                    if (SDL_GetGamepadButton(gp, SDL_GamepadButton(b)))
                        bits |= 1u << b;
                // The left stick works like the D-pad: the larger axis wins, counted past ~55%,
                // let go below ~30% (as in the launcher, ps4_menu.cpp).
                const int x = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTX);
                const int y = SDL_GetGamepadAxis(gp, SDL_GAMEPAD_AXIS_LEFTY);
                const int amount = std::max(std::abs(x), std::abs(y));
                if (amount >= 18000)
                    s_stick[i] = 1u << (std::abs(x) >= std::abs(y)
                                            ? (x < 0 ? SDL_GAMEPAD_BUTTON_DPAD_LEFT : SDL_GAMEPAD_BUTTON_DPAD_RIGHT)
                                            : (y < 0 ? SDL_GAMEPAD_BUTTON_DPAD_UP : SDL_GAMEPAD_BUTTON_DPAD_DOWN));
                else if (amount < 10000)
                    s_stick[i] = 0;
                bits |= s_stick[i];
            }
        SDL_free(ids);
    }
    return bits;
}

// In-game Home menu (hold L3 + R3): pauses the game and draws over its last frame.
static void PS4HomeMenu(SdlState* state) {
    PS4_TRACE("main: Home menu");
    void(state->system.Pause());
    // Let the GPU thread finish what the game queued (its presents would flip over the menu).
    state->system.GPU().WaitForIdle();
    if (!ps4_swapchain_overlay_begin()) { // no frame shown yet: just leave
        ps4_menu_restart_now();
        return;
    }
    static const char* const kOverlayLabels[] = {"Performance overlay: Off", "Performance overlay: FPS",
                                                  "Performance overlay: Detailed"};
    const char* items[] = {"Resume", "Restart game", "Quit to launcher", kOverlayLabels[ps4_overlay_mode() % 3]};
    PS4PlaySave(); // the menu's time doesn't count: counted up to here, restarted on resume
    const u64 opened = SDL_GetTicks();
    Ps4HomeMenu menu{ps4_launcher_loading_title(), g_ps4_last_perf.c_str(), items, 4, 0,
                     int((opened - g_ps4_session_start) / 1000), int(g_ps4_play.seconds)};
    struct Ctx {
        const Ps4HomeMenu* menu;
        bool capture;
    } ctx{&menu, true};
    const auto draw = [](uint32_t* dst, const uint32_t* src, int pitch, void* c) {
        auto* x = static_cast<Ctx*>(c);
        ps4_status_draw_home(dst, src, pitch, x->menu, x->capture);
    };
    ps4_swapchain_overlay_draw(draw, &ctx);
    ctx.capture = false;
    // The menu's sounds: their own audio port, open only while the menu shows (the game is paused).
    ps4_sound_open();
    ps4_sound_play(kSoundMenuOpen);
    constexpr u32 kUp = 1u << SDL_GAMEPAD_BUTTON_DPAD_UP, kDown = 1u << SDL_GAMEPAD_BUTTON_DPAD_DOWN,
                  kSelect = 1u << SDL_GAMEPAD_BUTTON_SOUTH, kBack = 1u << SDL_GAMEPAD_BUTTON_EAST,
                  kSticks = (1u << SDL_GAMEPAD_BUTTON_LEFT_STICK) | (1u << SDL_GAMEPAD_BUTTON_RIGHT_STICK);
    u32 previous = PS4GamepadButtons() | kSticks; // ignore what's still held from opening it
    for (;;) {
        ps4_heartbeat(); // the menu's own loop: not a hang
        SDL_PumpEvents();
        SDL_UpdateGamepads();
        const u32 now = PS4GamepadButtons();
        const u32 pressed = now & ~previous;
        previous = now;
        const int old = menu.selected;
        if (pressed & kUp)
            menu.selected = (menu.selected + menu.count - 1) % menu.count;
        if (pressed & kDown)
            menu.selected = (menu.selected + 1) % menu.count;
        if (menu.selected != old)
            ps4_sound_play(kSoundMove);
        if (menu.selected != old || ps4_status_home_animating()) // the panel rising in, the highlight gliding
            ps4_swapchain_overlay_draw(draw, &ctx);
        if ((pressed & kBack) || ((pressed & kSelect) && menu.selected == 0)) {
            ps4_sound_play(kSoundMenuClose);
            ps4_sound_close(); // after the sound: the game's audio resumes
            ps4_swapchain_overlay_end();
            g_ps4_session_start += SDL_GetTicks() - opened; // play time leaves the menu out
            g_ps4_play.counted_to += SDL_GetTicks() - opened;
            state->system.Run();
            PS4_TRACE("main: Home menu closed, resuming");
            return;
        }
        if ((pressed & kSelect) && menu.selected == 1) {
            if (FILE* f = fopen("/data/switch-emu/autostart", "w"))
                fclose(f);
            ps4_sound_play(kSoundConfirm);
            ps4_sound_close();
            ps4_menu_restart_now();
        }
        if ((pressed & kSelect) && menu.selected == 2) {
            ps4_sound_play(kSoundBack);
            ps4_sound_close();
            ps4_menu_restart_now();
        }
        if ((pressed & kSelect) && menu.selected == 3) { // cycle the overlay (this session)
            const int mode = (ps4_overlay_mode() + 1) % 3;
            int corner = 1;
            if (FILE* f = fopen("/data/switch-emu/overlay.txt", "r")) {
                int ignored = 0;
                if (fscanf(f, "%d %d", &ignored, &corner) != 2)
                    corner = 1;
                fclose(f);
            }
            ps4_overlay_configure(mode, corner);
            ps4_sound_play(kSoundToggle);
            items[3] = kOverlayLabels[mode];
            ps4_swapchain_overlay_draw(draw, &ctx);
        }
        SDL_Delay(16);
    }
}
#endif

// EDEN_SCREENSHOTS=<dir>: saves the game's picture there every EDEN_SCREENSHOT_EVERY seconds
// (default 5) as shot-<seconds>.ppm, to see where a game is when nobody watches the screen (PC
// runs driven by EDEN_AUTOPRESS). On the PS4 the switch file /data/switch-emu/screenshots does the
// same (its contents, if a number, are the seconds between shots) into logs/shots as JPEGs (a
// session's shots replace the last session's): pictures of what a game looked like, over FTP.
static void MaybeScreenshot(Core::System& system) {
    static int every_ms = -1;
    static std::string dir;
    if (every_ms < 0) {
        every_ms = 0;
#ifdef __OPENORBIS__
        if (FILE* f = std::fopen("/data/switch-emu/screenshots", "r")) {
            double seconds = 0;
            if (std::fscanf(f, "%lf", &seconds) != 1 || seconds < 1)
                seconds = 5;
            std::fclose(f);
            dir = "/data/switch-emu/logs/shots";
            mkdir(dir.c_str(), 0777);
            if (DIR* d = opendir(dir.c_str())) {
                while (dirent* entry = readdir(d))
                    if (std::strncmp(entry->d_name, "shot-", 5) == 0)
                        unlink((dir + "/" + entry->d_name).c_str());
                closedir(d);
            }
            every_ms = int(seconds * 1000);
            PS4_TRACE("screenshots: every {:.0f} s to {}", seconds, dir);
        }
#else
        if (const char* env = std::getenv("EDEN_SCREENSHOTS")) {
            dir = env;
            const char* every = std::getenv("EDEN_SCREENSHOT_EVERY");
            every_ms = int((every ? std::atof(every) : 5.0) * 1000);
        }
#endif
    }
    if (every_ms <= 0 || !system.IsPoweredOn() || system.Renderer().IsScreenshotPending())
        return;
    static const auto start = std::chrono::steady_clock::now();
    static int next_ms = every_ms;
    const int now_ms = int(std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - start).count());
    if (now_ms < next_ms)
        return;
    next_ms = now_ms + every_ms;
    constexpr u32 kW = 1280, kH = 720;
    static std::vector<u8> pixels(size_t(kW) * kH * 4);
    const int seconds = now_ms / 1000;
    system.Renderer().RequestScreenshot(
        pixels.data(),
        [seconds](bool invert_y) {
            // Runs on the GPU thread: convert to RGB there (cheap), write the file on a thread of
            // its own (a JPEG takes the Jaguar a while).
            auto rgb = std::make_shared<std::vector<u8>>(size_t(kW) * kH * 3);
            for (u32 y = 0; y < kH; y++) {
                const u8* src = pixels.data() + size_t(invert_y ? kH - 1 - y : y) * kW * 4;
                u8* dst = rgb->data() + size_t(y) * kW * 3;
                for (u32 x = 0; x < kW; x++) { // BGRA -> RGB
                    dst[x * 3] = src[x * 4 + 2];
                    dst[x * 3 + 1] = src[x * 4 + 1];
                    dst[x * 3 + 2] = src[x * 4];
                }
            }
            std::thread([rgb, seconds] {
#ifdef __OPENORBIS__
                const std::string path = fmt::format("{}/shot-{:04d}.jpg", dir, seconds);
                if (FILE* f = std::fopen(path.c_str(), "wb")) {
                    stbi_write_jpg_to_func([](void* file, void* data, int size) {
                        std::fwrite(data, 1, size_t(size), static_cast<FILE*>(file));
                    }, f, int(kW), int(kH), 3, rgb->data(), 85);
                    std::fclose(f);
                }
#else
                const std::string path = fmt::format("{}/shot-{:04d}.ppm", dir, seconds);
                if (FILE* f = std::fopen(path.c_str(), "wb")) {
                    std::fprintf(f, "P6 %u %u 255\n", kW, kH);
                    std::fwrite(rgb->data(), 1, rgb->size(), f);
                    std::fclose(f);
                }
#endif
            }).detach();
        },
        Layout::DefaultFrameLayout(kW, kH));
}

#ifdef __OPENORBIS__
// The PS4 Vulkan driver's counters (vendor/DolphinPS4 port/mesa/ac_ps4_drm.c).
extern "C" __attribute__((weak)) void ac_ps4_get_stats(uint64_t* submitted, uint64_t* completed, uint64_t* bo_bytes,
                                                       uint64_t* bo_count);
#endif
#ifndef __OPENORBIS__
// EDEN_UPLOAD_STATS=1 (PC): what the PS4's perf line reports about GPU uploads, every 5 s on stderr.
static void MaybePrintUploadStats() {
    static const bool enabled = std::getenv("EDEN_UPLOAD_STATS") != nullptr;
    if (!enabled)
        return;
    static u64 last = SDL_GetTicks();
    static u64 s_up[7] = {};
    const u64 now = SDL_GetTicks();
    if (now - last < 5000)
        return;
    last = now;
    auto& up = VideoCommon::upload_stats;
    const u64 up_now[7] = {up.buffer_bytes.load() + up.inline_bytes.load(), up.texture_cpu_bytes.load(),
                           up.texture_converted_bytes.load(), up.texture_gpu_bytes.load(), up.texture_count.load(),
                               up.direct_bytes.load(), up.uniform_bytes.load()};
    std::fprintf(stderr, "uploads (5 s): %.1f MiB uniforms, %.1f MiB buffers (%.1f in place), %.1f MiB textures on the CPU (%.1f converted), %.1f on the GPU, %llu textures\n",
                 double(up_now[6] - s_up[6]) / 1048576.0,
                 double(up_now[0] - s_up[0]) / 1048576.0, double(up_now[5] - s_up[5]) / 1048576.0,
                 double(up_now[1] - s_up[1]) / 1048576.0, double(up_now[2] - s_up[2]) / 1048576.0, double(up_now[3] - s_up[3]) / 1048576.0,
                 (unsigned long long)(up_now[4] - s_up[4]));
    std::copy(std::begin(up_now), std::end(up_now), std::begin(s_up));
}
#endif

#ifdef __OPENORBIS__
// Every guest thread of the game: state (and what it waits for), priority, core and backtrace, to
// boot-trace.log. For games that stop making progress while the emulator itself still runs.
static void DumpGuestThreads(Core::System& system, std::string_view why) {
    Kernel::KProcess* const process = system.ApplicationProcess();
    if (!process)
        return;
    // No kernel locks: this (host) thread isn't a guest thread, and the game's threads are quiet
    // by now (that's why this runs).
    PS4_TRACE("GPU syncpoints:{}", system.Host1x().GetSyncpointManager().DebugSummary());
    PS4_TRACE("guest threads ({}):", why);
    for (const auto& thread : process->GetThreadList()) {
        const auto name = Core::GetThreadName(&thread);
        std::string line = fmt::format("  thread {} {}: {}, priority {}, core {}", thread.GetThreadId(),
                                       name ? *name : "", Core::GetThreadState(&thread), thread.GetPriority(),
                                       thread.GetActiveCore());
        // 0.7.0 (agent E): "Runnable" hides a pause (svcSetThreadActivity) - BF's GC freeze.
        if (thread.IsSuspendRequested(Kernel::SuspendType::Thread))
            line += " (paused by the game)";
        const auto& ctx = thread.GetContext();
        line += fmt::format(", pc {:#x} lr {:#x} sp {:#x} x0 {:#x} x1 {:#x} x2 {:#x}; backtrace:", ctx.pc, ctx.lr, ctx.sp,
                            ctx.r[0], ctx.r[1], ctx.r[2]);
        for (const auto& entry : Core::GetBacktrace(&thread))
            line += fmt::format(" {}+{:#x}", entry.module, entry.offset);
        PS4_TRACE("{}", line);
    }
}
#endif

#ifdef __OPENORBIS__
// Remote testing, every main loop iteration (two atomic loads while no script asks for anything):
// a restart the script wants (quit, restart, launching another game), and in-game screenshots -
// the renderer draws the game's next frame once more at 1280x720 into a buffer (no cost unless
// requested), which the script's thread turns into a PNG.
static void PS4RemotePoll(Core::System& system) {
    if (ps4_remote_exec_wanted()) {
        PS4_TRACE("remote: the script restarts the app");
        PS4PlaySave();
        ps4_menu_restart_now();
    }
    if (!ps4_remote_screenshot_wanted(false) || !system.IsPoweredOn() || system.Renderer().IsScreenshotPending() ||
        !ps4_remote_screenshot_wanted(true))
        return;
    constexpr u32 kW = 1280, kH = 720;
    static std::vector<u8> pixels; // allocated by the first screenshot
    pixels.resize(size_t(kW) * kH * 4);
    system.Renderer().RequestScreenshot(
        pixels.data(), [](bool invert_y) { ps4_remote_screenshot_done(pixels.data(), int(kW), int(kH), invert_y); },
        Layout::DefaultFrameLayout(kW, kH));
}
#endif

extern "C" SDL_AppResult SDL_AppIterate(void *appstate) {
    SdlState *state = (SdlState *)appstate;
#ifdef __OPENORBIS__
    // From the first iteration on (booting blocks this thread for longer than a hang would).
    ps4_hang_watchdog_start();
    ps4_heartbeat();
#endif
    MaybeScreenshot(state->system);
#ifndef __OPENORBIS__
    MaybePrintUploadStats();
#endif
#ifdef __OPENORBIS__
    // Nothing to draw here (rendering happens on its own thread); don't spin a whole Jaguar core.
    SDL_Delay(4);
    // 0.9.0-dev3 (agent AB): a sub-program relaunch (ExecuteProgram callback).
    if (const int index = g_ps4_exec_program.load(); index >= 0) {
        PS4_TRACE("game: restarting into sub-program {}", index);
        PS4PlaySave();
        ps4_menu_restart_now(); // autostart: the launcher starts the same game again at once
    } else if (index == -2) {
        remove("/data/switch-emu/autostart");
        ps4_load_error_set_subprogram(g_ps4_exec_failed_index);
        ps4_load_error_note(-1, ps4_menu_game_path());
        PS4PlaySave();
        ps4_menu_restart_now(); // the launcher shows the failed-load page
    }
    ps4_menu_poll_restart();
    PS4RemotePoll(state->system);
    // Hold L3 + R3 for 1 s: the Home menu (the PS button belongs to the system).
    {
        static u64 s_combo_since = 0;
        bool held = false;
        u32 buttons = 0; // every button down, one bit each (for the activity screen below)
        int count = 0;
        if (SDL_JoystickID* ids = SDL_GetGamepads(&count)) {
            for (int i = 0; i < count; i++)
                if (SDL_Gamepad* gp = SDL_GetGamepadFromID(ids[i])) {
                    held = held || (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_LEFT_STICK) &&
                                    SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_RIGHT_STICK));
                    for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT && b < 32; b++)
                        if (SDL_GetGamepadButton(gp, SDL_GamepadButton(b)))
                            buttons |= 1u << b;
                }
            SDL_free(ids);
        }
        PS4ConnectNewPads(state->system, count); // a user signed in mid-game: their player joins
        // No game on screen (benchmark suite, install): Circle cancels a suite, any button closes
        // finished results - instead of the app having to be closed with the PS button.
        static u32 s_buttons = 0;
        const u32 pressed = buttons & ~s_buttons;
        s_buttons = buttons;
        if (pressed != 0 && Settings::values.renderer_backend.GetValue() == Settings::RendererBackend::Null)
            ps4_menu_activity_input(true, (pressed & (1u << SDL_GAMEPAD_BUTTON_EAST)) != 0);
        if (g_ps4_boot_stalled && (pressed & (1u << SDL_GAMEPAD_BUTTON_EAST))) { // Circle: back to the launcher
            PS4_TRACE("main: stalled boot left for the launcher");
            ps4_menu_restart_now();
        }
        const u64 now = SDL_GetTicks();
        if (!held) {
            s_combo_since = 0;
        } else if (s_combo_since == 0) {
            s_combo_since = now;
        } else if (now - s_combo_since >= 1000 && state->system.IsPoweredOn()) {
            s_combo_since = 0;
            PS4HomeMenu(state);
        }
    }
    // Performance every 5 s in boot-trace.log (the status screen is hidden under Vulkan).
    static u64 s_last_perf = SDL_GetTicks();
    if (const u64 now = SDL_GetTicks(); now - s_last_perf >= 5000 && state->system.IsPoweredOn()) {
        s_last_perf = now;
        const Core::PerfStatsResults perf = state->system.GetAndResetPerfStats();
        static unsigned long long s_gpu_wait = 0;
        const unsigned long long gpu_wait = ps4_gpu_wait_us();
        static unsigned long long s_faults = 0;
        const unsigned long long faults = ps4_fastmem_faults.load(std::memory_order_relaxed);
        // GPU memory the Vulkan driver holds (buffers, images): with the [dmem] free figure in front
        // of every trace line, shows how close a 3D game gets to running out.
        uint64_t submitted = 0, completed = 0, bo_bytes = 0, bo_count = 0;
        if (ac_ps4_get_stats)
            ac_ps4_get_stats(&submitted, &completed, &bo_bytes, &bo_count);
        // What the GPU emulation copied in these 5 s (MiB): buffers through staging, textures
        // unswizzled on the CPU (of which converted, e.g. ASTC) or on the GPU.
        auto& up = VideoCommon::upload_stats;
        static u64 s_up[7] = {};
        const u64 up_now[7] = {up.buffer_bytes.load() + up.inline_bytes.load(), up.texture_cpu_bytes.load(),
                               up.texture_converted_bytes.load(), up.texture_gpu_bytes.load(), up.texture_count.load(),
                               up.direct_bytes.load(), up.uniform_bytes.load()};
        PS4_TRACE("perf: game {:.1f} fps, emulation speed {:.0f}%, {:.1f} ms per frame, waiting for the GPU {:.0f}% of "
                  "the time, {} fastmem faults, GPU memory {} MiB in {} buffers, uploads {:.1f} MiB uniforms, {:.1f} MiB buffers ({:.1f} in place), "
                  "{:.1f} MiB textures on the CPU ({:.1f} converted), {:.1f} on the GPU, {} textures",
                  perf.average_game_fps, perf.emulation_speed * 100.0, perf.frametime * 1000.0,
                  double(gpu_wait - s_gpu_wait) / 50000.0, faults - s_faults, // us per 5 s -> %
                  bo_bytes >> 20, bo_count, double(up_now[6] - s_up[6]) / 1048576.0, double(up_now[0] - s_up[0]) / 1048576.0,
                  double(up_now[5] - s_up[5]) / 1048576.0,
                  double(up_now[1] - s_up[1]) / 1048576.0, double(up_now[2] - s_up[2]) / 1048576.0,
                  double(up_now[3] - s_up[3]) / 1048576.0, up_now[4] - s_up[4]);
        std::copy(std::begin(up_now), std::end(up_now), std::begin(s_up));
        s_gpu_wait = gpu_wait;
        s_faults = faults;
        // 0.8.3 (agent T) thread-cpu (default on; off: thread-cpu-off): CPU use of the emulated
        // cores, the GPU thread and the Vulkan worker in these 5 s, and draws per frame - without
        // the profiler. A game core near 100% while the GPU threads have room = the game's own
        // code on that core sets the frame rate (Dread's slow scenes in dread-slow-1213).
        {
            static const bool thread_cpu = [] {
                struct stat st;
                const bool off = stat("/data/switch-emu/thread-cpu-off", &st) == 0;
                PS4_TRACE("perf: 0.8.3 thread-cpu {}: a 'perf: threads' line every 5 s (CPU use per thread, "
                          "draws per frame)", off ? "off (flag file thread-cpu-off)" : "on (default; off: thread-cpu-off)");
                return !off;
            }();
            static u64 s_draws = 0;
            const u64 draws = up.draw_count.load(std::memory_order_relaxed);
            if (thread_cpu) {
                char cpu_line[400];
                if (ps4_thread_cpu_report(cpu_line, int(sizeof(cpu_line))) > 0) {
                    const double frames = perf.average_game_fps * 5.0;
                    PS4_TRACE("perf: threads {}; {} draws in 5 s ({:.0f} per frame)", cpu_line, draws - s_draws,
                              frames >= 1.0 ? double(draws - s_draws) / frames : 0.0);
                }
            }
            s_draws = draws;
        }
        // Every 30 s: how much of the game's memory the fast path covers, and why the rest isn't.
        static int s_reports = 0;
        if (++s_reports % 6 == 0) {
            state->system.DeviceMemory().buffer.LogFastmemStats("playing");
            state->system.ApplicationMemory().PS4TrackingReport(); // 0.8.3: gpu-track line (only when changed)
            // The app's own heaps: the overflow heap is direct memory, shared with the GPU and
            // the emulated DRAM - is its reservation earning its keep?
            unsigned long long main_used = 0, main_size = 0, overflow_used = 0, overflow_size = 0;
            ps4_heap_usage(&main_used, &main_size, &overflow_used, &overflow_size);
            PS4_TRACE("heap: main {} of {} MiB in use, overflow {} of {} MiB", main_used >> 20, main_size >> 20,
                      overflow_used >> 20, overflow_size >> 20);
            ps4_heap_census_dump("30 s");
            ps4_dmem_top_report("30 s"); // 1.1.0: placement and the free blocks' offsets
            PS4PlaySave();
        }
        g_ps4_last_perf = fmt::format("Frame rate: {:.0f} fps (last 5 s)", perf.average_game_fps);
        // A game that drew frames and then stops (0 fps for 20 s): what every guest thread waits
        // for, to boot-trace.log - again 60 s later, to see what moved.
        {
            static bool s_had_frames = false;
            static int s_zero = 0, s_dumps = 0;
            s_had_frames |= perf.average_game_fps > 0.5;
            s_zero = (s_had_frames && perf.average_game_fps < 0.5) ? s_zero + 1 : 0;
            // 0.8.3 (agent S) stall-diag: while a game that drew frames is under 5 fps, where the
            // guest's supervisor calls spent these 5 s (Boomerang Fu's first-load stall). The report
            // runs every 5 s so each line covers one window; at most 120 lines per run.
            {
                const std::string svc_report = Kernel::Svc::SvcTimeReport(6);
                static int s_stall_lines = 0;
                if (!svc_report.empty() && s_had_frames && perf.average_game_fps < 5.0 && s_stall_lines < 120) {
                    s_stall_lines++;
                    PS4_TRACE("stall: {:.1f} fps; {}", perf.average_game_fps, svc_report);
                }
            }
            // Shorter stalls (a game loading, MK8D's 14 s before a race): the host threads at 5 and
            // 10 s without a frame, so hang.log's per-thread "cpu ms" show what burned the time -
            // the emulated CPUs (game code), the GPU thread or the shader builders. A few per run.
            static int s_short_dumps = 0;
            if ((s_zero == 1 || s_zero == 2) && s_short_dumps < 6) {
                s_short_dumps++;
                PS4_TRACE("main: no frame for {} s - host threads to logs/hang.log", s_zero * 5);
                ps4_dump_host_threads(unsigned(s_zero * 5));
            }
            if ((s_zero == 4 || s_zero == 16) && s_dumps < 4) {
                s_dumps++;
                DumpGuestThreads(state->system, "the game stopped drawing frames 20 s ago");
                // And the emulator's own threads (the display service, the compositor...): which
                // of them the game's request is stuck behind. To logs/hang.log.
                ps4_dump_host_threads(unsigned(s_zero * 5));
            }
            // 0.7.0 (agent C): 20 s without a frame - the frozen-game page over the game's picture
            // (error_screen.cpp; after the dumps above). Cross: the launcher; Circle: keep waiting,
            // asked again 40 s later.
            static int s_prompt_at = 4;
            if (s_zero == 0) {
                s_prompt_at = 4;
            } else if (s_zero >= s_prompt_at) {
                s_prompt_at = s_zero + 8;
                static const Ps4FreezeIo io{
                    [] { SDL_PumpEvents(); SDL_UpdateGamepads(); return uint32_t(PS4GamepadButtons()); },
                    1u << SDL_GAMEPAD_BUTTON_SOUTH, 1u << SDL_GAMEPAD_BUTTON_EAST, ps4_heartbeat,
                    [] { return ps4_remote_exec_wanted() != 0; }, ps4_menu_restart_now};
                ps4_error_freeze_prompt(&io);
            }
        }
        // A game that stops making progress before its first frame (a hang while booting): the
        // guest's supervisor calls are the pulse - hundreds a second while a game loads, next to
        // none once it waits for something that won't come. 30 s with fewer than 30: say so.
        if (!g_ps4_boot_stalled && Settings::values.renderer_backend.GetValue() != Settings::RendererBackend::Null) {
            static std::array<u64, 7> s_svc{};
            static size_t s_samples = 0;
            const u64 svc = Kernel::Svc::g_svc_count.load(std::memory_order_relaxed);
            const u64 oldest = s_svc[s_samples % s_svc.size()]; // 30 s ago, once 7 samples are in
            s_svc[s_samples % s_svc.size()] = svc;
            s_samples++;
            if (!ps4_first_frame_shown() && s_samples > s_svc.size() && svc - oldest < 30) {
                g_ps4_boot_stalled = true;
                PS4_TRACE("main: the game stopped responding before its first frame ({} supervisor calls in 30 s)",
                          svc - oldest);
                ps4_loading_failed("Nothing has happened for 30 seconds.\nIts logs are in /data/switch-emu/logs.");
            }
        }
    }
#endif
    return state->emu_window->IsOpen() ? SDL_APP_CONTINUE : SDL_APP_SUCCESS;
}
extern "C" SDL_AppResult SDL_AppEvent(void *appstate, SDL_Event *event) {
    SdlState *state = (SdlState *)appstate;
    state->emu_window->OnEvent(*event);
    // Only stop once the window has been closed (SDL_APP_SUCCESS ends the app).
    return state->emu_window->IsOpen() ? SDL_APP_CONTINUE : SDL_APP_SUCCESS;
}
extern "C" void SDL_AppQuit(void *appstate, SDL_AppResult result) {
    SdlState *state = (SdlState *)appstate;
    PS4_TRACE("quit: result {}", int(result));
    if (!state)
        return; // SDL_AppInit failed before creating the state
    state->system.DetachDebugger();
    void(state->system.Pause());
    state->system.ShutdownMainProcess();
    delete state;
}

#define VMA_IMPLEMENTATION
#include "video_core/vulkan_common/vma.h"
