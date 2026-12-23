// Renders the PS4 launcher on a desktop computer to check its layout: includes status_screen.cpp with the
// PS4 system calls stubbed out.
#include <cstdint>
#include <cstdio>
#include <sys/types.h>
extern "C" {
int32_t sceVideoOutOpen(int32_t, int32_t, int32_t, const void*) { return -1; }
int32_t sceVideoOutClose(int32_t) { return 0; }
int32_t sceVideoOutRegisterBuffers(int32_t, int32_t, void* const*, int32_t, const void*) { return 0; }
int32_t sceVideoOutUnregisterBuffers(int32_t, int32_t) { return 0; }
int32_t sceVideoOutSubmitFlip(int32_t, int32_t, uint32_t, int64_t) { return 0; }
int32_t sceVideoOutSetFlipRate(int32_t, int32_t) { return 0; }
int32_t sceVideoOutIsFlipPending(int32_t) { return 0; }
int32_t sceKernelAllocateDirectMemory(off_t, off_t, size_t, size_t, int32_t, off_t*) { return -1; }
int32_t sceKernelMapDirectMemory(void**, size_t, int32_t, int32_t, off_t, size_t) { return -1; }
int32_t sceKernelMunmap(void*, size_t) { return 0; }
int32_t sceKernelReleaseDirectMemory(off_t, size_t) { return 0; }
size_t sceKernelGetDirectMemorySize() { return 0; }
void ps4_boot_trace(const char*) {}
void ps4_sound_open() {}
void ps4_sound_play(int) {}
void ps4_sound_close() {}
}
#include <atomic>
std::atomic<unsigned long long> ps4_pipelines_built{0}; // stub.cpp on the PS4

// The icon resizer (on the console it comes from Eden's common library).
#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include "stb_image_resize.h"
#ifdef FIXED_CLOCK // (before/after comparisons: the header's clock always shows the same time)
#include <ctime>
static time_t FixedTime(time_t* t) {
    const time_t v = 1765400000;
    if (t)
        *t = v;
    return v;
}
#define time(x) FixedTime(x)
#endif
#include "status_screen.cpp"
#ifdef FIXED_CLOCK
#undef time
#endif
#include "ps4_text.cpp" // 0.9.0 (agent Y)
#include <vector>
#include <thread>
#include <string>
#include <iterator>
#include <chrono>
#include <cmath>

static void Save(const char* path) {
    FILE* f = fopen(path, "wb");
    fprintf(f, "P6 %d %d 255\n", kWidth, kHeight);
    for (int i = 0; i < kWidth * kHeight; i++) {
        const uint32_t p = g_frame[i];
        const unsigned char rgb[3] = {uint8_t(p), uint8_t(p >> 8), uint8_t(p >> 16)};
        fwrite(rgb, 1, 3, f);
    }
    fclose(f);
}

static std::string g_out;
static void Shot(const char* name) {
    const std::string path = g_out + "/" + name + ".ppm";
    Save(path.c_str());
}
static void Settle() {
    for (int i = 0; i < 60; i++) { // let animations finish, in real time as on the console
        DrawFrame(0);
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
}

// A stand-in icon: diagonal gradient between two colours with a soft circle.
static std::vector<uint32_t> MakeIcon(uint32_t a, uint32_t b) {
    std::vector<uint32_t> icon(256 * 256);
    for (int y = 0; y < 256; y++)
        for (int x = 0; x < 256; x++) {
            const float t = (x + y) / 510.0f;
            uint32_t c = Mix(a, b, t);
            const int dx = x - 170, dy = y - 90;
            if (dx * dx + dy * dy < 60 * 60)
                c = Mix(c, Rgb(255, 255, 255), 0.35f);
            icon[size_t(y) * 256 + x] = c;
        }
    return icon;
}

// Colourful stand-in box art in a few styles (so the launcher's blurred backdrop shows), seeded by
// the game's index: a sky with hills and a sun, bold stripes, a blob character, a pixel tile.
static std::vector<uint32_t> MakeArt(int seed) {
    static const uint32_t kPal[][3] = {
        {Rgb(255, 170, 40), Rgb(255, 90, 60), Rgb(250, 240, 220)},  {Rgb(60, 200, 255), Rgb(30, 90, 220), Rgb(255, 230, 90)},
        {Rgb(120, 230, 120), Rgb(20, 140, 90), Rgb(255, 255, 255)}, {Rgb(255, 90, 170), Rgb(110, 40, 200), Rgb(255, 220, 120)},
        {Rgb(255, 225, 60), Rgb(250, 120, 30), Rgb(40, 40, 60)},    {Rgb(90, 240, 220), Rgb(40, 110, 160), Rgb(255, 120, 90)},
        {Rgb(200, 120, 255), Rgb(60, 30, 120), Rgb(120, 255, 200)}, {Rgb(255, 120, 90), Rgb(160, 30, 60), Rgb(255, 240, 160)},
    };
    const uint32_t* p = kPal[seed % 8];
    const int style = (seed / 3 + seed) % 4;
    std::vector<uint32_t> icon(256 * 256);
    for (int y = 0; y < 256; y++)
        for (int x = 0; x < 256; x++) {
            uint32_t c;
            switch (style) {
            case 0: { // sky, sun, hills
                c = Mix(p[0], p[1], y / 255.0f);
                const int dx = x - 180, dy = y - 80;
                if (dx * dx + dy * dy < 38 * 38)
                    c = p[2];
                const float hill = 175 + 28 * std::sin(x / 30.0f + seed);
                if (y > hill)
                    c = Mix(p[1], Rgb(10, 10, 30), 0.45f);
                break;
            }
            case 1: // bold diagonal stripes
                c = ((x + y + seed * 13) / 40) % 3 == 0 ? p[0] : ((x + y) / 40) % 3 == 1 ? p[1] : p[2];
                break;
            case 2: { // a round character on a flat colour
                c = p[1];
                const int dx = x - 128, dy = y - 140;
                if (dx * dx + dy * dy < 80 * 80)
                    c = p[0];
                for (const int ex : {100, 156}) {
                    const int ddx = x - ex, ddy = y - 120;
                    if (ddx * ddx + ddy * ddy < 12 * 12)
                        c = Rgb(20, 20, 30);
                }
                if (y > 236)
                    c = p[2];
                break;
            }
            default: // pixel tiles
                c = ((x / 32 + y / 32 + seed) % 3 == 0) ? p[0] : ((x / 32) * (y / 32) % 4 == 1 ? p[2] : p[1]);
                break;
            }
            icon[size_t(y) * 256 + x] = c;
        }
    return icon;
}

static Ps4LauncherSetting S(const char* l, const char* v, const char* h, const char* g, int k) {
    Ps4LauncherSetting s{l, v, h};
    s.group = g;
    s.kind = k;
    return s;
}

int main(int argc, char** argv) {
    g_out = argc > 1 ? argv[1] : ".";
#ifndef PRISTINE // (0.8.2 agent J) UI=new renders the New interface, else Old (as before 0.8.2)
    ps4_launcher_set_ui(getenv("UI") && strcmp(getenv("UI"), "new") == 0);
#endif
    g_frame = static_cast<uint32_t*>(malloc(kFrameBytes));
    clock_gettime(CLOCK_MONOTONIC, &g_start); // the status screen's "running" clock
    // A sample library: placeholder games plus the test programs, with stand-in box art.
    const auto smb = MakeArt(0);
    const auto hb = MakeIcon(Rgb(40, 120, 220), Rgb(20, 40, 100));
    static const char* const names[] = {"Sample Platformer", "Sample Puzzle Game", "Sample Adventure",
        "Sample Racing Game", "Sample Farming Game", "Sample RPG Chapter 1&2", "Sample Indie Game", "Sample Party Game",
        "Sample Kart Racer", "Sample 3D Platformer", "Sample Open-World Adventure: A Very Long Title", "Sample Shooter",
        "Sample Action Game", "Sample Sandbox", "Sample Co-op Game", "Sample Arcade Game", "Sample Puzzle Duo",
        "Sample Fighter", "Sample Mini-Games", "Sample Ghost Game", "Sample Monster Game", "Sample JRPG",
        "Sample Life Sim", "Sample Brawler", "Sample Side-Scroller", "Sample Climbing Game", "Graphics Test",
        "Controller Test", "Audio Test", "gpu-test"};
    std::vector<std::vector<uint32_t>> art;
    for (size_t i = 0; i < std::size(names); i++)
        art.push_back(MakeArt(int(i)));
    std::vector<std::string> details;
    std::vector<Ps4LauncherGame> library;
    for (const char* n : names) {
        const bool homebrew = strstr(n, " Test") != nullptr || strcmp(n, "gpu-test") == 0;
        // (0.8.3 agent U: Sample Adventure is on a USB drive - ps4_menu.cpp FileDetail adds ", on USB")
        details.push_back(strcmp(n, "Sample Platformer") == 0 ? "NSP, 203 MB" : homebrew ? "Homebrew, 412 KB"
                          : strcmp(n, "Sample Adventure") == 0 ? "NSP, 3.4 GB, on USB" : "NSP, 3.4 GB");
    }
    for (size_t i = 0; i < std::size(names); i++) {
        const bool homebrew = strstr(names[i], " Test") != nullptr || strcmp(names[i], "gpu-test") == 0;
        // Most games have box art; two show the initials tile used before a game's first start.
        const bool tile = strcmp(names[i], "Sample Ghost Game") == 0 || strcmp(names[i], "Sample JRPG") == 0;
        Ps4LauncherGame g{names[i], details[i].c_str(),
                          i == 0 ? smb.data() : homebrew ? hb.data() : tile ? nullptr : art[i].data()};
        g.played = i == 0 ? "12 h 31 min played" : i < 5 ? "3 h 4 min played" : "";
        g.last = i == 0 ? "Last played yesterday" : i < 5 ? "Last played Oct 08" : "";
        library.push_back(g);
    }
    ps4_launcher_set_games(library.data(), int(library.size()));
    ps4_launcher_set_info(1, true);

    // The settings as ps4_menu.cpp builds them (all games, then a game's own).
    const auto row = [](const char* group, const char* label, const char* value, int kind, const char* help,
                        int status = 0, bool changed = false) {
        Ps4LauncherSetting s{label, value, help};
        s.group = group, s.kind = kind, s.status = status, s.changed = changed;
        return s;
    };
    const char* kRendererHelp = "Vulkan draws the game on the PS4's GPU. Off runs without graphics and shows the "
                                "status screen instead (CPU tests).";
    const char* kModeHelp = "Handheld renders at 720p instead of 1080p: much less GPU work, often a big speed-up on "
                            "the PS4. Docked looks sharper.";
    const char* kSpreadHelp = "Lets the game's helper threads (music, loading) run on idle CPU cores: fewer lag "
                              "spikes. Turn off if a game misbehaves.";
    const auto per_game = [&](bool game, std::vector<Ps4LauncherSetting>& out) {
        out.push_back(row("Graphics", "Renderer", "Vulkan", kSettingChoice, kRendererHelp));
        out.push_back(row("Graphics", "Console mode", game ? "Handheld" : "Docked", kSettingChoice, kModeHelp, 0, game));
        out.push_back(row("Graphics", "Resolution", game ? "0.75x" : "1x (native)", kSettingChoice,
                          "Renders below the game's own resolution for speed (the picture gets softer). 1x is what the game asks for.", 0, game));
        out.push_back(row("Graphics", "GPU accuracy", "Low", kSettingChoice,
                          "Low skips some exact GPU synchronisation for speed. Try High if a game shows missing or flickering graphics."));
        out.push_back(row("Performance", "Multi-core", "On", kSettingToggle, "Runs the Switch's CPU cores on separate PS4 cores. Faster; turn off only to test a game that misbehaves."));
        out.push_back(row("Performance", "Fastmem", "On", kSettingToggle, "x"));
        out.push_back(row("Performance", "CPU accuracy", game ? "Unsafe" : "Auto", kSettingChoice, "x", 0, game));
        out.push_back(row("Performance", "Async shaders", game ? "Off" : "On", kSettingToggle, "x", 0, game));
        out.push_back(row("Performance", "Spread game threads", "Off", kSettingToggle, kSpreadHelp));
        out.push_back(row("Performance", "Pin threads to cores", "Off", kSettingToggle, "x"));
        out.push_back(row("Controls", "Button layout", "Switch positions", kSettingChoice, "x"));
        out.push_back(row("Controls", "Test controllers", "", kSettingAction, "Opens the Controllers tab."));
        out.push_back(row("Overlay & debug", "Performance overlay", "Detailed", kSettingChoice,
                          "The frame rate in a corner while playing; Detailed adds frame times, GPU waits, new shaders and free GPU memory. Also in the Home menu."));
        out.push_back(row("Overlay & debug", "Overlay position", "Top right", kSettingChoice, "x"));
        out.push_back(row("Overlay & debug", "Profiler", "Off", kSettingToggle, "x"));
        out.push_back(row("Overlay & debug", "Debug mode", "Off", kSettingToggle, "x"));
    };
    std::vector<Ps4LauncherSetting> all, game;
    per_game(false, all);
    all.push_back(row("Launcher", "Games layout", "Grid", kSettingChoice, "x"));
    all.push_back(row("Launcher", "Sort games", "Recently played", kSettingChoice, "x"));
    all.push_back(row("Launcher", "Screensaver", "After 5 min", kSettingChoice,
                      "A slow slideshow of your games' pictures when nothing is pressed for a while. Any button brings the launcher back."));
    all.push_back(row("Launcher", "Interface", getenv("UI") && strcmp(getenv("UI"), "new") == 0 ? "New" : "Old",
                      kSettingChoice,
                      "New: black and white with large titles, made for the TV. Old: the look of 0.8.0. Changes at once."));
    all.push_back(row("Tools", "Install updates and DLC", "1 file", kSettingAction, "x"));
    all.push_back(row("Tools", "Back up saves", "Done: 12 files", kSettingAction,
                      "Copies all save data to /data/switch-emu/save-backups/<date and time>. To restore, copy a backup's folders back into nand/user/save."));
    all.push_back(row("Tools", "Run all benchmarks", "", kSettingAction, "x"));
    all.push_back(row("Tools", "Remote testing", "On", kSettingToggle,
                      "Lets a PC on your network run tests over FTP: scripts put in /data/switch-emu/remote/cmd.txt start "
                      "games, press buttons and take screenshots. Leave off for normal play."));
    const char* kRenderTestHelp = "Where does the time go? No drawing: no graphics at all (CPU cost only). Flat "
                                  "colours: real shapes in plain colours, no textures (little shader work). Normal "
                                  "for playing.";
    all.push_back(row("Tools", "Rendering test", "Normal", kSettingChoice, kRenderTestHelp));
    all.push_back(row("System", "Keys", "Found", kSettingText, "prod.keys and title.keys from your own Switch go in /data/switch-emu/keys. Cross checks again.", 1));
    all.push_back(row("System", "Firmware", "Missing", kSettingText, "x", -1));
    all.push_back(row("System", "Version", "v0.1.5", kSettingText, "x"));
    all.push_back(row("System", "PS4", "11.00, CPU 1.6 GHz", kSettingText, "x"));
    // Settings > About (0.6.0), as ps4_menu.cpp builds it.
    all.push_back(row("About", "Omni-Station", "v0.6.0", kSettingText,
                      "Omni-Station by Olusen_Bg. The same version as Settings > System; include it in bug reports."));
    all.push_back(row("About", "Author", "Olusen_Bg", kSettingText, "Omni-Station by Olusen_Bg."));
    all.push_back(row("About", "Source code", "github.com/OlusenBg/Omni-Station", kSettingText,
                      "The source code, releases and bug reports: https://github.com/OlusenBg/Omni-Station"));
    all.push_back(row("About", "Based on", "PS4 Switch Emu, a port of the Eden emulator", kSettingText,
                      "Based on PS4 Switch Emu, a port of the Eden emulator (a Nintendo Switch emulator) to the PS4."));
    all.push_back(row("About", "License", "GNU GPL v3 or later", kSettingText,
                      "Free software under the GNU General Public License, version 3 or (at your option) any later "
                      "version. It comes with no warranty."));
    const int about_row = int(all.size()) - 5;
    per_game(true, game);
    game.push_back(row("Tools", "Rendering test", "Flat colours", kSettingChoice, kRenderTestHelp, 0, true));
    game.push_back(row("This game", "Use the settings for all games", "Reset", kSettingAction,
                       "Removes this game's own settings: it follows the settings for all games again."));

    // Controllers: one pad at rest, and four with inputs held.
    const auto pad = [](int player, const char* name, uint32_t light) {
        Ps4LauncherPad p{};
        p.player = player;
        snprintf(p.name, sizeof(p.name), "%s", name);
        p.connected = true;
        p.lx = p.ly = p.rx = p.ry = 128;
        p.light = light;
        return p;
    };
    std::vector<Ps4LauncherPad> one = {pad(1, "Olu", 0x2850FF)};
    std::vector<Ps4LauncherPad> four = {pad(1, "Olu", 0x2850FF), pad(2, "Player Two", 0xFF3030),
                                        pad(3, "Guest", 0x30DC60), pad(4, "Kid", 0xFF40C8)};
    four[0].buttons = 0x4000 | 0x0020; // Cross, Right
    four[0].lx = 40, four[0].ly = 200, four[0].r2 = 180, four[0].rumble_small = 180;
    four[1].buttons = 0x0400 | 0x0004, four[1].l2 = 255, four[1].rx = 220, four[1].ry = 60, four[1].rumble_big = 255; // L1, R3
    four[2].touches = 2, four[2].tx[0] = 400, four[2].ty[0] = 300, four[2].tx[1] = 1500, four[2].ty[1] = 700;
    four[3].connected = false;

    ps4_launcher_show(true);
    if (const char* langs = getenv("LANGS")) { // 0.9.0 (agent Y): LANGS=all (or "de ja ar"): the first-boot
        // pages, the library and the settings in each language, as <code>-1-language.png ...
        ps4_launcher_set_settings(all.data(), int(all.size()));
        std::vector<std::string> played(library.size()), last(library.size());
        for (int li = 0; li < ps4_lang_count(); li++) {
            const Ps4Language& info = ps4_lang_info(li);
            if (strcmp(langs, "all") != 0 && !strstr(langs, info.code))
                continue;
            if (!ps4_lang_available(li) || !ps4_lang_select(li, false)) {
                fprintf(stderr, "%s: no language file\n", info.code);
                continue;
            }
            // What ps4_menu.cpp builds with TrF (the library's own lines).
            for (size_t i = 0; i < library.size(); i++) {
                played[i] = i == 0 ? TrF("{} h {} min played", 12, 31) : i < 5 ? TrF("{} h {} min played", 3, 4) : "";
                last[i] = i == 0 ? Tr("Last played yesterday") : i < 5 ? TrF("Last played {}", "08.10.2026") : "";
                library[i].played = played[i].c_str();
                library[i].last = last[i].c_str();
            }
            ps4_launcher_set_games(library.data(), int(library.size()));
            ps4_launcher_set_layout(kLayoutGrid);
            Ps4FirstBootView v;
            for (int i = 0; i < ps4_lang_count() && v.count < kFirstBootMaxLanguages; i++)
                if (ps4_lang_available(i))
                    v.language[v.count++] = i;
            for (int i = 0; i < v.count; i++)
                if (v.language[i] == li)
                    v.selected = i;
            v.username = "Olu";
            v.items_ok[0] = true, v.items_ok[1] = false, v.items_ok[2] = true;
            const std::string code = info.code;
            for (int step = 0; step < kFirstBootSteps; step++) {
                v.step = step;
                ps4_firstboot_show(&v);
                Settle();
                static const char* const kNames[] = {"-1-language", "-2-name", "-3-games"};
                Shot((code + kNames[step]).c_str());
            }
            ps4_firstboot_show(nullptr);
            ps4_launcher_set_state(0, 0, 0);
            Settle();
            Shot((code + "-4-library").c_str());
            ps4_launcher_set_settings_focus(true);
            ps4_launcher_set_state(kLauncherSettings, 0, 0);
            Settle();
            Shot((code + "-5-settings").c_str());
            ps4_launcher_set_settings_focus(false);
            fprintf(stderr, "%s: text memory %zu KB\n", info.code, ps4_text_memory() / 1024);
        }
        return 0;
    }
    if (const char* langs = getenv("DEV4")) { // 0.9.0-dev4 (agent AC): DEV4="en de ja ar" - the Boost Mode
        // toast, the first-boot page with the tester note, the unreadable-file page naming a USB folder.
        ps4_launcher_set_settings(all.data(), int(all.size()));
        ps4_launcher_set_games(library.data(), int(library.size()));
        ps4_launcher_set_layout(kLayoutGrid);
        for (int li = 0; li < ps4_lang_count(); li++) {
            const Ps4Language& info = ps4_lang_info(li);
            if (!strstr(langs, info.code) || !ps4_lang_available(li) || !ps4_lang_select(li, false))
                continue;
            const std::string code = info.code;
            ps4_launcher_set_state(0, 0, 0);
            Settle();
            ps4_launcher_toast("PS4 Pro: turn on Boost Mode (Settings > System) for about 30% more speed");
            for (int i = 0; i < 20; i++) // the toast sliding in
                DrawFrame(0);
            Shot((code + "-boost-toast").c_str());
            g_toast[0] = 0;
            Ps4FirstBootView v;
            for (int i = 0; i < ps4_lang_count() && v.count < kFirstBootMaxLanguages; i++)
                if (ps4_lang_available(i))
                    v.language[v.count++] = i;
            v.username = "Olu";
            v.items_ok[0] = true, v.items_ok[1] = false, v.items_ok[2] = true;
            v.step = kFirstBootGames;
            v.tester_note = true;
            ps4_firstboot_show(&v);
            Settle();
            Shot((code + "-firstboot-tester-note").c_str());
            ps4_firstboot_show(nullptr);
            Ps4Page page;
            page.icon = kPageIconError;
            const std::string body = TrF("This game file couldn't be read. It may be damaged or incomplete - copy it again.\n"
                                         "Copy it to {} again and wait until the copy has fully finished, then "
                                         "start it from the library.", "/usb0/omni-station/games/");
            const std::string detail = TrF("File: {}", "Sample Adventure.nsp") + "  -  " + TrF("Error {}", 12) + " (bad NCA header)";
            page.heading = Tr("COULDN'T START THE GAME");
            page.title = Tr("This game file couldn't be read");
            page.body = body.c_str();
            page.detail = detail.c_str();
            page.cross = "Back to the launcher";
            ps4_status_set_page(&page);
            Settle();
            Shot((code + "-load-error-usb").c_str());
            ps4_status_set_page(nullptr);
            Settle();
        }
        return 0;
    }
    if (getenv("BENCH")) { // BENCH=1: time each launcher screen instead of taking screenshots
        // Real icons on every card (the worst case: icon scaling and copying, not plain tiles).
        for (auto& game : library)
            if (!game.icon)
                game.icon = smb.data();
        ps4_launcher_set_games(library.data(), int(library.size()));
        ps4_launcher_set_settings(all.data(), int(all.size()));
        ps4_launcher_set_info(1, true);
        const char* only = getenv("BENCH_ONLY"); // a scenario name prefix, for profiling one
        const auto bench = [only](const char* name, auto&& each_frame) {
            if (only && strncmp(name, only, strlen(only)) != 0)
                return;
            for (int i = 0; i < 10; i++) { // warm up: caches, settled animations
                each_frame(i);
                DrawFrame(0);
            }
            static const int kFrames = getenv("BENCH_FRAMES") ? atoi(getenv("BENCH_FRAMES")) : 120;
            const auto t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < kFrames; i++) {
                each_frame(i);
                DrawFrame(0);
            }
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            printf("%-34s %6.2f ms per frame\n", name, ms / kFrames);
        };
        ps4_launcher_set_layout(kLayoutGrid);
        for (const bool holding : {false, true}) { // the splash alone (DrawFrame would add the launcher)
            const auto t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < 120; i++)
                DrawSplash((holding ? 2.0 : 0.2) + i * 0.016, holding);
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            printf("%-34s %6.2f ms per frame\n", holding ? "splash holding" : "splash animating", ms / 120);
        }
        bench("grid, still", [](int) { ps4_launcher_set_state(0, 3, 0); });
        bench("grid, moving every frame", [](int i) { ps4_launcher_set_state(0, 3 + (i / 4) % 2, 0); });
        ps4_launcher_set_layout(kLayoutShelf);
        bench("shelf, still", [](int) { ps4_launcher_set_state(0, 3, 0); });
        bench("shelf, moving every frame", [](int i) { ps4_launcher_set_state(0, 3 + (i / 4) % 2, 0); });
        ps4_launcher_set_layout(kLayoutGrid);
        ps4_launcher_set_settings_focus(true);
        bench("settings, still", [](int) { ps4_launcher_set_state(2, 0, 5); });
        bench("settings, moving every frame", [](int i) { ps4_launcher_set_state(2, 0, 5 + (i / 4) % 2); });
        ps4_launcher_set_settings_focus(false);
        bench("settings, category every frame", [](int i) { ps4_launcher_set_state(2, 0, (i / 4) % 2 ? 4 : 10); });
        ps4_launcher_set_pads(four.data(), 4);
        bench("controllers, 4 pads", [&](int i) {
            four[0].lx = uint8_t(i * 7);
            ps4_launcher_set_pads(four.data(), 4);
            ps4_launcher_set_state(1, 3, 0);
        });
        bench("page cross-fade (worst frame)", [](int i) {
            ps4_launcher_set_state((i % 2) * 2, 3, 5); // a tab change every frame: snapshot + blend
        });
        ps4_launcher_set_state(0, 3, 0);
        ps4_launcher_screensaver(true);
        bench("screensaver, first slide", [](int) {});
        g_saver.t0 = Elapsed() - 3.0; // mid-slide
        bench("screensaver, one slide", [](int) {});
        bench("screensaver, cross-fade", [](int) { g_saver.t0 = Elapsed() - (kSlideTime + 0.6); });
        ps4_launcher_screensaver(false);
        DrawFrame(0);
        bench("launch zoom", [](int i) {
            if (i == 0)
                g_launch_snapped = false;
            g_launch_t0 = Elapsed() - 0.15; // partway, every frame
        });
        g_launch_t0 = -1;
        {
            ps4_launcher_set_loading("Sample Platformer", smb.data());
            ps4_loading_starting_game();
            std::vector<uint32_t> fb(size_t(kWidth) * kHeight);
            const auto t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < 120; i++)
                ps4_status_render_loading(fb.data(), kWidth, nullptr);
            printf("%-34s %6.2f ms per frame\n", "loading screen",
                   std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / 120);
        }
        g_launch_t0 = -1;
        return 0;
    }

    ps4_launcher_set_state(0, 0, 0);
    Settle();
    // The splash screen at points of its animation, then holding while the library is read.
    std::snprintf(g_version, sizeof(g_version), "v00.86");
    for (const auto& [t, name] : std::vector<std::pair<double, const char*>>{
             {0.25, "00a-splash-0.25s"}, {0.55, "00b-splash-0.55s"}, {0.9, "00c-splash-0.9s"}, {1.5, "00d-splash-1.5s"}}) {
        DrawSplash(t, false);
        Shot(name);
    }
    ps4_status_set_stage("Reading game info (3 of 12)");
    DrawSplash(2.6, true);
    Shot("00e-splash-holding");
    ps4_status_set_stage("Starting");
    Settle(); // the launcher again (the splash shots drew straight into the frame)
    Shot("01-games");
    ps4_launcher_set_state(0, 2, 0); // 0.8.3 (agent U): a game on a USB drive
    Settle();
    Shot("01u-games-usb");
    ps4_launcher_set_state(0, 18, 0);
    Settle();
    ps4_launcher_toast("Sample Platformer now has its own settings");
    for (int i = 0; i < 20; i++) // the toast sliding in
        DrawFrame(0);
    Shot("02-games-scrolled");
    g_toast[0] = 0;
    ps4_launcher_set_layout(kLayoutShelf);
    ps4_launcher_set_state(0, 0, 0);
    Settle();
    Shot("02b-games-shelf");
    for (int i = 1; i <= 6; i++) {
        ps4_launcher_set_state(0, i, 0);
        Settle();
    }
    Shot("02c-games-shelf-moved");
    ps4_launcher_set_state(0, 7, 0); // a frame partway through the glide
    for (int i = 0; i < 4; i++) {
        DrawFrame(0);
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
    Shot("02d-games-shelf-gliding");
    ps4_launcher_set_state(0, 2, 0); // 0.8.3 (agent U): a game on a USB drive
    Settle();
    Shot("02e-games-shelf-usb");
    ps4_launcher_set_layout(kLayoutGrid);
    ps4_launcher_set_state(0, 0, 0);
    Settle();

    // Controllers.
    ps4_launcher_set_pads(one.data(), 1);
    ps4_launcher_set_state(1, 0, 0);
    Settle();
    Shot("03-controllers-one");
    ps4_launcher_set_pads(four.data(), 4);
    Settle();
    Shot("03b-controllers-four");
    ps4_launcher_set_pads(nullptr, 0);
    Settle();
    Shot("03c-controllers-none");

    // Settings: the category list, then into the rows.
    ps4_launcher_set_settings(all.data(), int(all.size()));
    ps4_launcher_set_scope(nullptr, true);
    ps4_launcher_set_settings_focus(false);
    ps4_launcher_set_state(2, 0, 0);
    Settle();
    Shot("04-settings");
    ps4_launcher_set_settings_focus(true);
    ps4_launcher_set_state(2, 0, 1);
    Settle();
    Shot("04b-settings-graphics");
    ps4_launcher_set_state(2, 0, 8);
    Settle();
    Shot("04c-settings-performance");
    ps4_launcher_set_state(2, 0, 18);
    Settle();
    Shot("04d-settings-launcher");
    ps4_launcher_set_state(2, 0, 19); // (0.8.2: the Interface row; the rows after it moved down one)
    Settle();
    Shot("04d2-settings-launcher-interface");
    ps4_launcher_set_state(2, 0, 21);
    Settle();
    ps4_launcher_toast("Save backup: Done: 12 files");
    for (int i = 0; i < 20; i++)
        DrawFrame(0);
    Shot("04e-settings-tools");
    g_toast[0] = 0;
    ps4_launcher_set_state(2, 0, 23);
    Settle();
    Shot("04e2-settings-remote-testing");
    ps4_launcher_set_settings_focus(false);
    ps4_launcher_set_state(2, 0, 24);
    Settle();
    Shot("04f-settings-system");
    ps4_launcher_set_state(2, 0, about_row);
    Settle();
    Shot("04g-settings-about");
    ps4_launcher_set_settings_focus(true);
    ps4_launcher_set_state(2, 0, about_row);
    Settle();
    Shot("04h-settings-about-rows");
    ps4_launcher_set_state(2, 0, about_row + 2);
    Settle();
    Shot("04i-settings-about-source");
    ps4_launcher_set_settings_focus(false);
    ps4_launcher_set_settings(game.data(), int(game.size()));
    ps4_launcher_set_scope("Own settings", true);
    ps4_launcher_set_settings_focus(true);
    ps4_launcher_set_state(2, 0, 1);
    Settle();
    Shot("05-settings-this-game");
    ps4_launcher_set_settings_focus(false);
    ps4_launcher_set_state(2, 0, int(game.size()) - 1);
    Settle();
    Shot("05b-settings-this-game-reset");
    ps4_launcher_set_scope(nullptr, true);
    ps4_launcher_set_settings(all.data(), int(all.size()));

    // The screensaver: the launcher fading out, a slide, a cross-fade between two.
    ps4_launcher_set_state(0, 0, 0);
    Settle();
    ps4_launcher_screensaver(true);
    DrawFrame(0);
    g_saver.t0 = Elapsed() - 0.5;
    DrawFrame(0);
    Shot("06-screensaver-fading-in");
    g_saver.t0 = Elapsed() - 4.0;
    for (int i = 0; i < 60; i++) { // (the backdrop's slow fade, in real time)
        DrawFrame(0);
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
    g_saver.t0 = Elapsed() - 4.0;
    DrawFrame(0);
    Shot("06b-screensaver");
    g_saver.t0 = Elapsed() - (kSlideTime + 0.7);
    DrawFrame(0);
    Shot("06c-screensaver-crossfade");
    g_saver.t0 = Elapsed() - (3 * kSlideTime + 5);
    for (int i = 0; i < 60; i++) {
        DrawFrame(0);
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
    g_saver.t0 = Elapsed() - (3 * kSlideTime + 5);
    DrawFrame(0);
    Shot("06d-screensaver-later");
    ps4_launcher_screensaver(false);
    Settle();

    ps4_launcher_set_games(library.data(), 0);
    ps4_launcher_set_info(0, false);
    ps4_launcher_toast("Keys missing - see Settings > System");
    ps4_launcher_set_state(0, 0, 0);
    Settle();
    Shot("07-empty-library");

    // The launch zoom, partway: from the grid's selected card toward the loading screen's.
    ps4_launcher_show(true);
    ps4_launcher_set_games(library.data(), int(library.size()));
    ps4_launcher_set_info(1, true);
    ps4_launcher_set_layout(kLayoutGrid);
    ps4_launcher_set_state(0, 0, 0);
    Settle();
    g_launch_snapped = false;
    g_launch_t0 = Elapsed();
    for (int i = 0; i < 7; i++) {
        DrawFrame(0);
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
    Shot("08a-launch-zoom");
    g_launch_t0 = -1;
    ps4_launcher_set_loading("Sample Platformer", smb.data());
    std::vector<uint32_t> fb(size_t(kWidth) * kHeight);
    {
        const auto shot = [&](const char* name) {
            ps4_status_render_loading(fb.data(), kWidth, nullptr);
            memcpy(g_frame, fb.data(), fb.size() * 4);
            Shot(name);
        };
        shot("08-loading-graphics");
        ps4_loading_cache(120, 431);
        shot("08-loading");
        ps4_loading_starting_game();
        g_load.stage_time -= 14; // 14 s into the game's start
        ps4_pipelines_built += 37;
        shot("08b-loading-starting");
        ps4_launcher_set_loading("Sample Platformer", smb.data());
        ps4_loading_starting_game(); // a first start: nothing in the cache
        g_load.stage_time -= 75;
        ps4_pipelines_built += 212;
        shot("08c-loading-first-start");
        ps4_loading_failed("Nothing has happened for 30 seconds.\nIts logs are in /data/switch-emu/logs.");
        shot("08d-loading-failed");
        g_load.failed = false;
    }

    // Home menu over a stand-in game frame.
    for (int y = 0; y < kHeight; y++)
        for (int x = 0; x < kWidth; x++) {
            uint32_t c = Mix(Rgb(110, 170, 230), Rgb(250, 220, 180), float(y) / kHeight);
            if (y > 760)
                c = ((x / 80 + y / 80) & 1) ? Rgb(90, 60, 40) : Rgb(70, 45, 30);
            const int dx = x - 960, dy = y - 700;
            if (dx * dx + dy * dy < 50 * 50)
                c = Rgb(200, 30, 40);
            fb[size_t(y) * kWidth + x] = c;
        }
    static const char* const items[] = {"Resume", "Restart game", "Quit to launcher", "Performance overlay: Detailed"};
    Ps4HomeMenu menu{"Sample Platformer", "Frame rate: 58 fps (last 5 s)", items, 4, 0, 23 * 60 + 41, 12 * 3600 + 31 * 60};
    std::vector<uint32_t> out(size_t(kWidth) * kHeight);
    ps4_status_draw_home(out.data(), fb.data(), kWidth, &menu, true);
    for (int i = 0; i < 30 && ps4_status_home_animating(); i++) { // the panel rising in
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
        ps4_status_draw_home(out.data(), fb.data(), kWidth, &menu, false);
    }
    memcpy(g_frame, out.data(), kFrameBytes);
    Shot("09-home-menu");
    menu.selected = 2; // the highlight gliding down two items: a frame partway
    ps4_status_draw_home(out.data(), fb.data(), kWidth, &menu, false);
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    ps4_status_draw_home(out.data(), fb.data(), kWidth, &menu, false);
    memcpy(g_frame, out.data(), kFrameBytes);
    Shot("09b-home-menu-moving");

    // Performance overlay stamped onto the stand-in game frame (as the GPU copy does).
    {
        const auto stamp = [&](int mode, int corner, const Ps4OverlayStats& st) {
            const int w = mode == kOverlayFps ? kOverlayFpsW : kOverlayDetailW;
            const int h = mode == kOverlayFps ? kOverlayFpsH : kOverlayDetailH;
            std::vector<uint32_t> panel(size_t(w) * h);
            Ps4OverlayStats copy = st;
            copy.mode = mode;
            ps4_status_render_overlay(panel.data(), w, h, &copy);
            const int x = (corner & 1) ? kWidth - w - 28 : 28, y = (corner & 2) ? kHeight - h - 28 : 28;
            for (int r = 0; r < h; r++)
                memcpy(g_frame + size_t(y + r) * kWidth + x, panel.data() + size_t(r) * w, size_t(w) * 4);
        };
        Ps4OverlayStats st{};
        st.fps = 58.4f, st.frame_ms = 17.1f, st.worst_ms = 33.4f, st.gpu_wait = 0.12f, st.new_shaders = 3,
        st.gpu_free_mb = 359;
        memcpy(g_frame, fb.data(), kFrameBytes);
        stamp(kOverlayFps, kOverlayTopRight, st);
        Shot("11-overlay-fps");
        st.fps = 34.2f, st.frame_ms = 29.2f, st.worst_ms = 183.0f, st.gpu_wait = 0.41f;
        st.history_count = 120; // mostly 30 fps with jitter, a few 60 fps runs, two stutters
        for (int i = 0; i < 120; i++)
            st.history[i] = (i / 20) % 3 == 1 ? 16.7f : 33.3f + float((i * 7) % 5) - 2.0f;
        st.history[47] = 95.0f, st.history[101] = 183.0f;
        memcpy(g_frame, fb.data(), kFrameBytes);
        stamp(kOverlayDetailed, kOverlayTopLeft, st);
        Shot("12-overlay-detailed");
        // The unsupported-applet notice, top centre (as vk_present_manager.cpp stamps it).
        ps4_status_notice("This feature isn't available on PS4");
        unsigned version = 0;
        float slide = 0;
        ps4_status_notice_active(&version, &slide);
        std::vector<uint32_t> panel(size_t(kNoticeW) * kNoticeH);
        ps4_status_render_notice(panel.data(), kNoticeW, kNoticeH);
        memcpy(g_frame, fb.data(), kFrameBytes);
        for (int r = 0; r < kNoticeH; r++)
            memcpy(g_frame + size_t(40 + r) * kWidth + (kWidth - kNoticeW) / 2, panel.data() + size_t(r) * kNoticeW,
                   size_t(kNoticeW) * 4);
        Shot("13-notice-in-game");
    }

    // The status screen (graphics off: CPU tests and the benchmark suite).
    ps4_launcher_show(false);
    for (const char* line : {"main: eden-cli starting, heap 512 MiB from system flexible memory",
                             "host memory: 4096 MiB emulated DRAM; direct memory 4608 MiB total",
                             "fastmem: reserved 16 GiB arena at 0x201200000", "main: system initialized",
                             "main: loading game", "main: load result 0", "main: running emulation"})
        ps4_status_push(line);
    g_loading_title[0] = 0; // not starting a game: the activity screen
    {
        const std::string results = g_out + "/bench-results.txt";
        if (FILE* f = fopen(results.c_str(), "w")) {
            fputs("Benchmark suite (real seconds, lower is faster)\n"
                  "single-core, no fastmem: integer 10.1 s, float 25.3 s, memory 12.8 s\n", f);
            fclose(f);
        }
        ps4_status_watch_file(results.c_str(), "Benchmark results");
        ps4_status_set_stage("Benchmark suite 2/5: multi-core, fastmem");
        DrawFrame(1);
        Shot("10-status-screen");
        if (FILE* f = fopen(results.c_str(), "a")) {
            fputs("multi-core, no fastmem: integer 6.0 s, float 18.9 s, memory 12.5 s\n"
                  "single-core, fastmem: integer 9.7 s, float 23.5 s, memory 6.5 s\n"
                  "multi-core, fastmem: integer 6.0 s, float 19.1 s, memory 6.3 s\n"
                  "multi-core, fastmem, Unsafe: integer 6.0 s, float 16.7 s, memory 6.4 s\n", f);
            fclose(f);
        }
        ps4_status_set_stage("Benchmark suite finished - results on the right. Press any button for the launcher.");
        DrawFrame(2);
        Shot("10b-benchmarks-finished");
        ps4_status_watch_file("", "");
        g_watch_count = 0;
        ps4_status_push("install: Sample Adventure [0100000000ABC800][v65536][Update].nsp: 397 MB");
        ps4_status_set_stage("Installing Sample Adventure [0100000000ABC800][v65536][Update].nsp (1/2): 64%");
        DrawFrame(3);
        Shot("10c-installing");
        g_crashed = true;
        DrawFrame(4);
        Shot("10d-crashed");
        g_crashed = false;
    }

    // 0.7.0 (agent B): the updater's dialogs over the launcher (updater.cpp).
    ps4_launcher_show(true);
    ps4_launcher_set_state(0, 2, 0);
    ps4_launcher_dialog("Omni-Station 1.0.1 is available",
                        "What's new:\n- Faster shader loading\n- Fixed a crash when a second controller is switched off "
                        "while a game loads its first area\n- Pico Park: no more freezes\n\nInstall now?",
                        "Install", "Later");
    Settle();
    Shot("30-update-available");
    ps4_launcher_dialog("Check for updates", "This is not released yet, you might be a beta tester then!", "OK", nullptr);
    Settle();
    Shot("30b-update-not-released");
    ps4_launcher_dialog("Installing Omni-Station 1.0.1", "Downloading... 27 of 61 MB", nullptr, "Cancel");
    Settle();
    Shot("30c-update-downloading");
    ps4_launcher_dialog("Thank you for testing!",
                        "This beta has ended - get Omni-Station 1.0.0 from github.com/OlusenBg/Omni-Station\n\nYou can "
                        "keep using this version: it still works and nothing has been deleted.",
                        "Continue", nullptr);
    Settle();
    Shot("30d-beta-ended");
    ps4_launcher_dialog(nullptr, nullptr, nullptr, nullptr);

    // 0.8.2 (agent J): every other screen too - no controller, the error and setup pages (error_page.inc),
    // the tester review and the save messages (tester_screen.inc).
    ps4_launcher_set_info(1, false);
    ps4_launcher_set_state(0, 2, 0);
    Settle();
    Shot("31-games-no-controller");
    ps4_launcher_set_info(1, true);
    {
        Ps4Page page;
        page.icon = kPageIconError;
        page.heading = "SOMETHING WENT WRONG";
        page.title = "The game stopped";
        page.body = "Omni-Station hit an error in Sample Adventure and had to stop the game.\nYour saves are safe: the "
                    "game wasn't saving when it stopped. Progress since your last save is lost.";
        page.detail = "The crash report is in /data/switch-emu/logs/crash.log, the log of that run in "
                      "logs/boot-trace.prev.log.\nPlease include both when you report this.";
        page.cross = "Back to the launcher";
        ps4_status_set_page(&page);
        Settle();
        Shot("40-page-crash");
        page.heading = "COULDN'T START THE GAME";
        page.title = "This game file couldn't be read";
        page.body = "This game file couldn't be read. It may be damaged or incomplete - copy it again.\nCopy it to "
                    "/data/switch-emu/games/ again and wait until the copy has fully finished, then start it from the library.";
        page.detail = "File: Sample Adventure.nsp  -  Error 4 (damaged)\nIf every game shows this, check your keys in "
                      "Settings > System > Setup check.";
        ps4_status_set_page(&page);
        Settle();
        Shot("40b-page-load-error");
        Ps4Page setup;
        setup.icon = kPageIconSetup;
        setup.heading = "SETUP CHECK";
        setup.title = "A few things are missing";
        setup.body = "Omni-Station needs a few files from your own Switch. Copy them to the PS4 over FTP into the "
                     "folders below, then start Omni-Station again.";
        setup.items = 4;
        const char* labels[] = {"prod.keys: found", "title.keys: missing (some games need it)", "Firmware: missing",
                                "Games: 30 found"};
        const char* texts[] = {"The keys from your own Switch. Put prod.keys in /data/switch-emu/keys/",
                               "From your own Switch too, next to prod.keys in /data/switch-emu/keys/",
                               "Your Switch's firmware: its .nca files, loose, in /data/switch-emu/nand/system/Contents/registered/",
                               "Your own games as .nsp or .xci files in /data/switch-emu/games/"};
        const bool ok[] = {true, false, false, true};
        for (int i = 0; i < 4; i++)
            setup.item_label[i] = labels[i], setup.item_text[i] = texts[i], setup.item_ok[i] = ok[i];
        setup.detail = "Games will call you Olu (Settings > System > Username).\n/data/switch-emu/README.txt explains every folder.";
        setup.cross = "Continue";
        ps4_status_set_page(&setup);
        Settle();
        Shot("40c-page-setup");
        ps4_status_set_page(nullptr);
        // The frozen-game page, as drawn into a game's picture.
        Ps4Page frozen;
        frozen.icon = kPageIconFrozen;
        frozen.heading = "NOT RESPONDING";
        frozen.title = "The game seems frozen";
        frozen.body = "Sample Adventure hasn't shown a new picture for 20 seconds. It may still be loading, or it may "
                      "be stuck.\nIf you go back to the launcher, progress since your last save is lost.";
        frozen.detail = "What every thread was doing is in /data/switch-emu/logs/hang.log.";
        frozen.cross = "Back to the launcher";
        frozen.circle = "Keep waiting";
        std::vector<uint32_t> page_fb(size_t(kWidth) * kHeight);
        ps4_status_draw_page(page_fb.data(), kWidth, &frozen);
        memcpy(g_frame, page_fb.data(), kFrameBytes);
        Shot("40d-page-frozen");
    }
    {
        Ps4ReviewView v{};
        v.page = kReviewStars;
        v.title = "Sample Platformer";
        v.icon = smb.data();
        v.detail = "Played for 12 min - today 1:20 pm";
        v.stars = 3;
        v.comment = "";
        v.heading = v.text = v.cross = v.circle = v.arrows = "";
        ps4_review_show(&v);
        Settle();
        Shot("41-review-stars");
        v.page = kReviewConfirm;
        v.stars = 2;
        v.comment = "Sound crackles in the second world and the frame rate drops when many enemies are on screen.";
        ps4_review_show(&v);
        Settle();
        Shot("41b-review-confirm");
        v.page = kReviewStars;
        v.crashed = true;
        v.stars = 0;
        v.comment = "";
        ps4_review_show(&v);
        Settle();
        Shot("41c-review-crashed");
        v.page = kReviewMessage;
        v.crashed = false;
        v.heading = "Back up your saves to USB?";
        v.text = "A USB drive is connected. Copy all save data to it now?\nNothing on the PS4 is changed.";
        v.cross = "Back up";
        v.circle = "Not now";
        ps4_review_show(&v);
        Settle();
        Shot("41d-review-message");
        v.heading = "Copying saves...";
        v.text = "12 of 31 files";
        v.cross = v.circle = "";
        ps4_review_show(&v);
        Settle();
        Shot("41e-review-working");
        ps4_review_show(nullptr);
    }
}
