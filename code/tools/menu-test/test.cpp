// Runs the PS4 launcher's menu logic (externals/ps4sup/ps4_menu.cpp) on a desktop computer: PS4 calls are
// stubbed, /data/... paths are redirected into a temporary folder, and the controller replays a
// script of button presses. Checks the files the menu leaves for Eden.
//   tools/menu-test/run.sh
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include <algorithm>
#include <string>
#include <vector>
#include <atomic>
#include <cmath>
#include <thread>

static std::string g_root; // stands in for "/"
static std::string Map(const char* p) {
    // (1.1.0 agent AF: /app0/ too, so a test can put a version.txt there; none by default)
    return (p && (strncmp(p, "/data/", 6) == 0 || strncmp(p, "/app0/", 6) == 0)) ? g_root + p : std::string(p ? p : "");
}
static FILE* t_fopen(const char* p, const char* m) { return fopen(Map(p).c_str(), m); }
static DIR* t_opendir(const char* p) { return opendir(Map(p).c_str()); }
static int t_stat(const char* p, struct stat* st) { return stat(Map(p).c_str(), st); }
static int t_mkdir(const char* p, mode_t m) { return mkdir(Map(p).c_str(), m); }
static int t_remove(const char* p) { return remove(Map(p).c_str()); }
static int t_rename(const char* a, const char* b) { return rename(Map(a).c_str(), Map(b).c_str()); }
#define fopen t_fopen
#define opendir t_opendir
#define stat(p, s) t_stat(p, s)
#define mkdir t_mkdir
#define remove t_remove
#define rename t_rename
#define usleep(x) ((void)0)
#define sleep(x) ((void)0)
// The menu's clock, with a hand to move it on (the screensaver's idle minutes).
static double g_clock_offset = 0;
static int t_clock_gettime(clockid_t id, timespec* ts) {
    const int r = clock_gettime(id, ts);
    ts->tv_sec += time_t(g_clock_offset);
    return r;
}
#define clock_gettime t_clock_gettime

// Controller script: one entry per poll.
static std::vector<uint32_t> g_script;
static size_t g_step = 0;
static bool g_exec = false;
// Remote testing: the pad reads nothing (and waits) once the script is used up; cmd.txt is written
// at the first such read (the launcher is up by then).
static bool g_remote_wait = false;
static std::string g_remote_cmd;
static int g_remote_polls = 0;
static int g_lightbar_sets = 0, g_lightbar_resets = 0, g_vibration_stops = 0, g_pad_opens = 0, g_pad_closes = 0;
extern "C" {
void ps4_status_set_menu(const char* const*, int) {}
void ps4_status_set_stage(const char*) {}
void ps4_status_watch_file(const char*, const char*) {}
int ps4_status_copy_watch(char* out, int size) { if (size) out[0] = 0; return 0; }
void ps4_boot_trace(const char* s) { printf("    trace: %s\n", s); }
int32_t sceUserServiceGetInitialUser(int32_t* user) { *user = 1; return 0; }
int32_t scePadInit() { return 0; }
int32_t scePadOpen(int32_t, int32_t, int32_t, const void*) { g_pad_opens++; return 7; }
int32_t scePadClose(int32_t) { g_pad_closes++; return 0; }
int32_t scePadReadState(int32_t, void* data) {
    if (g_step >= g_script.size() && g_remote_wait) {
        // Remote testing: nothing pressed while the script runner drives the launcher.
        if (!g_remote_cmd.empty()) {
            if (FILE* f = ::fopen((g_root + "/data/switch-emu/remote/cmd.txt").c_str(), "w")) {
                fputs(g_remote_cmd.c_str(), f);
                ::fclose(f);
            }
            g_remote_cmd.clear();
        }
        if (++g_remote_polls > 3000) { // ~30 s
            printf("FAIL: the remote script never started the game\n");
            exit(1);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        memset(data, 0, 8);
        static_cast<uint8_t*>(data)[4] = static_cast<uint8_t*>(data)[5] = 128;
        static_cast<uint8_t*>(data)[6] = static_cast<uint8_t*>(data)[7] = 128;
        return 0;
    }
    if (g_step >= g_script.size()) {
        printf("FAIL: controller script ran out (menu still waiting)\n");
        exit(1);
    }
    // Script values with the top bit set are a left-stick position (x << 8 | y), no buttons;
    // kWait6Min moves the clock on six minutes (nothing pressed).
    const uint32_t v = g_script[g_step++];
    if (v == 0x40000000u) {
        g_clock_offset += 360;
        memset(data, 0, 8);
        static_cast<uint8_t*>(data)[4] = static_cast<uint8_t*>(data)[5] = 128;
        static_cast<uint8_t*>(data)[6] = static_cast<uint8_t*>(data)[7] = 128;
        return 0;
    }
    auto* bytes = static_cast<uint8_t*>(data);
    *static_cast<uint32_t*>(data) = (v & 0x80000000u) ? 0 : v;
    bytes[4] = (v & 0x80000000u) ? uint8_t(v >> 8) : 128;
    bytes[5] = (v & 0x80000000u) ? uint8_t(v) : 128;
    return 0;
}
static std::vector<std::string> g_exec_paths; // every LoadExec's target
static int g_exec_rc = 0;                     // what LoadExec returns (0: accepted)
int sceSystemServiceLoadExec(const char* path, char* const*) {
    g_exec = true;
    g_exec_paths.push_back(path ? path : "");
    return g_exec_rc;
}
// One signed-in user (1) with a pad; light bar and motor calls counted.
int32_t scePadGetHandle(int32_t, uint32_t, uint32_t) { return 7; }
int32_t scePadSetVibration(int32_t, const void* p) {
    const auto* v = static_cast<const uint8_t*>(p);
    g_vibration_stops += v[0] == 0 && v[1] == 0;
    return 0;
}
int32_t scePadSetLightBar(int32_t, const void*) { g_lightbar_sets++; return 0; }
int32_t scePadResetLightBar(int32_t) { g_lightbar_resets++; return 0; }
int32_t sceUserServiceGetLoginUserIdList(void* list) {
    auto* users = static_cast<int32_t*>(list);
    users[0] = 1, users[1] = users[2] = users[3] = -1;
    return 0;
}
int32_t sceUserServiceGetUserName(int32_t, char* name, size_t size) { snprintf(name, size, "Tester"); return 0; }
int32_t sceAudioOutInit() { return 0; }
int32_t sceAudioOutOpen(int32_t, int32_t, int32_t, uint32_t, uint32_t, uint32_t) { return 5; }
int32_t sceAudioOutOutput(int32_t, const void*) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); return 0; }
int32_t sceAudioOutClose(int32_t) { return 0; }
unsigned char* stbi_load(const char*, int*, int*, int*, int) { return nullptr; }
// Remote testing: the launcher's picture (a gradient) and a stand-in PNG writer (the header only).
static int g_captures = 0;
bool ps4_status_capture(uint8_t* rgb, int w, int h, int) {
    for (int i = 0; i < w * h * 3; i++)
        rgb[i] = uint8_t(i);
    g_captures++;
    return true;
}
int stbi_write_png_to_func(void (*func)(void*, void*, int), void* ctx, int, int, int, const void*, int) {
    char sig[8] = {char(0x89), 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    func(ctx, sig, 8);
    return 1;
}
unsigned char* stbi_load_from_memory(const unsigned char*, int, int*, int*, int*, int) { return nullptr; }
void stbi_image_free(void*) {}
// Launcher drawing: record what's shown.
#include "../../eden/externals/ps4sup/ps4_launcher.h"
static std::vector<std::string> g_setting_labels, g_setting_values;
static std::string g_scope;
static int g_tab, g_game, g_row;
void ps4_launcher_set_games(const Ps4LauncherGame*, int) {}
void ps4_launcher_set_settings(const Ps4LauncherSetting* s, int n) {
    g_setting_labels.clear();
    g_setting_values.clear();
    for (int i = 0; i < n; i++) {
        g_setting_labels.push_back(s[i].label);
        g_setting_values.push_back(s[i].value);
    }
}
void ps4_launcher_set_state(int tab, int game, int row) { g_tab = tab; g_game = game; g_row = row; }
static bool g_rows_focus = false, g_saver = false, g_saver_seen = false;
void ps4_launcher_set_settings_focus(bool rows) { g_rows_focus = rows; }
void ps4_launcher_set_info(int, bool) {}
int g_layout = -1;
void ps4_launcher_set_layout(int layout) { g_layout = layout; }
int g_ui = -1; // (0.8.2 agent J) the interface shown: 1 New, 0 Old
void ps4_launcher_set_ui(int on) { g_ui = on; }
static std::vector<Ps4LauncherPad> g_pads_shown;
void ps4_launcher_set_pads(const Ps4LauncherPad* p, int n) { g_pads_shown.assign(p, p + n); }
void ps4_launcher_screensaver(bool on) { g_saver = on; g_saver_seen |= on; }
void ps4_launcher_show(bool) {}
void ps4_launcher_launch() {}
void ps4_launcher_set_loading(const char*, const uint32_t*) {}
void ps4_launcher_set_scope(const char* t, bool) { g_scope = t ? t : "All games"; }
void ps4_launcher_toast(const char* t) { printf("    toast: %s\n", t); }
// 0.9.0 (agent AC): the console (stub.cpp on the PS4): a PS4 Pro with Boost Mode off, so the
// launcher's Boost hint and the About row show here.
bool ps4_is_pro_console() { return true; }
bool ps4_is_pro_mode() { return false; }
bool ps4_is_boost_mode() { return false; }
void ps4_sound_open() {}
void ps4_sound_play(int) {}
void ps4_sound_close() {}
}

#include "../../eden/externals/ps4sup/ps4_menu.cpp"
#include "../../eden/externals/ps4sup/ps4_remote.cpp"
#include "../../eden/externals/ps4sup/ps4_dev.cpp"
// 0.7.0 (agent C): error pages and the setup guide (drawing stubbed: the page shown is recorded).
#include "../../eden/externals/ps4sup/error_screen.h"
static std::string g_page_title; // "" while no page shows
static std::vector<std::string> g_pages_shown;
extern "C" void ps4_status_set_page(const Ps4Page* p) {
    g_page_title = p && p->title ? p->title : "";
    if (p)
        g_pages_shown.push_back(g_page_title);
}
extern "C" bool ps4_status_draw_page(uint32_t*, int, const Ps4Page*) { return false; }
#define open(p, ...) ::open(Map(p).c_str(), __VA_ARGS__) // (the crash note: system calls)
#include "../../eden/externals/ps4sup/error_screen.cpp"
#undef open
// 0.8.0 (agent H): failed-load page, unreadable library files, finding the USB drive.
#include "../../eden/externals/ps4sup/load_error.cpp"
#include "../../eden/externals/ps4sup/usb_drive.cpp"
// 0.7.0 (agent A): tester mode and save backups (the review screen recorded, not drawn).
#include "../../eden/externals/ps4sup/tester_mode.h"
static int g_review_page = -1; // -1: hidden
static int g_review_stars = -1;
static bool g_review_crashed = false;
static int g_review_confirm_stars = -1;
extern "C" void ps4_review_show(const Ps4ReviewView* v) {
    g_review_page = v ? v->page : -1;
    g_review_stars = v ? v->stars : -1;
    g_review_crashed |= v && v->crashed; // (sticky: seen while it showed)
    if (v && v->page == kReviewConfirm)
        g_review_confirm_stars = v->stars;
}
#include "../../eden/externals/ps4sup/tester_mode.cpp"
// 0.7.0 (agent B): the updater (file:// URLs stand in for the network; the dialog is recorded).
static std::string g_dlg_title, g_dlg_body, g_dlg_confirm;
extern "C" void ps4_launcher_dialog(const char* t, const char* b, const char* c, const char*) {
    g_dlg_title = t ? t : "", g_dlg_body = b ? b : "", g_dlg_confirm = c ? c : "";
    if (t)
        printf("    dialog: %s | %s\n", t, b ? b : "");
}
#include "../../eden/externals/ps4sup/update_crypto.cpp"
#include "../../eden/externals/ps4sup/updater.cpp"
// 0.8.0 (agent F): editions, Dev mode, tester ID, beta expiry.
#include "../../eden/externals/ps4sup/edition.cpp"
// 0.8.0 (agent G): Username (the emulator's profile stands in as a string).
static std::string g_profile_name = "Eden";
static bool g_profile_set_fails = false;
extern "C" bool ps4_profile_get_name(char* name, int size) { snprintf(name, size_t(size), "%s", g_profile_name.c_str()); return true; }
extern "C" bool ps4_profile_set_name(const char* name) {
    if (g_profile_set_fails)
        return false;
    g_profile_name = name;
    return true;
}
#include "../../eden/externals/ps4sup/ps4_username.cpp"
// 0.9.0 (agent Y): languages (no language files here: English only) and the first-boot setup (recorded).
#include "../../eden/externals/ps4sup/ps4_text.cpp"
static std::vector<int> g_firstboot_steps; // each step shown, in order (-1: hidden)
extern "C" void ps4_firstboot_show(const Ps4FirstBootView* v) {
    const int step = v ? v->step : -1;
    if (g_firstboot_steps.empty() || g_firstboot_steps.back() != step)
        g_firstboot_steps.push_back(step);
}
#include "../../eden/externals/ps4sup/first_boot.cpp"
// 1.1.0 (agent BC): diagnosis reports (run on this thread; a file:// test URL stands in for the relay).
#include "../../eden/externals/ps4sup/diagnosis.cpp"
#undef stat

enum : uint32_t { Up = 0x10, Right = 0x20, Down = 0x40, Left = 0x80, L1 = 0x400, R1 = 0x800, Tri = 0x1000,
                  Cir = 0x2000, X = 0x4000, Sq = 0x8000 };

// Each press is followed by a release poll.
static void Script(std::initializer_list<uint32_t> presses) {
    g_script.clear();
    g_step = 0;
    g_script.push_back(0); // first poll: nothing held
    for (uint32_t b : presses) {
        g_script.push_back(b);
        g_script.push_back(0);
    }
}

static bool Exists(const std::string& p) {
    struct stat st;
    return ::stat((g_root + p).c_str(), &st) == 0;
}
static std::string Read(const std::string& p) {
    std::string out;
    if (FILE* f = ::fopen((g_root + p).c_str(), "r")) {
        char buf[512];
        while (fgets(buf, sizeof(buf), f))
            out += buf;
        ::fclose(f);
    }
    return out;
}
static int g_failures = 0;
static void Check(bool ok, const char* what) {
    printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    g_failures += !ok;
}
static void Played(const std::string& file, long when) {
    ::mkdir((g_root + "/data/switch-emu/titles").c_str(), 0777);
    if (FILE* f = ::fopen((g_root + "/data/switch-emu/titles/" + file + ".last").c_str(), "w")) {
        fprintf(f, "%ld\n", when);
        ::fclose(f);
    }
}
static void Chosen(const std::string& file) {
    if (FILE* f = ::fopen((g_root + "/data/switch-emu/game.txt").c_str(), "w")) {
        fprintf(f, "%s\n", file.c_str());
        ::fclose(f);
    }
}
static void Touch(const std::string& p) {
    if (FILE* f = ::fopen((g_root + p).c_str(), "w"))
        ::fclose(f);
}

int main() {
    char tmpl[] = "/tmp/eden-menu-test-XXXXXX";
    g_root = mkdtemp(tmpl);
    for (const char* d : {"/data", "/data/switch-emu", "/data/switch-emu/games", "/data/switch-emu/install"})
        ::mkdir((g_root + d).c_str(), 0777);
    Touch("/data/switch-emu/games/Sample Platformer [0100000000010000][v0][Base].nsp");
    Touch("/data/switch-emu/games/Puzzle Party.nsp");
    Touch("/data/switch-emu/games/gpu-test.nro");
    Touch("/data/switch-emu/tester-mode-off"); // (tester mode's own tests at the end turn it on)
    Touch("/data/switch-emu/setup-guide-off"); // (0.7.0: the guide has its own test at the end)
    Touch("/data/switch-emu/first-boot-done"); // (0.9.0: the first-boot setup has its own test at the end)
    if (FILE* f = ::fopen((g_root + "/data/switch-emu/diagnosis.txt").c_str(), "w")) { // (1.1.0 agent BC: own test at the end)
        fputs("consent no\n", f);
        ::fclose(f);
    }
    // 1.1.0 (agent AF): a fixed date inside the beta, so the tests don't depend on the computer's
    // clock (after 2026-12-24 the "beta has ended" message took a press and the scripts ran out).
    if (FILE* f = ::fopen((g_root + "/data/switch-emu/expiry-test-date").c_str(), "w")) {
        fputs("2026-12-01\n", f);
        ::fclose(f);
    }

    printf("1. Start the first game (names sorted: Puzzle Party, Sample Platformer, gpu-test)\n");
    Script({X});
    ps4_menu_run();
    Check(ps4_menu_game_path() == std::string("/data/switch-emu/games/Puzzle Party.nsp"), "starts Puzzle Party");
    Check(Exists("/data/switch-emu/titles/Puzzle Party.nsp.last"), "marks it played");
    Check(!Exists("/data/switch-emu/handheld"), "docked by default");
    Check(Exists("/data/switch-emu/async-shaders"), "async shaders on by default (0.1.8)");
    Check(Read("/data/switch-emu/options.txt").find("options_version=2") != std::string::npos, "new options.txt: version 2");

    printf("2. Sample Platformer: own settings Handheld + 0.75x, then start it\n");
    // Recently played first: Puzzle Party is now first; Right -> Sample Platformer. Square opens its
    // settings (category list on Graphics), Cross goes into the rows (Renderer), Down, Cross:
    // Handheld; Down, Cross: 0.75x; Circle, Circle: back to the games; Cross starts it.
    Script({Right, Sq, X, Down, X, Down, X, Cir, Cir, X});
    ps4_menu_run();
    Check(ps4_menu_game_path() == std::string("/data/switch-emu/games/Sample Platformer [0100000000010000][v0][Base].nsp"),
          "starts Sample Platformer");
    const std::string opts = Read("/data/switch-emu/titles/Sample Platformer [0100000000010000][v0][Base].nsp.opts");
    Check(opts.find("handheld=1") != std::string::npos, "its .opts has handheld=1");
    Check(opts.find("resolution=1") != std::string::npos, "its .opts has resolution=1 (0.75x)");
    Check(Exists("/data/switch-emu/handheld") && Exists("/data/switch-emu/res-075"), "this run: handheld, 0.75x");
    Check(Read("/data/switch-emu/options.txt").find("handheld=1") == std::string::npos, "all-games settings untouched");

    printf("3. Puzzle Party again: follows the all-games settings\n");
    const std::string smb = "Sample Platformer [0100000000010000][v0][Base].nsp";
    Played(smb, 2000);
    Played("Puzzle Party.nsp", 1000);
    Chosen(smb); // order: Sample Platformer, Puzzle Party, gpu-test; selection on Sample Platformer
    Script({Right, X});
    ps4_menu_run();
    Check(ps4_menu_game_path() == std::string("/data/switch-emu/games/Puzzle Party.nsp"), "starts Puzzle Party");
    Check(!Exists("/data/switch-emu/handheld") && !Exists("/data/switch-emu/res-075"), "this run: docked, 1x");

    printf("4. All-games settings: GPU accuracy High (R1 R1, Cross, Down x3, Cross), start the first game\n");
    Played("Puzzle Party.nsp", 3000);
    Chosen("Puzzle Party.nsp"); // order: Puzzle Party, Sample Platformer, gpu-test
    Script({R1, R1, X, Down, Down, Down, X, L1, L1, X});
    ps4_menu_run();
    Check(Read("/data/switch-emu/options.txt").find("gpu_high=1") != std::string::npos, "options.txt has gpu_high=1");
    Check(Exists("/data/switch-emu/gpu-high"), "this run: GPU accuracy High");

    printf("4b. (1.1.0 agent BG) Settings > Graphics > Smooth frames (R1 R1, Cross, Down x4, Cross): On, then Off\n");
    {
        Played("Puzzle Party.nsp", 3500);
        Chosen("Puzzle Party.nsp");
        Script({R1, R1, X, Down, Down, Down, Down, X, L1, L1, X});
        ps4_menu_run();
        const auto value_of = [](const char* label) {
            for (size_t i = 0; i < g_setting_labels.size(); i++)
                if (g_setting_labels[i] == label)
                    return g_setting_values[i];
            return std::string("(no row)");
        };
        Check(g_setting_labels.size() > 4 && g_setting_labels[4] == "Smooth frames", "the 5th Graphics row is Smooth frames");
        Check(value_of("Smooth frames") == "On", "Smooth frames shows On");
        Check(Read("/data/switch-emu/options.txt").find("smooth_frames=1") != std::string::npos, "options.txt: smooth_frames=1");
        Check(Exists("/data/switch-emu/smooth-frames"), "this run: the smooth-frames flag file");
        // Tuning written into the flag file by hand survives the next start with the setting on.
        if (FILE* f = ::fopen((g_root + "/data/switch-emu/smooth-frames").c_str(), "w")) {
            fputs("25 58 1.25 3.0\n", f);
            ::fclose(f);
        }
        Played("Puzzle Party.nsp", 3600);
        Chosen("Puzzle Party.nsp");
        Script({L1, L1, X});
        ps4_menu_run();
        Check(Read("/data/switch-emu/smooth-frames") == "25 58 1.25 3.0\n", "the flag file's tuning is kept");
        Played("Puzzle Party.nsp", 3700);
        Chosen("Puzzle Party.nsp");
        Script({R1, R1, X, Down, Down, Down, Down, X, L1, L1, X});
        ps4_menu_run();
        Check(value_of("Smooth frames") == "Off", "Smooth frames shows Off again");
        Check(Read("/data/switch-emu/options.txt").find("smooth_frames=0") != std::string::npos, "options.txt: smooth_frames=0");
        Check(!Exists("/data/switch-emu/smooth-frames"), "this run: no smooth-frames flag file");
        // The dev/remote tests' switch smooth-frames-test is never written or deleted by the launcher.
        if (FILE* f = ::fopen((g_root + "/data/switch-emu/smooth-frames-test").c_str(), "w"))
            ::fclose(f);
        Played("Puzzle Party.nsp", 3800);
        Chosen("Puzzle Party.nsp");
        Script({L1, L1, X});
        ps4_menu_run();
        Check(Exists("/data/switch-emu/smooth-frames-test") && !Exists("/data/switch-emu/smooth-frames"),
              "smooth-frames-test survives a launch with Smooth frames Off");
        ::remove((g_root + "/data/switch-emu/smooth-frames-test").c_str());
    }

    printf("5. Sample Platformer: Use the settings for all games\n");
    Played("Puzzle Party.nsp", 4000);
    Chosen("Puzzle Party.nsp"); // order: Puzzle Party, Sample Platformer, gpu-test
    // Square on Sample Platformer, Down x5 (Performance, Controls, Overlay & debug, Tools, This game),
    // Cross (into its row), Cross (reset), Circle x2 (back to the games), Cross (start).
    {
        // Give it its own settings first (as test 2 left them, then reset by test 5 before).
        Script({Right, Sq, X, Down, X, Cir, Cir, X});
        ps4_menu_run();
        Check(Exists("/data/switch-emu/titles/" + smb + ".opts"), "(own settings again)");
        Played("Puzzle Party.nsp", 5000);
        Played(smb, 2500); // (it was just started: put it back behind Puzzle Party)
        Chosen("Puzzle Party.nsp");
    }
    Script({Right, Sq, Down, Down, Down, Down, Down, X, X, Cir, Cir, X});
    ps4_menu_run();
    Check(!Exists("/data/switch-emu/titles/" + smb + ".opts"), "its .opts removed");
    Check(ps4_menu_game_path() == "/data/switch-emu/games/" + smb, "starts Sample Platformer");
    Check(!Exists("/data/switch-emu/handheld") && Exists("/data/switch-emu/gpu-high"), "this run: all-games settings");

    printf("6. Back up saves with a save present\n");
    for (const char* d : {"/data/switch-emu/nand", "/data/switch-emu/nand/user", "/data/switch-emu/nand/user/save",
                          "/data/switch-emu/nand/user/save/0000000000000000"})
        ::mkdir((g_root + d).c_str(), 0777);
    Touch("/data/switch-emu/nand/user/save/0000000000000000/save.bin");
    // R1 R1 (Settings), Down x5 (to Tools), Cross (Install), Down (Back up saves), Cross, L1 L1, Cross.
    Script({R1, R1, Down, Down, Down, Down, Down, X, Down, X, L1, L1, X});
    ps4_menu_run();
    bool backed_up = false;
    if (DIR* d = ::opendir((g_root + "/data/switch-emu/save-backups").c_str())) {
        while (dirent* e = readdir(d))
            if (e->d_name[0] != '.')
                backed_up |= Exists(std::string("/data/switch-emu/save-backups/") + e->d_name + "/0000000000000000/save.bin");
        closedir(d);
    }
    Check(backed_up, "save.bin copied into save-backups/<date>/");

    printf("7. Install updates: Triangle with a file waiting\n");
    Touch("/data/switch-emu/install/update.nsp");
    Script({Tri});
    ps4_menu_run();
    Check(Exists("/data/switch-emu/install-now"), "install-now requested");

    printf("8. Home menu Restart game: straight back into the same game\n");
    remove("/data/switch-emu/install-now");
    Chosen(smb);
    Touch("/data/switch-emu/autostart");
    Script({}); // the controller must not be read
    g_script.clear();
    ps4_menu_run();
    Check(ps4_menu_game_path() == "/data/switch-emu/games/" + smb, "restarts Sample Platformer");
    Check(!Exists("/data/switch-emu/autostart"), "autostart consumed");

    printf("9. Homebrew titles and icons straight from the .nro files in out/\n");
    for (const char* nro : {"gfx-test.nro", "gpu-test.nro", "pad-test.nro", "audio-test.nro", "test.nro"}) {
        const std::string src = std::string(OUT_DIR) + "/" + nro;
        const std::string dst = g_root + "/data/switch-emu/games/" + nro;
        FILE* in = ::fopen(src.c_str(), "rb");
        if (!in)
            continue;
        FILE* out = ::fopen(dst.c_str(), "wb");
        char buf[65536];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), in)) > 0)
            fwrite(buf, 1, n, out);
        ::fclose(in);
        ::fclose(out);
        NroAssets assets;
        const bool ok = ReadNroAssets(nro, assets);
        printf("    %-16s title \"%s\", icon %zu bytes\n", nro, assets.title.c_str(), assets.icon_jpeg.size());
        Check(ok && !assets.title.empty(), "title read (icon optional: our test programs have none)");
    }

    printf("10. Shelf layout: switch it on in Settings > Launcher, then start the 2nd game\n");
    // R1 R1, Down x4 (Launcher), Cross (Games layout), Cross (Shelf), Circle x2 (games), Right, Cross.
    Script({R1, R1, Down, Down, Down, Down, X, X, Cir, Cir, Right, X});
    ps4_menu_run();
    Check(Read("/data/switch-emu/launcher.txt").rfind("layout 1\n", 0) == 0, "launcher.txt: layout 1"); // then sort, saver
    Check(g_layout == kLayoutShelf, "shelf layout shown");
    Check(g_game == 1, "Right then Cross starts the second game");
    {
        // An old launcher.txt with the list layout (2, now gone) opens the grid.
        if (FILE* f = ::fopen((g_root + "/data/switch-emu/launcher.txt").c_str(), "w")) {
            fputs("layout 2\nsort 0\n", f);
            ::fclose(f);
        }
        Check(ReadLauncherPrefs().layout == kLayoutGrid && ReadLauncherPrefs().saver == 5,
              "old 'layout 2' (list) reads as the grid; screensaver defaults to 5 min");
    }

    printf("10b. Interface (0.8.2 agent J): New by default; Settings > Launcher > Interface switches both ways\n");
    {
        SaveLauncherPrefs(LauncherPrefs{});
        Check(ReadLauncherPrefs().ui == 1, "default: New");
        // R1 R1, Down x4 (Launcher), Cross (rows), Down x3 (Interface, after Games layout, Sort, Screensaver),
        // Cross (-> Old), then Circle x2 and Cross starts the first game.
        Script({R1, R1, Down, Down, Down, Down, X, Down, Down, Down, X, Cir, Cir, X});
        ps4_menu_run();
        const std::string txt = Read("/data/switch-emu/launcher.txt");
        Check(txt.rfind("layout 0\n", 0) == 0 && txt.find("ui 0\n") != std::string::npos, "launcher.txt: ui 0 (layout first)");
        Check(g_ui == 0, "Old shown at once");
        // (1.1.0 agent BG: one more Graphics row, Smooth frames: the Launcher rows start at 17)
        Check(g_setting_labels.size() > 20 && g_setting_labels[17] == "Games layout" && g_setting_labels[20] == "Interface" &&
                  g_setting_values[20] == "Old",
              "the Interface row comes after Games layout, Sort games, Screensaver");
        // Right switches back (Left and Cross too: two choices).
        Script({R1, R1, Down, Down, Down, Down, X, Down, Down, Down, Right, Cir, Cir, X});
        ps4_menu_run();
        Check(ReadLauncherPrefs().ui == 1 && g_ui == 1, "Right: New again");
        if (FILE* f = ::fopen((g_root + "/data/switch-emu/launcher.txt").c_str(), "w")) {
            fputs("layout 0\nsort 0\nsaver 5\nremote 0\n", f); // a 0.8.0 launcher.txt (no ui line)
            ::fclose(f);
        }
        Check(ReadLauncherPrefs().ui == 1, "a launcher.txt from 0.8.0 (no ui line) reads as New");
        SaveLauncherPrefs(LauncherPrefs{});
    }

    printf("11. Left stick: moves like the D-pad (Right, back to centre, Right), then Cross\n");
    {
        constexpr uint32_t StickRight = 0x80000000u | (255u << 8) | 128u, StickCentre = 0x80000000u | (128u << 8) | 128u,
                           StickLeftFull = 0x80000000u | (0u << 8) | 128u;
        // Back on the grid layout; from the first game: stick right, centre, right -> third game.
        SaveLauncherPrefs(LauncherPrefs{});
        Script({StickRight, StickCentre, StickRight, StickCentre, StickLeftFull, StickCentre, X});
        ps4_menu_run();
        Check(g_game == 1, "stick: right, right, left (fully) -> second game");
    }

    printf("12. Debug mode (Settings > Overlay & debug): on, start a game; then off again\n");
    // R1 R1, Down x3 (Overlay & debug), Cross (Performance overlay), Down x3 (Debug mode), Cross,
    // L1 L1, Cross (start).
    Script({R1, R1, Down, Down, Down, X, Down, Down, Down, X, L1, L1, X});
    ps4_menu_run();
    Check(Read("/data/switch-emu/options.txt").find("debug_log=1") != std::string::npos, "options.txt has debug_log=1");
    Check(Exists("/data/switch-emu/verbose-log"), "this run: verbose-log switch file");
    Script({R1, R1, Down, Down, Down, X, Down, Down, Down, X, L1, L1, X});
    ps4_menu_run();
    Check(Read("/data/switch-emu/options.txt").find("debug_log=0") != std::string::npos, "options.txt has debug_log=0");
    Check(!Exists("/data/switch-emu/verbose-log"), "this run: verbose-log removed");

    printf("13. Switches: Left turns off, Right turns on, Left on an action row goes back\n");
    // R1 R1, Down (Performance), Cross (Multi-core), Left (off), Left again (stays off), Circle x2, Cross.
    Script({R1, R1, Down, X, Left, Left, Cir, Cir, X});
    ps4_menu_run();
    Check(Read("/data/switch-emu/options.txt").find("multicore=0") != std::string::npos && Exists("/data/switch-emu/singlecore"),
          "Left: multi-core off");
    Script({R1, R1, Down, X, Right, Right, Cir, Cir, X});
    ps4_menu_run();
    Check(Read("/data/switch-emu/options.txt").find("multicore=1") != std::string::npos && !Exists("/data/switch-emu/singlecore"),
          "Right: multi-core on");
    // Down x6 (System), Cross (Keys), Left (back to the list: a text row), Circle (games), Cross.
    Script({R1, R1, Down, Down, Down, Down, Down, Down, X, Left, Cir, X});
    ps4_menu_run();
    Check(g_tab == kLauncherGames && !g_rows_focus, "Left on a text row, then Circle: back on the games");
    {
        // 0.6.0: Settings > About (the author credit) after System.
        const auto at = [](const char* label) {
            for (size_t i = 0; i < g_setting_labels.size(); i++)
                if (g_setting_labels[i] == label)
                    return int(i);
            return -1;
        };
        const int about = at("Omni-Station"), ps4 = at("PS4");
        Check(about > ps4 && ps4 >= 0 && at("Author") == about + 1 && g_setting_values[size_t(about + 1)] == "Olusen_Bg" &&
                  at("License") == int(g_setting_labels.size()) - 3 && at("Fonts") == int(g_setting_labels.size()) - 2,
              "Settings > About: Omni-Station, Author Olusen_Bg ... License, Fonts (0.9.0), after System");
        // 0.9.0 (agent AC): on a PS4 Pro (stubbed above), Boost Mode last in About.
        Check(at("Boost Mode") == int(g_setting_labels.size()) - 1 &&
                  g_setting_values[g_setting_labels.size() - 1] == "Off",
              "Settings > About: Boost Mode (a PS4 Pro) last, Off");
    }

    printf("14. Settings navigation (the categories and their rows)\n");
    {
        const std::vector<std::string> cats = {"A", "A", "B", "C", "C"};
        int row = 0;
        bool rows = false;
        NavigateSettings(cats, row, rows, Down);
        Check(row == 2 && !rows, "list: Down -> next category's first row");
        NavigateSettings(cats, row, rows, Down);
        NavigateSettings(cats, row, rows, Down);
        Check(row == 3, "list: Down stops at the last category");
        NavigateSettings(cats, row, rows, Up);
        NavigateSettings(cats, row, rows, Up);
        Check(row == 0, "list: Up -> previous category's first row");
        NavigateSettings(cats, row, rows, Right);
        Check(rows && row == 0, "Right goes into the rows");
        NavigateSettings(cats, row, rows, Down);
        NavigateSettings(cats, row, rows, Down);
        Check(row == 1, "rows: Down stays within the category");
        NavigateSettings(cats, row, rows, Up);
        Check(row == 0, "rows: Up");
        NavigateSettings(cats, row, rows, Cir);
        Check(!rows && row == 0, "rows: Circle back to the list");
        Check(NavigateSettings(cats, row, rows, Cir), "list: Circle leaves the tab");
    }

    printf("15. Screensaver: on after 5 idle minutes; the button that closes it does nothing else\n");
    {
        constexpr uint32_t Wait6Min = 0x40000000u;
        Chosen("Puzzle Party.nsp");
        Played("Puzzle Party.nsp", 6000);
        g_saver_seen = false;
        // Wait (on), Cross (closes it only), Cross (starts the first game).
        Script({Wait6Min, X, X});
        ps4_menu_run();
        Check(g_saver_seen, "the screensaver came on");
        Check(!g_saver, "...and went off again");
        // Polls: nothing, the wait, release, Cross (closes it), release, Cross (starts) - a game
        // started by the first Cross would have stopped at the 4th.
        Check(g_step == 6, "the first Cross only closed it (the second started the game)");
        Check(ps4_menu_game_path() == std::string("/data/switch-emu/games/Puzzle Party.nsp"), "starts Puzzle Party");
        // Settings > Launcher > Screensaver: Left x2 (5 min -> 2 min -> Off), then waiting does nothing.
        Script({R1, R1, Down, Down, Down, Down, X, Down, Down, Left, Left, L1, L1, Wait6Min, X});
        g_saver_seen = false;
        ps4_menu_run();
        Check(Read("/data/switch-emu/launcher.txt").find("saver 0") != std::string::npos, "launcher.txt: saver 0 (off)");
        Check(!g_saver_seen, "off: no screensaver");
        {
            IdleTimer t;
            Check(!t.Update(0, false, 2) && !t.on, "idle timer: starts off");
            Check(!t.Update(119, false, 2) && !t.on, "...still off before 2 min");
            Check(!t.Update(121, false, 2) && t.on, "...on after 2 min");
            Check(t.Update(125, true, 2) && !t.on, "...input closes it and is swallowed");
            Check(!t.Update(126, true, 2) && !t.on, "...later input counts normally");
        }
        SaveLauncherPrefs(LauncherPrefs{});
    }

    printf("16. Controllers tab: light bars in the players' colours, put back when leaving\n");
    {
        g_lightbar_sets = g_lightbar_resets = g_vibration_stops = 0;
        g_pad_opens = g_pad_closes = 0;
        bool shown_on_tab = false;
        Script({R1, L1, X});
        ps4_menu_run();
        shown_on_tab = !g_pads_shown.empty() && g_pads_shown[0].player == 1 &&
                       std::string(g_pads_shown[0].name) == "Tester" && g_pads_shown[0].light == 0x2850FF;
        Check(shown_on_tab, "pad 1: Player 1, the user's name, blue");
        Check(g_lightbar_sets >= 1 && g_lightbar_resets >= 1, "light bar set on the tab, reset after");
        Check(g_vibration_stops >= 1, "motors stopped when leaving");
        Check(g_pad_opens >= 1 && g_pad_closes == g_pad_opens, "every pad opened is closed again");
    }

    printf("17. Remote testing: the command language\n");
    {
        using namespace ps4remote;
        Command c;
        std::string err;
        Check(ParseLine("", c, err) && c.op == kOpNone, "blank line: nothing");
        Check(ParseLine("   # a comment", c, err) && c.op == kOpNone, "comment: nothing");
        Check(ParseLine("id 42", c, err) && c.op == kOpId && c.text == "42", "id 42");
        Check(!ParseLine("id", c, err) && !err.empty(), "id without a value: error");
        Check(ParseLine("launch Sample Platformer [0100000000010000][v0][Base].nsp", c, err) && c.op == kOpLaunch &&
                  c.text == "Sample Platformer [0100000000010000][v0][Base].nsp",
              "launch: the whole file name, spaces and brackets kept");
        Check(!ParseLine("launch ../x.nsp", c, err), "launch: no folders");
        Check(!ParseLine("launch", c, err), "launch without a file: error");
        Check(ParseLine("wait 2.5", c, err) && c.op == kOpWait && c.seconds == 2.5, "wait 2.5");
        Check(!ParseLine("wait soon", c, err) && !ParseLine("wait -1", c, err) && !ParseLine("wait 1 2", c, err),
              "wait: a number 0..3600 only");
        Check(ParseLine("press A", c, err) && c.op == kOpPress && c.buttons == 1u && c.ms == 100, "press A: 100 ms");
        Check(ParseLine("PRESS zl+zr+dup 250", c, err) && c.buttons == ((1u << 8) | (1u << 9) | (1u << 13)) && c.ms == 250,
              "press ZL+ZR+DUP 250 (any case)");
        Check(ParseLine("press LSTICK+RSTICK+PLUS+MINUS+DDOWN+DLEFT+DRIGHT", c, err) &&
                  c.buttons == ((1u << 4) | (1u << 5) | (1u << 10) | (1u << 11) | (1u << 15) | (1u << 12) | (1u << 14)),
              "press: stick clicks, PLUS, MINUS, D-pad");
        Check(!ParseLine("press Q", c, err) && err.find("unknown button") != std::string::npos, "press Q: unknown button");
        Check(!ParseLine("press A+", c, err), "press A+: error");
        Check(!ParseLine("press A 0", c, err) && !ParseLine("press A 99999", c, err), "press: hold 1..60000 ms");
        Check(ParseLine("stick left -1 0.5 300", c, err) && c.op == kOpStick && c.stick == 0 && c.x == -1.0f &&
                  c.y == 0.5f && c.ms == 300,
              "stick left -1 0.5 300");
        Check(ParseLine("stick RIGHT 0 1 10", c, err) && c.stick == 1, "stick right");
        Check(!ParseLine("stick left 2 0 100", c, err) && !ParseLine("stick up 0 0 100", c, err) &&
                  !ParseLine("stick left 0 0", c, err),
              "stick: -1..1, left/right, time needed");
        Check(ParseLine("screenshot title-1", c, err) && c.op == kOpScreenshot && c.text == "title-1", "screenshot title-1");
        Check(!ParseLine("screenshot ../x", c, err) && !ParseLine("screenshot", c, err), "screenshot: plain names only");
        Check(ParseLine("flag tex-lod0 on", c, err) && c.op == kOpFlag && c.on && c.text == "tex-lod0", "flag tex-lod0 on");
        Check(ParseLine("flag tex-lod0 OFF", c, err) && !c.on, "flag ... off");
        Check(!ParseLine("flag tex-lod0", c, err) && !ParseLine("flag a/b on", c, err), "flag: name and on/off");
        Check(ParseLine("flagtext skip-features 12 34\\nxyz", c, err) && c.op == kOpFlagText &&
                  c.text == "skip-features" && c.body == "12 34\nxyz",
              "flagtext: the rest of the line, \\n a line break");
        Check(ParseLine("quit", c, err) && c.op == kOpQuit && ParseLine("restart", c, err) && c.op == kOpRestart,
              "quit, restart");
        Check(!ParseLine("quit now", c, err), "quit takes nothing after it");
        Check(!ParseLine("jump", c, err) && err.find("unknown command") != std::string::npos, "unknown command: error");
        const auto lines = SplitLines("\xEF\xBB\xBF# test\r\nid  abc\r\nwait 1\r\n");
        Check(lines.size() == 3 && ScriptId(lines) == "abc", "script: BOM and CRLF dropped, id found");
        Check(ScriptId(SplitLines("wait 1\npress A\n")).empty(), "script without an id: none");
        Check(DecideResume("boot", kRemoteBooting) == kResumeWaitBoot, "resume: game restarting -> wait for its picture");
        Check(DecideResume("boot", kRemoteLauncher) == kResumeFailBoot, "resume: launcher instead -> the game failed");
        Check(DecideResume("launcher", kRemoteLauncher) == kResumeContinue, "resume: quit -> carry on in the launcher");
        Check(DecideResume("game", kRemoteLauncher) == kResumeFailGame, "resume: line ran in a game -> it crashed");
        Check(DecideResume("none", kRemoteLauncher) == kResumeContinue, "resume: launcher line -> carry on");
        Check(MenuButtons(1u | (1u << 1) | (1u << 14)) == (0x4000u | 0x2000u | 0x0020u),
              "launcher: A = Cross, B = Circle, DRIGHT = Right");
        Check(ParseLine("ui cross", c, err) && c.op == kOpUi && c.buttons == 0x4000u && c.count == 1, "ui cross: once");
        Check(ParseLine("UI Down 4", c, err) && c.op == kOpUi && c.buttons == 0x0040u && c.count == 4, "ui down 4");
        Check(ParseLine("ui l1+r2", c, err) && c.buttons == (0x0400u | 0x0200u), "ui l1+r2: together");
        Check(ParseLine("ui options", c, err) && c.buttons == 0x0008u && ParseLine("ui square", c, err) &&
                  c.buttons == 0x8000u && ParseLine("ui triangle", c, err) && c.buttons == 0x1000u,
              "ui options, square, triangle");
        Check(!ParseLine("ui A", c, err) && err.find("unknown launcher button") != std::string::npos,
              "ui A: Switch names are for press");
        Check(!ParseLine("ui down 0", c, err) && !ParseLine("ui down 51", c, err) && !ParseLine("ui down 1.5", c, err) &&
                  !ParseLine("ui", c, err) && !ParseLine("ui down 2 3", c, err),
              "ui: a button and a count 1..50");
    }

    printf("17a. Async shaders: on by default; an old options.txt with async_shaders=0 is switched on once\n");
    {
        remove("/data/switch-emu/titles/Puzzle Party.nsp.opts");
        const std::string saved = Read("/data/switch-emu/options.txt");
        // options.txt as 0.1.7 wrote it: no options_version, async_shaders=0.
        if (FILE* f = ::fopen((g_root + "/data/switch-emu/options.txt").c_str(), "w")) {
            fputs("multicore=1\nfastmem=1\ncpu_unsafe=0\ngraphics=1\nprofile=0\nasync_shaders=0\nhandheld=0\n"
                  "resolution=0\ngpu_high=1\ncross_is_a=0\nspread_threads=0\noverlay=0\noverlay_corner=1\n"
                  "pin_threads=0\ndebug_log=0\n", f);
            ::fclose(f);
        }
        Chosen("Puzzle Party.nsp");
        Played("Puzzle Party.nsp", 7000);
        Script({X});
        ps4_menu_run();
        const std::string migrated = Read("/data/switch-emu/options.txt");
        Check(migrated.find("async_shaders=1") != std::string::npos &&
                  migrated.find("options_version=2") != std::string::npos,
              "options.txt: async_shaders=1, options_version=2");
        Check(Exists("/data/switch-emu/async-shaders"), "this run: async shaders on");
        // Off again by hand (R1 R1, Down (Performance), Cross, Down x3 (Async shaders), Left (off),
        // L1 L1, Cross): stays off from now on.
        Chosen("Puzzle Party.nsp");
        Played("Puzzle Party.nsp", 7100);
        Script({R1, R1, Down, X, Down, Down, Down, Left, L1, L1, X});
        ps4_menu_run();
        Check(Read("/data/switch-emu/options.txt").find("async_shaders=0") != std::string::npos &&
                  !Exists("/data/switch-emu/async-shaders"),
              "turned off: async_shaders=0, no switch file");
        Chosen("Puzzle Party.nsp");
        Played("Puzzle Party.nsp", 7200);
        Script({X});
        ps4_menu_run();
        Check(!Exists("/data/switch-emu/async-shaders"), "next start: still off (migrated only once)");
        (void)saved;
    }

    printf("17b. Settings > Tools > Rendering test: Normal -> No drawing -> Flat colours\n");
    {
        const auto value = [] {
            for (size_t i = 0; i < g_setting_labels.size(); i++)
                if (g_setting_labels[i] == "Rendering test")
                    return g_setting_values[i];
            return std::string("(missing)");
        };
        // R1 R1, Down x5 (Tools), Cross (Install), Down x4 (Rendering test), Right x2, L1 L1, Cross.
        Chosen("Puzzle Party.nsp");
        Played("Puzzle Party.nsp", 7300);
        Script({R1, R1, Down, Down, Down, Down, Down, X, Down, Down, Down, Down, Right, Right, L1, L1, X});
        ps4_menu_run();
        Check(value() == "Flat colours", "row shows Flat colours");
        Check(Exists("/data/switch-emu/flat-colours") && !Exists("/data/switch-emu/null-renderer"),
              "this run: flat-colours, still drawing");
        Check(Read("/data/switch-emu/options.txt").find("flat_colours=1") != std::string::npos, "options.txt: flat_colours=1");
        // Left: back to No drawing.
        Chosen("Puzzle Party.nsp");
        Played("Puzzle Party.nsp", 7400);
        Script({R1, R1, Down, Down, Down, Down, Down, X, Down, Down, Down, Down, Left, L1, L1, X});
        ps4_menu_run();
        Check(value() == "No drawing", "row shows No drawing");
        Check(Exists("/data/switch-emu/null-renderer") && !Exists("/data/switch-emu/flat-colours"),
              "this run: null-renderer, no flat-colours");
        // Left again: Normal.
        Chosen("Puzzle Party.nsp");
        Played("Puzzle Party.nsp", 7500);
        Script({R1, R1, Down, Down, Down, Down, Down, X, Down, Down, Down, Down, Left, L1, L1, X});
        ps4_menu_run();
        Check(value() == "Normal" && !Exists("/data/switch-emu/null-renderer") && !Exists("/data/switch-emu/flat-colours"),
              "Normal: neither switch file");
        // A game's own: Square on Puzzle Party, Down x4 (Tools), Cross, Right x2 (Flat colours),
        // Circle x2, Cross.
        Chosen("Puzzle Party.nsp");
        Played("Puzzle Party.nsp", 7600);
        Script({Sq, Down, Down, Down, Down, X, Right, Right, Cir, Cir, X});
        ps4_menu_run();
        Check(Read("/data/switch-emu/titles/Puzzle Party.nsp.opts").find("flat_colours=1") != std::string::npos &&
                  Exists("/data/switch-emu/flat-colours"),
              "per game: its .opts has flat_colours=1, this run flat colours");
        Check(Read("/data/switch-emu/options.txt").find("flat_colours=0") != std::string::npos,
              "all-games settings untouched");
        remove("/data/switch-emu/titles/Puzzle Party.nsp.opts");
    }

    printf("18. Remote testing: the setting, then a script through the launcher into a game\n");
    {
        Check(!ps4remote::g_thread_started, "off (the default): no runner, nothing checked");
        Chosen("Puzzle Party.nsp");
        Played("Puzzle Party.nsp", 9000);
        // R1 R1, Down x5 (Tools), Cross (Install), Down x3 (Remote testing), Cross (on), L1 L1, Cross.
        Script({R1, R1, Down, Down, Down, Down, Down, X, Down, Down, Down, X, L1, L1, X});
        ps4_menu_run();
        bool row = false;
        for (size_t i = 0; i < g_setting_labels.size(); i++)
            row |= g_setting_labels[i] == "Remote testing" && g_setting_values[i] == "On";
        Check(row, "Settings > Tools > Remote testing: On");
        Check(Read("/data/switch-emu/launcher.txt").find("remote 1") != std::string::npos, "launcher.txt: remote 1");
        Check(ps4remote::g_thread_started && ps4remote::g_enabled, "the runner started");
        const auto wait_for = [](auto done, double seconds) {
            for (int i = 0; i < int(seconds * 100) && !done(); i++)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            return done();
        };
        // A script without an id is refused.
        if (FILE* f = ::fopen((g_root + "/data/switch-emu/remote/cmd.txt").c_str(), "w")) {
            fputs("press A\n", f);
            ::fclose(f);
        }
        Check(wait_for([] { return Exists("/data/switch-emu/remote/cmd-bad.txt"); }, 6) &&
                  Read("/data/switch-emu/remote/status.txt").find("no \"id") != std::string::npos,
              "no id line: refused (cmd-bad.txt, status says so)");
        // The script: written when the launcher is up and waiting.
        g_remote_cmd = "id t1\n"
                       "# a test\n"
                       "flag tex-lod0 on\n"
                       "flagtext skip-features 12\\nab\n"
                       "bogus line\n"
                       "screenshot menu1\n"
                       "press DRIGHT\n"
                       "ui left 2\n"
                       "launch Sample Platformer [0100000000010000][v0][Base].nsp\n"
                       "press A+B 50\n"
                       "ui cross\n"
                       "stick left 0.5 1 30\n"
                       "screenshot game1\n"
                       "quit\n"
                       "log after the restart\n";
        g_remote_wait = true;
        g_remote_polls = 0;
        Script({});
        ps4_menu_run();
        g_remote_wait = false;
        Check(ps4_menu_game_path() == "/data/switch-emu/games/" + smb, "launch: the launcher started Sample Platformer");
        Check(Exists("/data/switch-emu/remote/active.txt") && !Exists("/data/switch-emu/remote/cmd.txt"),
              "cmd.txt taken (moved to active.txt)");
        Check(Exists("/data/switch-emu/tex-lod0"), "flag tex-lod0 on: file created");
        Check(Read("/data/switch-emu/skip-features") == "12\nab\n", "flagtext: contents written");
        Check(Exists("/data/switch-emu/remote/shots/menu1.png") && g_captures == 1, "screenshot in the launcher");
        // The game: its controllers are set up, its first frame shows.
        static std::vector<uint32_t> s_buttons;
        static float s_lx = 0, s_ly = 0;
        ps4_remote_attach_game([](uint32_t b, float lx, float ly, float, float) {
            s_buttons.push_back(b);
            if (lx != 0 || ly != 0)
                s_lx = lx, s_ly = ly;
        }, [] { return true; });
        bool shot_served = false;
        const bool quit = wait_for([&] {
            if (ps4_remote_screenshot_wanted(true)) { // the main loop's part: the renderer's picture
                static std::vector<uint8_t> bgra(size_t(1280) * 720 * 4, 0x80);
                ps4_remote_screenshot_done(bgra.data(), 1280, 720, true);
                shot_served = true;
            }
            return ps4_remote_exec_wanted() == 1;
        }, 20);
        Check(std::find(s_buttons.begin(), s_buttons.end(), 3u) != s_buttons.end() && s_buttons.back() == 0,
              "press A+B: Player 1 got A and B, then nothing");
        Check(s_lx == 0.5f && s_ly == 1.0f, "stick left 0.5 1");
        Check(shot_served && Exists("/data/switch-emu/remote/shots/game1.png"), "screenshot in the game");
        Check(quit, "quit: asks the app to restart");
        const std::string state = Read("/data/switch-emu/remote/state.txt");
        Check(state.find("next 14\n") != std::string::npos && state.find("expect launcher") != std::string::npos,
              "state.txt: carry on at line 15 once the launcher is back");
        const std::string status = Read("/data/switch-emu/remote/status.txt");
        Check(status.find("id t1") != std::string::npos && status.find("errors 2") != std::string::npos &&
                  status.find("line 11: ui: a game is running, use press") != std::string::npos,
              "status.txt: id, two errors (line 5 malformed, line 11 ui in a game), skipped");
        const std::string log = Read("/data/switch-emu/remote/log.txt");
        Check(log.find("press DRIGHT -> ok") != std::string::npos && log.find("press A+B 50 -> ok") != std::string::npos &&
                  log.find("ui 0x0080 x2: 2 taken by the launcher") != std::string::npos &&
                  log.find("ui left 2 -> ok") != std::string::npos && log.find("line 5: bogus line") != std::string::npos,
              "log.txt: each command's result (ui: both presses taken)");
        printf("    status.txt:\n%s", status.c_str());
    }

    printf("19. Dev builds: Settings > Tools > Dev build, the start-up switch, the safety fallbacks\n");
    {
        using namespace ps4dev;
        g_exec_waits = false; // a LoadExec that returns 0 counts as done (on a PS4 it doesn't return)
        // Remote testing off again (its runner would restart into a new dev build by itself).
        if (FILE* f = ::fopen((g_root + "/data/switch-emu/launcher.txt").c_str(), "w")) {
            fputs("layout 0\nsort 0\nsaver 5\nremote 0\n", f);
            ::fclose(f);
        }
        ps4_remote_enable(false);
        const auto dev_value = [] {
            for (size_t i = 0; i < g_setting_labels.size(); i++)
                if (g_setting_labels[i] == "Dev build")
                    return g_setting_values[i];
            return std::string("(missing)");
        };
        const std::string dev = g_root + "/data/switch-emu/dev";
        ::mkdir(dev.c_str(), 0777);
        // A fake-signed eboot.bin: SELF magic, 2 MiB, last written a minute ago.
        const auto make_eboot = [&](const char* magic, long size, long age) {
            if (FILE* f = ::fopen((dev + "/eboot.bin").c_str(), "wb")) {
                fwrite(magic, 1, 4, f);
                fseek(f, size - 1, SEEK_SET);
                fputc(0, f);
                ::fclose(f);
            }
            struct timeval tv[2] = {{time(nullptr) - age, 0}, {time(nullptr) - age, 0}};
            utimes((dev + "/eboot.bin").c_str(), tv);
        };
        const auto write_info = [&](const char* text) {
            if (FILE* f = ::fopen((dev + "/info.txt").c_str(), "w")) {
                fputs(text, f);
                ::fclose(f);
            }
        };
        // To Settings > Tools > Dev build: R1 R1, Down x5 (Tools), Cross (Install), Down x5.
        const std::initializer_list<uint32_t> to_dev_row = {R1, R1, Down, Down, Down, Down, Down, X,
                                                            Down, Down, Down, Down, Down};
        Chosen("Puzzle Party.nsp");
        Played("Puzzle Party.nsp", 9500);
        Script({R1, R1, Down, Down, Down, Down, Down, X, Down, Down, Down, Down, Down, L1, L1, X});
        ps4_menu_run();
        Check(dev_value() == "Off", "no dev build: Off");
        Check(std::string(ps4_self_path()) == "/app0/eboot.bin", "restarts go to /app0/eboot.bin");

        make_eboot("\x4F\x15\x3D\x1D", 2 << 20, 60);
        write_info("version t-42\nbuilt 2026-11-30 10:00\nsize 2097152\n");
        Check(Check() == kReady && std::string(ps4_self_path()) == "/data/switch-emu/dev/eboot.bin",
              "a complete SELF with matching info.txt: restarts go to the dev build");
        write_info("version t-42\nsize 12345\n");
        Check(Check() == kSizeMismatch && std::string(ps4_self_path()) == "/app0/eboot.bin",
              "info.txt size differs: not used yet");
        write_info("version t-42\nbuilt 2026-11-30 10:00\nsize 2097152\n");
        make_eboot("\x7F" "ELF", 2 << 20, 60);
        Check(Check() == kPlainElf, "a plain ELF: refused");
        make_eboot("\x4F\x15\x3D\x1D", 2 << 20, 0);
        Check(Check() == kArriving, "written just now: still arriving");
        make_eboot("\x4F\x15\x3D\x1D", 4096, 60);
        Check(Check() == kTooSmall, "4 KiB: too small");
        make_eboot("\x4F\x15\x3D\x1D", 2 << 20, 60);

        // Start-up in the installed program (from the home screen): switches to the dev build.
        g_exec_paths.clear();
        g_run = Running{};
        ps4_dev_startup(0, nullptr);
        Check(g_exec_paths.size() == 1 && g_exec_paths[0] == "/data/switch-emu/dev/eboot.bin",
              "installed program at start: LoadExec into the dev build");
        Check(ReadBoots() == 1 && Exists("/data/switch-emu/dev/exec.txt"), "boot.txt counts 1, exec.txt written");
        // The dev build's process: knows itself from exec.txt, reports it, resets the count in the launcher.
        g_exec_paths.clear();
        ps4_dev_startup(0, nullptr);
        Check(g_run.dev && g_exec_paths.empty(), "the new process: running the dev build, no further LoadExec");
        Check(std::string(ps4_dev_build_line()) == "dev t-42 (2026-11-30 10:00)", "status build line: dev t-42");
        Script({R1, R1, Down, Down, Down, Down, Down, X, Down, Down, Down, Down, Down, L1, L1, X});
        ps4_menu_run();
        Check(ReadBoots() == 0, "the launcher came up: boot.txt reset");
        Check(dev_value() == "t-42, 2026-11-30 10:00", "Settings row: the running dev build's version and date");
        Check(ps4_dev_update_state() == 2 && !ps4_dev_update_ready() && !ps4_dev_update_ready(),
              "same file: nothing to update");
        // A new upload: ready on the second check (unchanged for a second).
        make_eboot("\x4F\x15\x3D\x1D", 3 << 20, 30);
        write_info("version t-43\nsize 3145728\n");
        Check(ps4_dev_update_state() == 1 && !ps4_dev_update_ready() && ps4_dev_update_ready(),
              "new dev build: update ready on the second check");
        // Settings: Cross switches back to the installed version (eboot.off; restart requested).
        g_exec_paths.clear();
        Script({R1, R1, Down, Down, Down, Down, Down, X, Down, Down, Down, Down, Down, X, L1, L1, X});
        ps4_menu_run();
        Check(Exists("/data/switch-emu/dev/eboot.off") && !Exists("/data/switch-emu/dev/eboot.bin"),
              "Cross: eboot.bin -> eboot.off (nothing deleted)");
        Check(!g_exec_paths.empty() && g_exec_paths.back() == "/app0/eboot.bin", "...and a restart into /app0");
        Check(dev_value() == "Off (installed in use)", "row: Off (installed in use)");
        // Cross again: on again (and a restart into it).
        g_exec_paths.clear();
        Script({R1, R1, Down, Down, Down, Down, Down, X, Down, Down, Down, Down, Down, X, L1, L1, X});
        ps4_menu_run();
        Check(Exists("/data/switch-emu/dev/eboot.bin") && !g_exec_paths.empty() &&
                  g_exec_paths.back() == "/data/switch-emu/dev/eboot.bin",
              "Cross again: eboot.off -> eboot.bin, restart into it");

        // Three starts that never reached the launcher: set aside, the installed program runs.
        g_run = Running{};
        remove("/data/switch-emu/dev/exec.txt");
        if (FILE* f = ::fopen((dev + "/boot.txt").c_str(), "w")) {
            fputs("3\n", f);
            ::fclose(f);
        }
        g_exec_paths.clear();
        ps4_dev_startup(0, nullptr);
        Check(g_exec_paths.empty() && Exists("/data/switch-emu/dev/eboot.bad") && !Exists("/data/switch-emu/dev/eboot.bin"),
              "boot.txt 3: eboot.bin -> eboot.bad, no LoadExec");
        {
            char v[96];
            ps4_dev_settings_value(v, sizeof(v));
            Check(std::string(v) == "Bad (crashed at start)", "row: Bad (crashed at start)");
        }
        // Back on by hand; then a LoadExec the system refuses: set aside, installed program continues.
        {
            char t[128];
            ps4_dev_settings_action(t, sizeof(t));
        }
        Check(Exists("/data/switch-emu/dev/eboot.bin") && ReadBoots() == 0, "on again (Settings): eboot.bin, count 0");
        g_run = Running{};
        remove("/data/switch-emu/dev/exec.txt");
        g_exec_rc = int(0x80020002);
        g_exec_paths.clear();
        ps4_dev_startup(0, nullptr);
        g_exec_rc = 0;
        Check(g_exec_paths.size() == 1 && Exists("/data/switch-emu/dev/eboot.bad") &&
                  Read("/data/switch-emu/dev/bad.txt").find("LoadExec refused 0x80020002") != std::string::npos,
              "LoadExec refused: eboot.bad, bad.txt says why");
        Check(!g_run.dev && std::string(ps4_self_path()) == "/app0/eboot.bin", "...the installed program goes on");
        {
            char v[96];
            ps4_dev_settings_value(v, sizeof(v));
            Check(std::string(v) == "Bad (LoadExec refused)", "row: Bad (LoadExec refused)");
        }
        // L1 held at start: skipped for this session (an internal restart keeps the skip).
        rename("/data/switch-emu/dev/eboot.bad", "/data/switch-emu/dev/eboot.bin");
        remove("/data/switch-emu/dev/bad.txt");
        g_test_l1 = true;
        g_exec_paths.clear();
        ps4_dev_startup(0, nullptr);
        g_test_l1 = false;
        Check(g_exec_paths.empty() && Check() == kSkipped && std::string(ps4_self_path()) == "/app0/eboot.bin",
              "L1 at start: skipped, restarts stay on /app0");
        WriteExecFile("/app0/eboot.bin", Ident{});
        ps4_dev_startup(0, nullptr);
        Check(g_exec_paths.empty() && Check() == kSkipped, "an internal restart keeps the skip");
        ps4_dev_startup(0, nullptr); // (no exec.txt: started from the home screen again)
        Check(g_exec_paths.size() == 1 && g_exec_paths[0] == "/data/switch-emu/dev/eboot.bin",
              "next start from the home screen: the dev build again");
        // 1.1.0 (agent AF): a dev build older than the installed package is skipped (the 0.9.0-dev4
        // eboot left in the slot kept running after 1.0.0 was installed). Equal: runs. A label: runs.
        {
            ::mkdir((g_root + "/app0").c_str(), 0777);
            if (FILE* f = ::fopen((g_root + "/app0/version.txt").c_str(), "w")) {
                fputs("1.0.0\n", f);
                ::fclose(f);
            }
            const auto start = [&] {
                g_run = Running{};
                remove("/data/switch-emu/dev/exec.txt");
                WriteBoots(0);
                g_exec_paths.clear();
                ps4_dev_startup(0, nullptr);
            };
            make_eboot("\x4F\x15\x3D\x1D", 2 << 20, 60);
            write_info("version 0.9.0-dev4\nbuilt 2026-12-17 00:00\nsize 2097152\n");
            start();
            Check(Check() == kOlder && g_exec_paths.empty() && !g_run.dev &&
                      std::string(ps4_self_path()) == "/app0/eboot.bin" && Exists("/data/switch-emu/dev/eboot.bin"),
                  "dev v0.9.0-dev4 under installed v1.0.0: skipped, the installed program runs, file kept");
            {
                char v[96];
                ps4_dev_settings_value(v, sizeof(v));
                Check(std::string(v) == "0.9.0-dev4: older than installed (not used)", "row: older than installed");
            }
            Check(ps4_dev_update_state() == 0 && !ps4_dev_update_ready() && !ps4_dev_update_ready(),
                  "an older dev build is never offered as an update");
            // 1.2.0 (agent BJ): the dev slot compares only the numbers; a -suffix of the installed
            // version runs (it was skipped before, so dev builds had to be deployed as 1.1.1-devN).
            write_info("version 1.0.0-dev9\nsize 2097152\n");
            start();
            Check(Check() == kReady && g_exec_paths.size() == 1,
                  "1.0.0-dev9 over installed 1.0.0 (same numbers, -suffix): runs");
            write_info("version v1.0.0-rc1\nsize 2097152\n");
            start();
            Check(Check() == kReady && g_exec_paths.size() == 1, "v1.0.0-rc1 over installed 1.0.0: runs");
            write_info("version 0.99.9-dev1\nsize 2097152\n");
            Check(Check() == kOlder, "0.99.9-dev1 under installed 1.0.0 (lower numbers): skipped");
            write_info("version 0.9.9\nsize 2097152\n");
            Check(Check() == kOlder, "0.9.9 under installed 1.0.0: skipped");
            Check(CompareNumericVersions("1.2.0-dev3", "1.2.0") == 0 && CompareNumericVersions("1.1.9", "1.2.0") < 0 &&
                      CompareNumericVersions("v1.2.1-dev1", "1.2.0") > 0 && CompareVersions("1.2.0-dev3", "1.2.0") < 0,
                  "dev-slot numbers-only compare; the updater's order unchanged");
            write_info("version v1.0.0\nsize 2097152\n");
            start();
            Check(Check() == kReady && g_exec_paths.size() == 1, "same version (a dev rebuild of 1.0.0): runs");
            write_info("version 1.1.0-dev1\nsize 2097152\n");
            start();
            Check(Check() == kReady && g_exec_paths.size() == 1, "1.1.0-dev1 over installed 1.0.0: runs");
            write_info("version dev-1225-101500\nsize 2097152\n");
            start();
            Check(Check() == kReady && g_exec_paths.size() == 1, "a label (ps4deploy.sh's default): runs");
            write_info("size 2097152\n");
            start();
            Check(Check() == kReady && g_exec_paths.size() == 1, "no version in info.txt: runs");
            ::remove((g_root + "/app0/version.txt").c_str());
            write_info("version 0.9.0-dev4\nsize 2097152\n");
            Check(Check() == kReady, "no installed version.txt: nothing to compare, runs");
            write_info("version t-42\nbuilt 2026-11-30 10:00\nsize 2097152\n");
            g_run = Running{};
            remove("/data/switch-emu/dev/exec.txt");
            WriteBoots(0);
        }
        // The remote command.
        ps4remote::Command c;
        std::string err;
        Check(ps4remote::ParseLine("update", c, err) && c.op == ps4remote::kOpUpdate &&
                  !ps4remote::ParseLine("update now", c, err),
              "remote: update (takes nothing after it)");
        ps4remote::Run run;
        ps4remote::WriteStatus(run);
        Check(Read("/data/switch-emu/remote/status.txt").find("\nbuild installed ") != std::string::npos,
              "status.txt has a build line");
        g_run = Running{};
    }

    printf("E. 0.7.0 error page after a crash, then the setup guide (once per missing state)\n");
    {
        remove("/data/switch-emu/setup-guide-off");
        g_setup_off = -1;
        g_noted = false;
        ps4_error_note_signal(11); // (no game title in the test: the launcher-crash wording)
        Check(Read("/data/switch-emu/error-pending").find("kind crash") != std::string::npos, "the crash note is written");
        // Poll 1: error page; X closes it -> the guide; X closes it; X starts the first game.
        g_pages_shown.clear();
        Script({X, X, X});
        ps4_menu_run();
        Check(g_pages_shown.size() == 2 && g_pages_shown[0] == "Omni-Station restarted" &&
                  g_pages_shown[1] == "A few things are missing",
              "error page first, then the setup guide");
        Check(!Exists("/data/switch-emu/error-pending"), "the note is read once");
        Check(Read("/data/switch-emu/setup-guide-shown") == "missing 5\n", "the guide is noted for keys + firmware missing");
        Check(g_page_title.empty(), "no page left after both were closed");
        // Same missing state: no guide; X starts a game straight away.
        Script({X});
        ps4_menu_run();
        Check(g_page_title.empty() && std::string(ps4_menu_game_path()).find("/data/switch-emu/games/") == 0, "same state: no guide again");
        // Keys arrive (firmware still missing): the state changed, the guide shows again.
        ::mkdir((g_root + "/data/switch-emu/keys").c_str(), 0777);
        Touch("/data/switch-emu/keys/prod.keys");
        Script({X, X});
        ps4_menu_run();
        Check(Read("/data/switch-emu/setup-guide-shown") == "missing 4\n", "new state (firmware only): shown again");
        Touch("/data/switch-emu/setup-guide-off");
    }

    printf("\nT. Tester mode (0.7.0 agent A): sessions, reviews, crash on the next start\n");
    {
        ps4_tester_set_enabled(true);
        Check(!Exists("/data/switch-emu/tester-mode-off"), "turning it on removes the off switch");
        ::mkdir((g_root + "/data/switch-emu/logs").c_str(), 0777);
        const auto game_ran = [](const char* fps) { // what the game's process leaves behind
            if (FILE* f = ::fopen((g_root + "/data/switch-emu/logs/boot-trace.prev.log").c_str(), "w")) {
                fprintf(f, "[ 1.0] tester: session x starts\n[ 2.0] saves: user A, existing save at "
                           "/data/switch-emu/nand/user/save/0000000000000000/AB/0100000000010000\n"
                           "[ 9.0] perf: game %s fps, emulation speed 100%%\n[ 14.0] perf: game 20.0 fps\n", fps);
                ::fclose(f);
            }
            if (FILE* f = ::fopen((g_root + "/data/switch-emu/logs/emulator.log").c_str(), "w")) {
                fprintf(f, "[Warning] something\n");
                ::fclose(f);
            }
        };
        const auto reviews = [] { // the review files, sorted
            std::vector<std::string> out;
            if (DIR* d = ::opendir((g_root + "/data/switch-emu/tester").c_str())) {
                while (dirent* e = readdir(d)) {
                    const std::string folder = e->d_name;
                    if (folder[0] == '.' || folder == "session.txt")
                        continue;
                    if (DIR* g = ::opendir((g_root + "/data/switch-emu/tester/" + folder).c_str())) {
                        while (dirent* f = readdir(g))
                            if (strstr(f->d_name, ".review.txt"))
                                out.push_back("/data/switch-emu/tester/" + folder + "/" + f->d_name);
                        closedir(g);
                    }
                }
                closedir(d);
            }
            std::sort(out.begin(), out.end());
            return out;
        };
        Script({X});
        ps4_menu_run();
        Check(Exists("/data/switch-emu/tester/session.txt"), "a game start opens the session marker");
        game_ran("30.0");
        ps4_tester_session_end("quit to launcher");
        // Clean quit: the review shows (3 stars); Right Right = 5, X saves; X starts the next game.
        Script({Right, Right, X, X});
        ps4_menu_run();
        std::vector<std::string> r = reviews();
        Check(r.size() == 1, "one review after one session");
        const std::string first = r.empty() ? "" : Read(r[0]);
        Check(first.find("Stars: 5 of 5") != std::string::npos, "5 stars saved");
        Check(first.find("Crashed: no") != std::string::npos, "clean quit: not crashed");
        Check(first.find("Title ID: 0100000000010000") != std::string::npos, "title ID from the log");
        Check(first.find("average 25.0 fps, lowest 20.0, highest 30.0") != std::string::npos, "fps summary");
        const std::string log = r.empty() ? "" : r[0].substr(0, r[0].size() - 11) + ".log";
        Check(Read(log).find("perf: game 30.0 fps") != std::string::npos, "the session log has the boot trace");
        Check(Read(log).find("[Warning] something") != std::string::npos, "...and emulator.log");
        Check(Exists("/data/switch-emu/tester/session.txt"), "the next game's session is open");
        // That game "crashes" (no end line): the next start shows its review, marked crashed, 0 stars.
        game_ran("12.0");
        g_review_crashed = false;
        Script({Up, X, X, X}); // 1 star; X: no keyboard here -> the confirm page; X saves; X starts a game
        ps4_menu_run();
        Check(g_review_crashed && g_review_confirm_stars == 1, "crash: review shows marked crashed, confirm page with 1 star");
        r = reviews();
        Check(r.size() == 2, "two sessions: two reviews");
        bool second = false;
        for (const std::string& p : r)
            second |= Read(p).find("Stars: 1 of 5") != std::string::npos && Read(p).find("Crashed: yes") != std::string::npos;
        Check(second,
              "the crashed session's review: 1 star, crashed yes");
        // Circle skips: saved as not given.
        game_ran("40.0");
        ps4_tester_session_end("quit to launcher");
        Script({Cir, X});
        ps4_menu_run();
        r = reviews();
        bool skipped = false;
        for (const std::string& p : r)
            skipped |= Read(p).find("Stars: not given (review skipped)") != std::string::npos;
        Check(r.size() == 3 && skipped, "Circle: review skipped, still saved");
        // Turned off: no marker for the next game.
        ps4_tester_set_enabled(false);
        remove("/data/switch-emu/tester/session.txt");
        Script({X});
        ps4_menu_run();
        Check(!Exists("/data/switch-emu/tester/session.txt"), "off: no session marker");
        char msg[160];
        ps4_tester_copy_to_usb(msg, sizeof(msg));
        Check(strstr(msg, "No USB drive") != nullptr, (std::string("no USB: says so (") + msg + ")").c_str());
        ps4_saves_restore_from_usb(msg, sizeof(msg));
        Check(strstr(msg, "No save backup") != nullptr, (std::string("restore without USB: says so (") + msg + ")").c_str());
        Check(tester::SafeName("Super Smash Bros. Ultimate") == "Super-Smash-Bros.-Ultimate", "safe name");
        Check(tester::SafeName("Pok\xc3\xa9mon: Let's Go, Pikachu!") == "Pokmon-Let's-Go,-Pikachu!", "safe name, odd characters");
    }

    printf("20. Updater (0.7.0 agent B): check, ask, download, verify, install, update slot, rollback\n");
    {
        upd::g_sync = true;
        ps4dev::g_exec_waits = false;
        ps4dev::g_run = ps4dev::Running{};
        // (no dev build in the way: section 19 leaves one)
        rename("/data/switch-emu/dev/eboot.bin", "/data/switch-emu/dev/eboot.off");
        remove("/data/switch-emu/dev/exec.txt");
        const std::string rel = "/data/switch-emu/rel";
        ::mkdir((g_root + rel).c_str(), 0777);
        const auto write = [&](const std::string& path, const std::string& text) {
            if (FILE* f = ::fopen((g_root + path).c_str(), "wb")) {
                fwrite(text.data(), 1, text.size(), f);
                ::fclose(f);
            }
        };
        // A 2 MiB "eboot" and its signature with the test key (seed 00 01 .. 1f), made with
        // tools/release/sign-eboot 9.9.9.
        std::string eboot(2 << 20, '\0');
        for (size_t i = 0; i < eboot.size(); i++)
            eboot[i] = char((i * 31 + 7) & 255);
        memcpy(eboot.data(), "\x4F\x15\x3D\x1D", 4);
        write(rel + "/eboot.bin", eboot);
        const std::string sig =
            "omni-station-signature 1\nversion 9.9.9\nsize 2097152\n"
            "sha256 f0435853853d13e224655d5f92023e16dc7f1e0d8216223c6a3adaa49e6e387f\n"
            "ed25519 2d553b59426a33c471a8d07714aa506412d1c1c482a488b69bb02d470d7c15fba374420854180d6eea6359b8ccddb404e4f2db"
            "64309339ef1de9e298353c5f09\n";
        write(rel + "/eboot.bin.sig", sig);
        const auto release_json = [&](const char* tag) {
            write(rel + "/latest.json",
                  std::string("{\"url\":\"x\",\"tag_name\":\"") + tag +
                      "\",\"name\":\"Omni-Station\",\"body\":\"## What's new\\r\\n- **Faster** loading\\r\\n- Fix \\u00e9 "
                      "\\ud83d\\ude00\",\"author\":{\"login\":\"a\",\"id\":1},\"draft\":false,\"assets\":["
                      "{\"name\":\"eboot.bin\",\"size\":2097152,\"browser_download_url\":\"file:///data/switch-emu/rel/eboot.bin\"},"
                      "{\"name\":\"eboot.bin.sig\",\"size\":" + std::to_string(sig.size()) +
                      ",\"browser_download_url\":\"file:///data/switch-emu/rel/eboot.bin.sig\"}]}");
        };
        const auto tick = [](uint32_t b) { return ps4_updater_tick(b); };
        // No update-test-url: the check (at launch and from Settings, both CheckWork) asks GitHub.
        // (0.7.0-dev3 bug: an absent flag file blanked the URL -> "refused a non-HTTPS address".)
        remove("/data/switch-emu/update-test-url");
        {
            bool test = true;
            Check(upd::CheckUrl(&test) == "https://api.github.com/repos/OlusenBg/Omni-Station/releases/latest" && !test,
                  "no test URL: the check asks https://api.github.com/repos/OlusenBg/Omni-Station/releases/latest");
            upd::g_first_tick = true;
            tick(0); // the launch-time check (host build: no network, fails quietly)
            ps4_updater_check_now();
            tick(0);
            Check(g_dlg_body.find("non-HTTPS") == std::string::npos, "...and is not refused as non-HTTPS");
            tick(X);
            upd::SetPhase(upd::kIdle);
        }
        // At start (from the home screen): the check runs; no release -> nothing shown.
        write("/data/switch-emu/update-test-url", "file:///data/switch-emu/rel/latest.json\n");
        upd::g_first_tick = true;
        g_dlg_title.clear();
        Check(!tick(0) && g_dlg_title.empty(), "no release at start: nothing shown");
        // Settings > Check for updates: the user's message.
        ps4_updater_check_now();
        Check(tick(0) && g_dlg_body == "This is not released yet, you might be a beta tester then!",
              "no release (404) from Settings: \"This is not released yet, you might be a beta tester then!\"");
        Check(!tick(X) == false && g_dlg_title.empty() && !tick(0), "Cross closes it");
        // A newer release with the real release key (agent AE, 0.9.0-dev5; the test used to expect the
        // PLACEHOLDER key's "can't install" text - 1.1.0 agent AF): offered, installable; Circle: Later.
        // (The no-key text itself is checked with the version order below.)
        release_json("v9.9.9");
        ps4_updater_check_now();
        Check(tick(0) && g_dlg_title == "Omni-Station 9.9.9 is available" &&
                  g_dlg_body.find("- Faster loading") != std::string::npos &&
                  g_dlg_body.find("Install now?") != std::string::npos && g_dlg_confirm == "Install",
              "newer release with the release key: shown, installable");
        tick(Cir);
        // With the dev test key: "Install now?", Cross installs.
        write("/data/switch-emu/update-test-key", "03a107bff3ce10be1d70dd18e74bc09967e4d6309ba50d5f1ddc8664125531b8\n");
        ps4_updater_check_now();
        Check(tick(0) && g_dlg_body.size() > 12 && g_dlg_body.substr(g_dlg_body.size() - 12) == "Install now?" &&
                  g_dlg_confirm == "Install",
              "test key: Install now?");
        tick(X);
        Check(Exists("/data/switch-emu/update/eboot.bin") && Exists("/data/switch-emu/update/eboot.bin.sig") &&
                  !Exists("/data/switch-emu/update/eboot.bin.part") &&
                  Read("/data/switch-emu/update/info.txt") == "version 9.9.9\nsize 2097152\n",
              "installed into the update slot (info.txt: version, size)");
        Check(std::string(ps4_self_path()) == "/data/switch-emu/update/eboot.bin", "restarts now go to the update");
        g_exec_paths.clear();
        tick(0);
        g_clock_offset += 2; // (the restart waits 1.5 s)
        tick(0);
        Check(g_exec_paths.size() == 1 && g_exec_paths[0] == "/data/switch-emu/update/eboot.bin" &&
                  Read("/data/switch-emu/update/boot.txt") == "1\n",
              "restart into the update (start 1 counted)");
        // The update's process: knows itself, counts as good once the launcher is up.
        ps4dev::g_run = ps4dev::Running{};
        ps4dev::g_boot_ok = false;
        ps4edition::Reset(); // (a new process: 9.9.9 is past 1.0.0, so the public edition, no "(tester)")
        ps4_dev_startup(0, nullptr);
        Check(ps4dev::g_run.update && std::string(ps4_running_version()) == "9.9.9" &&
                  std::string(ps4_dev_build_line()) == "update v9.9.9" && std::string(ps4_dev_version()) == "v9.9.9",
              "the update's process: running v9.9.9");
        ps4_dev_boot_ok();
        Check(!Exists("/data/switch-emu/update/boot.txt"), "the launcher came up: start counter reset");
        // Same release again: up to date.
        upd::SetPhase(upd::kIdle);
        ps4_updater_check_now();
        Check(tick(0) && g_dlg_body == "Omni-Station is up to date (v9.9.9).", "same version: up to date");
        tick(X);
        // L1 at start in the installed program: the update is skipped.
        ps4dev::g_run = ps4dev::Running{};
        ps4dev::g_test_l1 = true;
        g_exec_paths.clear();
        ps4_dev_startup(0, nullptr);
        ps4dev::g_test_l1 = false;
        Check(g_exec_paths.empty() && !ps4dev::g_run.update && std::string(ps4_self_path()) == "/app0/eboot.bin",
              "L1 at start: the installed program runs");
        // From the home screen again: the installed program starts the update.
        g_exec_paths.clear();
        ps4_dev_startup(0, nullptr);
        Check(g_exec_paths.size() == 1 && g_exec_paths[0] == "/data/switch-emu/update/eboot.bin",
              "next start from the home screen: into the update");
        // Three starts that never reached the launcher: set aside, said on screen, not offered again at start.
        write("/data/switch-emu/update/boot.txt", "3\n");
        remove("/data/switch-emu/dev/exec.txt");
        ps4dev::g_run = ps4dev::Running{};
        g_exec_paths.clear();
        ps4_dev_startup(0, nullptr);
        Check(g_exec_paths.empty() && Exists("/data/switch-emu/update/eboot.bad") &&
                  !Exists("/data/switch-emu/update/eboot.bin") &&
                  Read("/data/switch-emu/update/bad.txt").rfind("9.9.9 crashed at start", 0) == 0,
              "3 failed starts: eboot.bad (bad.txt: version and why), the installed program runs");
        upd::g_first_tick = true;
        upd::SetPhase(upd::kIdle);
        Check(tick(0) && g_dlg_title == "Update set aside" && g_dlg_body.find("v9.9.9 didn't start") != std::string::npos,
              "rollback notice on screen");
        tick(X); // (closes it; the check at start runs next)
        Check(!tick(0) && g_dlg_title.empty(), "the set-aside version isn't offered again at start");
        // 0.8.0 (agent I): the restart bug (an installed update LoadExec'd, the app vanished).
        {
            const auto mode = [](const char* path) {
                struct stat st;
                return ::stat((g_root + path).c_str(), &st) == 0 ? int(st.st_mode & 0777) : -1;
            };
            const auto install = [&] {
                ps4dev::g_run = ps4dev::Running{};
                upd::SetPhase(upd::kIdle);
                ps4_updater_check_now();
                tick(0);
                tick(X); // Install
                return Exists("/data/switch-emu/update/eboot.bin");
            };
            const auto restart = [&] {
                g_exec_paths.clear();
                tick(0);
                g_clock_offset += 2;
                tick(0);
            };
            const bool installed = install();
            Check(installed && mode("/data/switch-emu/update/eboot.bin") == 0777,
                  "I: the installed update/eboot.bin is -rwxrwxrwx like an FTP upload");
            ::chmod((g_root + "/data/switch-emu/update/eboot.bin").c_str(), 0666);
            restart();
            Check(g_exec_paths.size() == 1 && g_exec_paths[0] == "/data/switch-emu/update/eboot.bin" &&
                      mode("/data/switch-emu/update/eboot.bin") == 0777 &&
                      Read("/data/switch-emu/update/boot.txt") == "1\n",
                  "I: restart: an 0666 eboot.bin gets its x bits back before the LoadExec (start 1 counted)");
            // The LoadExec was accepted but the new program never ran: exec.txt stays behind.
            {
                std::string ex = Read("/data/switch-emu/dev/exec.txt");
                const size_t at = ex.find("\ntime ");
                Check(at != std::string::npos, "I: exec.txt written before the LoadExec");
                ex = ex.substr(0, at) + "\ntime " + std::to_string((long long)time(nullptr) - 90) + "\n";
                write("/data/switch-emu/dev/exec.txt", ex);
            }
            ps4dev::g_run = ps4dev::Running{};
            g_exec_paths.clear();
            ps4_dev_startup(0, nullptr); // the user starts the app again from the home screen
            Check(g_exec_paths.empty() && Exists("/data/switch-emu/update/eboot.bad") &&
                      !Exists("/data/switch-emu/update/eboot.bin") &&
                      Read("/data/switch-emu/update/bad.txt").find("never started") != std::string::npos,
                  "I: the update never ran: set aside at the next start (no second vanishing)");
            upd::CloseDialog(); // (a new process: the old one's "Restarting..." dialog is gone)
            upd::g_first_tick = true;
            upd::SetPhase(upd::kIdle);
            Check(tick(0) && g_dlg_title == "Update set aside" &&
                      g_dlg_body.find("v9.9.9 didn't start") != std::string::npos,
                  "I: ...and the rollback notice shows");
            tick(X);
            tick(0);
            // It started but died before the launcher: 2 starts, then set aside.
            Check(install(), "I: installed again");
            restart();
            ps4dev::g_run = ps4dev::Running{};
            ps4_dev_startup(0, nullptr); // the update's process (exec.txt fresh)...
            Check(ps4dev::g_run.update, "I: the update's process starts...");
            ps4dev::g_run = ps4dev::Running{}; // ...and dies before its launcher
            g_exec_paths.clear();
            ps4_dev_startup(0, nullptr); // home screen: start 2
            Check(g_exec_paths.size() == 1 && Read("/data/switch-emu/update/boot.txt") == "2\n",
                  "I: next start from the home screen tries it again (start 2 of 2)");
            remove("/data/switch-emu/dev/exec.txt"); // (consumed by the update's process, which died again)
            ps4dev::g_run = ps4dev::Running{};
            g_exec_paths.clear();
            ps4_dev_startup(0, nullptr);
            Check(g_exec_paths.empty() && Exists("/data/switch-emu/update/eboot.bad") &&
                      Read("/data/switch-emu/update/bad.txt").find("crashed at start (2 starts") != std::string::npos,
                  "I: 2 starts that never reached the launcher: set aside (was 3)");
            upd::CloseDialog();
            upd::g_first_tick = true;
            upd::SetPhase(upd::kIdle);
            tick(0);
            tick(X);
            tick(0);
            // LoadExec refused: no LoadExec of /app0, a message, the app keeps running.
            Check(install(), "I: installed again");
            g_exec_rc = int(0x80020016);
            restart();
            g_exec_rc = 0;
            tick(0); // (the message is drawn on the next tick)
            Check(g_exec_paths.size() == 1 && g_exec_paths[0] == "/data/switch-emu/update/eboot.bin" &&
                      g_dlg_title == "Omni-Station couldn't restart" &&
                      g_dlg_body.find("error 0x80020016") != std::string::npos &&
                      Exists("/data/switch-emu/update/eboot.bad") &&
                      std::string(ps4_self_path()) == "/app0/eboot.bin",
                  "I: LoadExec refused: message, update set aside, no restart into /app0 (the app stays)");
            printf("    %s\n", g_dlg_body.c_str());
            tick(X);
            remove("/data/switch-emu/dev/exec.txt");
            ps4dev::g_run = ps4dev::Running{};
        }
        // A damaged download: refused, nothing installed.
        eboot[100] ^= 1;
        write(rel + "/eboot.bin", eboot);
        ps4_updater_check_now();
        tick(0);
        tick(X);
        Check(tick(0) && g_dlg_title == "The update wasn't installed" && g_dlg_body.find("SHA-256") != std::string::npos &&
                  !Exists("/data/switch-emu/update/eboot.bin") && !Exists("/data/switch-emu/update/eboot.bin.part"),
              "damaged download: refused (SHA-256), nothing installed");
        tick(X);
        // A signature for another version: refused.
        eboot[100] ^= 1;
        write(rel + "/eboot.bin", eboot);
        release_json("v9.9.10");
        ps4_updater_check_now();
        tick(0);
        tick(X);
        Check(tick(0) && g_dlg_body.find("signature is for v9.9.9") != std::string::npos, "signature for another version: refused");
        tick(X);
        // A wrong key: refused.
        release_json("v9.9.9");
        write("/data/switch-emu/update-test-key", "13a107bff3ce10be1d70dd18e74bc09967e4d6309ba50d5f1ddc8664125531b8\n");
        ps4_updater_check_now();
        tick(0);
        tick(X);
        Check(tick(0) && g_dlg_body.find("signature is not valid") != std::string::npos &&
                  !Exists("/data/switch-emu/update/eboot.bin"),
              "another key's signature: refused");
        tick(X);
        Check(ps4_version_compare("v1.0.0", "0.7.0") > 0 && ps4_version_compare("1.0.0-dev1", "1.0.0") < 0 &&
                  ps4_version_compare("0.10.0", "0.9.9") > 0 && ps4_version_compare("v1.2.3", "1.2.3") == 0 &&
                  ps4_version_compare("1.2.0-dev3", "1.2.0") < 0 && ps4_version_compare("1.2.0", "1.2.0-dev3") > 0,
              "version order (updater: 1.2.0-devN is not newer than 1.2.0)");
        // 1.1.0 (agent AF): the no-key dialog line names both versions (numbered placeholders).
        Check(TrF("A newer version (v{1}) is out, but this build (v{2}) can't install it by itself. "
                  "Install the new version's .pkg by hand.", "1.1.0", "1.0.0") ==
                  "A newer version (v1.1.0) is out, but this build (v1.0.0) can't install it by itself. "
                  "Install the new version's .pkg by hand.",
              "no-key dialog: both versions named");
        remove("/data/switch-emu/update-test-url");
        remove("/data/switch-emu/update-test-key");
        ps4dev::g_run = ps4dev::Running{};
    }

    printf("\nU. Username (0.8.0 agent G)\n");
    {
        Check(std::find(g_setting_labels.begin(), g_setting_labels.end(), "Username") != g_setting_labels.end() ||
                  g_setting_labels.empty(),
              "Settings has a Username row");
        g_profile_name = "Eden";
        remove("/data/switch-emu/username-set");
        Touch("/data/switch-emu/username-auto-off");
        ps4_username_startup();
        Check(g_profile_name == "Eden" && !Exists("/data/switch-emu/username-set"), "username-auto-off: not renamed");
        remove("/data/switch-emu/username-auto-off");
        ps4_username_startup();
        Check(g_profile_name == "Tester" && Exists("/data/switch-emu/username-set"), "first start: Eden -> the PS4 name");
        Check(std::string(ps4_username_value()) == "Tester", "row shows the new name");
        g_profile_name = "Olusen";
        ps4_username_startup();
        Check(g_profile_name == "Olusen", "later starts never overwrite the name");
        remove("/data/switch-emu/username-set");
        g_profile_name = "Mine";
        ps4_username_startup();
        Check(g_profile_name == "Mine" && Exists("/data/switch-emu/username-set"), "not the default name: kept");
        char msg[96];
        Check(ps4_username_apply("  Olusen Bg  ", msg, sizeof(msg)) && g_profile_name == "Olusen Bg", "spaces trimmed");
        Check(std::string(ps4_username_value()) == "Olusen Bg", "row value updated");
        Check(ps4_username_apply("ABCDEFGHIJKLMN", msg, sizeof(msg)) && g_profile_name == "ABCDEFGHIJ", "cut to 10 characters");
        Check(ps4_username_apply("\xc3\x84\xc3\x84\xc3\x84\xc3\x84\xc3\x84\xc3\x84\xc3\x84\xc3\x84\xc3\x84\xc3\x84\xc3\x84\xc3\x84", msg, sizeof(msg)) &&
                  g_profile_name.size() == 20,
              "10 characters, not bytes (UTF-8)");
        Check(!ps4_username_apply("    ", msg, sizeof(msg)) && g_profile_name.size() == 20 &&
                  std::string(msg).find("empty") != std::string::npos,
              "empty name refused");
        g_profile_set_fails = true;
        Check(!ps4_username_apply("Fails", msg, sizeof(msg)) && std::string(msg).find("couldn't be saved") != std::string::npos,
              "save failure reported");
        g_profile_set_fails = false;
        ps4_username_settings_action(false); // no keyboard on a computer: a toast, nothing open
        Check(!ps4_username_poll(0), "no keyboard: nothing waits");
        // Remote testing: never the keyboard; username-test's first line is the typed text.
        remove("/data/switch-emu/username-test");
        g_profile_name = "Before";
        ps4_username_settings_action(true);
        Check(g_profile_name == "Before" && !ps4_username_poll(0), "remote testing, no username-test: nothing changes, nothing waits");
        const auto remote_typed = [](const char* text) {
            if (FILE* f = ::fopen((g_root + "/data/switch-emu/username-test").c_str(), "w")) {
                fputs(text, f);
                ::fclose(f);
            }
            ps4_username_settings_action(true);
        };
        remote_typed("  Remote Bob  \nsecond line\n");
        Check(g_profile_name == "Remote Bob" && !ps4_username_poll(0), "remote testing: username-test's first line, trimmed");
        remote_typed("ABCDEFGHIJKLMN\n");
        Check(g_profile_name == "ABCDEFGHIJ", "remote testing: cut to 10 characters");
        remote_typed("   \n");
        Check(g_profile_name == "ABCDEFGHIJ", "remote testing: empty refused");
        remote_typed("");
        Check(g_profile_name == "ABCDEFGHIJ", "remote testing: empty file refused");
        remove("/data/switch-emu/username-test");
        remove("/data/switch-emu/username-set");
        g_profile_name = "Eden";
    }

    printf("\nH. 0.8.0 (agent H): failed-load page, unreadable files in the library, USB drive\n");
    {
        Check(ps4_load_error_kind(7 + 12) == kLoadErrorDamaged, "loader error 12 (bad NCA header): damaged file");
        Check(ps4_load_error_kind(2) == kLoadErrorDamaged, "no loader for the file: damaged file");
        Check(ps4_load_error_kind(7 + 18) == kLoadErrorKeys && ps4_load_error_kind(7 + 13) == kLoadErrorKeys,
              "title key / prod.keys missing: keys");
        Check(ps4_load_error_kind(3) == kLoadErrorFirmware, "system files missing: firmware");
        Check(ps4_load_error_kind(7 + 31) == kLoadErrorOther && ps4_load_error_kind(6) == kLoadErrorOther,
              "32-bit game, unknown: other");
        Ps4LoadErrorText t = ps4_load_error_text("19 Odyssey.nsp", "Super Mario Odyssey", true);
        Check(t.title == "This game file couldn't be read" &&
                  t.body.find("It may be damaged or incomplete - copy it again.") != std::string::npos &&
                  t.detail.find("File: Odyssey.nsp  -  Error 12 (bad NCA header)") != std::string::npos,
              "damaged: the copy-again page, file and error 12 shown");
        Check(ps4_load_error_text("19 Odyssey.nsp", "", false).title == "Keys missing or don't match",
              "bad header without prod.keys: the keys page instead");
        t = ps4_load_error_text("25 X.nsp", "X", true);
        Check(t.body.find("Setup check") != std::string::npos, "keys page points to the setup check");
        Check(ps4_load_error_text("3 X.nsp", "X", true).title == "Firmware missing", "firmware page");
        t = ps4_load_error_text("38 X.nsp", "X", true);
        Check(t.title == "The game couldn't be started" && t.body.find("Error 31") != std::string::npos,
              "other: the error number shown");

        const std::string broken = "/data/switch-emu/games/Broken Copy.nsp";
        if (FILE* f = ::fopen((g_root + broken).c_str(), "w")) {
            fputs("PFS0 truncated", f);
            ::fclose(f);
        }
        Check(!ps4_library_unreadable("Broken Copy.nsp"), "not marked before the scan");
        ps4_library_note_read(broken.c_str(), false);
        Check(Exists("/data/switch-emu/titles/Broken Copy.nsp.bad") && ps4_library_unreadable("Broken Copy.nsp"),
              "the scan marks it unreadable");
        if (FILE* f = ::fopen((g_root + broken).c_str(), "w")) {
            fputs("PFS0 copied again, now longer", f);
            ::fclose(f);
        }
        Check(!ps4_library_unreadable("Broken Copy.nsp"), "copied again (other size): read again");
        ps4_library_note_read(broken.c_str(), false);
        ps4_library_note_read(broken.c_str(), true);
        Check(!Exists("/data/switch-emu/titles/Broken Copy.nsp.bad"), "readable: the mark goes");
        ps4_library_note_read("/data/switch-emu/games/gpu-test.nro", false);
        Check(!Exists("/data/switch-emu/titles/gpu-test.nro.bad"), "homebrew is never marked");

        g_noted = false;
        remove("/data/switch-emu/error-pending");
        ps4_load_error_note(7 + 12, broken.c_str());
        Check(Read("/data/switch-emu/error-pending").find("kind load") != std::string::npos &&
                  Read("/data/switch-emu/error-pending").find("what 19 Broken Copy.nsp") != std::string::npos,
              "a failed load leaves a note (kind load)");
        Check(ps4_library_unreadable("Broken Copy.nsp"), "a damaged file that failed to load is marked too");
        g_pages_shown.clear();
        Script({X, X});
        ps4_menu_run();
        Check(!g_pages_shown.empty() && g_pages_shown[0] == "This game file couldn't be read",
              "the launcher shows the copy-again page");
        Check(!Exists("/data/switch-emu/error-pending"), "the note is read once");
        remove(broken.c_str());
        remove("/data/switch-emu/titles/Broken Copy.nsp.bad");
        Check(ps4_usb_find("Omni-Station-test", false).empty(), "no USB drive on this computer: \"\" (traced)");
    }

    printf("\nV. Editions, Dev mode, tester ID, beta expiry (0.8.0 agent F)\n");
    {
        const auto has = [](const char* label) {
            return std::find(g_setting_labels.begin(), g_setting_labels.end(), label) != g_setting_labels.end();
        };
        const auto value = [](const char* label) {
            for (size_t i = 0; i < g_setting_labels.size(); i++)
                if (g_setting_labels[i] == label)
                    return g_setting_values[i];
            return std::string("(no row)");
        };
        const auto write = [](const std::string& path, const std::string& text) {
            if (FILE* f = ::fopen((g_root + path).c_str(), "w")) {
                fputs(text.c_str(), f);
                ::fclose(f);
            }
        };
        ps4dev::g_run = ps4dev::Running{}; // the installed program (no version.txt on a computer: below 1.0.0)
        ps4edition::g_edition_file = "/data/switch-emu/test-edition.txt";
        remove("/data/switch-emu/dev-mode-off");
        remove("/data/switch-emu/dev-mode-on");
        remove("/data/switch-emu/tester-mode-off");
        remove("/data/switch-emu/remote");
        ps4edition::Reset();
        Check(!ps4_edition_public() && std::string(ps4_edition_line()) == "tester" &&
                  std::string(ps4_edition_suffix()) == " (tester)" && ps4_dev_mode(),
              "no edition.txt: tester edition, no ID, Dev mode on");
        tester::g_enabled = -1;
        Check(ps4_tester_enabled(), "...tester mode on");
        // Tester edition with an ID: Settings shows Dev mode (on), the Tester rows and the ID.
        // R1 R1, Down x5 (Tools), Cross (Install), Down x6 (Dev mode), Cross (off), L1 L1, Cross.
        write("/data/switch-emu/test-edition.txt", "tester\nid TOREX\n");
        ps4edition::Reset();
        Check(std::string(ps4_edition_line()) == "tester, tester ID TOREX" &&
                  std::string(ps4_edition_tester_id()) == "TOREX",
              "edition.txt with an ID: \"tester, tester ID TOREX\"");
        Chosen("Puzzle Party.nsp");
        Played("Puzzle Party.nsp", 9500);
        Script({R1, R1, Down, Down, Down, Down, Down, X, Down, Down, Down, Down, Down, Down, X, L1, L1, X});
        ps4_menu_run();
        Check(g_setting_labels.size() > size_t(g_row) && g_setting_labels[size_t(g_row)] == "Dev mode",
              "the Dev mode row stays selected after switching it");
        Check(value("Dev mode") == "Off" && Exists("/data/switch-emu/dev-mode-off"), "Dev mode off: dev-mode-off written");
        Check(!has("Tester mode") && !has("Copy tester folder to USB") && !has("Remote testing") &&
                  !has("Run all benchmarks") && !has("Dev build"),
              "Dev mode off: the testing rows are hidden");
        Check(has("Back up saves to USB") && has("Check for updates") && has("Setup check"),
              "...saves, updater and setup check stay");
        Check(value("Tester ID") == "TOREX", "About: Tester ID TOREX");
        Check(!ps4_tester_enabled(), "Dev mode off: tester mode off");
        ps4_dev_mode_set(true);
        Check(!Exists("/data/switch-emu/dev-mode-off") && ps4_tester_enabled(), "Dev mode on again: tester mode back");
        // Public edition: Dev mode off by default, no ID, no "(tester)".
        write("/data/switch-emu/test-edition.txt", "public\nid IGNORED\n");
        ps4edition::Reset();
        Check(ps4_edition_public() && std::string(ps4_edition_tester_id()).empty() &&
                  std::string(ps4_edition_suffix()).empty() && !ps4_dev_mode() && !ps4_tester_enabled(),
              "public: no ID, no suffix, Dev mode and tester mode off");
        Check(std::string(ps4_dev_version()).find("(tester)") == std::string::npos, "public: no \"(tester)\" in the version");
        Chosen("Puzzle Party.nsp");
        Played("Puzzle Party.nsp", 9600);
        // R1 R1, Down x5 (Tools), Cross (Install), Down x3 (Dev mode: the testing rows are hidden), Cross (on).
        Script({R1, R1, Down, Down, Down, Down, Down, X, Down, Down, Down, X, L1, L1, X});
        ps4_menu_run();
        Check(Exists("/data/switch-emu/dev-mode-on") && value("Dev mode") == "On" && has("Tester mode") &&
                  !has("Tester ID"),
              "public: Dev mode on (dev-mode-on) shows the Tester rows; no Tester ID row");
        ps4_dev_mode_set(false);
        Check(!Exists("/data/switch-emu/dev-mode-on") && !ps4_dev_mode(), "public: Dev mode off removes dev-mode-on");
        // Beta expiry (tester edition only): the test date stands in for today.
        ps4dev::g_run.restarted = false; // started from the home screen
        Check(!ps4_beta_expired(), "public: never expires");
        write("/data/switch-emu/test-edition.txt", "tester\n");
        write("/data/switch-emu/expiry-test-date", "2026-12-24\n");
        ps4edition::Reset();
        Check(!ps4_beta_expired() && !ps4_beta_notice_tick(0, false), "tester, 2026-12-24: still running, no message");
        write("/data/switch-emu/expiry-test-date", "2026-12-25\n");
        ps4edition::Reset();
        Check(ps4_beta_expired(), "tester, 2026-12-25: ended");
        Check(ps4_beta_notice_tick(0, false) && g_dlg_title == "Thank you for testing!" &&
                  g_dlg_body.find("This beta has ended - get Omni-Station 1.0.0 from github.com/OlusenBg/Omni-Station") == 0 &&
                  g_dlg_confirm == "Continue",
              "the \"beta has ended\" message shows (Cross: Continue)");
        Check(ps4_beta_notice_tick(0, false) && ps4_beta_notice_tick(X, false) && g_dlg_title.empty() &&
                  !ps4_beta_notice_tick(0, false),
              "Cross closes it; not again in this run");
        ps4edition::Reset();
        ps4dev::g_run.restarted = true;
        Check(!ps4_beta_notice_tick(0, false), "restarted by the app (back from a game): no message");
        ps4edition::Reset();
        ps4dev::g_run.restarted = false;
        remove("/data/switch-emu/expiry-test-date");
        const bool by_clock = ps4_beta_expired();
        ps4edition::Reset();
        write("/data/switch-emu/expiry-test-date", "soon\n");
        Check(ps4_beta_expired() == by_clock, "a bad test date is ignored (the PS4 clock decides)");
        write("/data/switch-emu/expiry-test-date", "2026-12-01\n"); // (back to the tests' fixed date)
        remove("/data/switch-emu/test-edition.txt");
        ps4dev::g_run.restarted = true;
        ps4edition::Reset();
    }

    printf("30. First-boot setup (0.9.0): language -> name -> games page -> Setup check, once\n");
    {
        ps4_tester_set_enabled(false); // (no tester review in the way)
        remove("/data/switch-emu/first-boot-done");
        g_firstboot_steps.clear();
        g_pages_shown.clear();
        // Cross: language (English) -> name; Cross -> the games page; Cross: Setup check; Cross
        // closes it; Cross starts the first game.
        Script({X, X, X, X, X});
        ps4_menu_run();
        Check(g_firstboot_steps == std::vector<int>({0, 1, 2, -1}), "shown: language, name, games page, then closed");
        Check(Exists("/data/switch-emu/first-boot-done"), "first-boot-done written");
        Check(Read("/data/switch-emu/language.txt") == "en\n", "the language saved (en)");
        Check(!g_pages_shown.empty() && g_pages_shown.back() == "Everything is set up" ||
                  (!g_pages_shown.empty() && g_pages_shown.back() == "A few things are missing"),
              "it ends on the Setup check page");
        g_firstboot_steps.clear();
        Script({X});
        ps4_menu_run();
        Check(g_firstboot_steps.empty(), "not again at the next start");
        // Skipped (Circle on the first page), and kept away from a running remote script.
        remove("/data/switch-emu/first-boot-done");
        Script({Cir, X});
        ps4_menu_run();
        Check(Exists("/data/switch-emu/first-boot-done") && Read("/data/switch-emu/first-boot-done").find("skipped") != std::string::npos,
              "Circle skips it (marked done)");
        remove("/data/switch-emu/first-boot-done");
        Check(ps4_firstboot_wanted(false), "wanted when not done");
        ::mkdir((g_root + "/data/switch-emu/remote").c_str(), 0777);
        Touch("/data/switch-emu/remote/active.txt");
        Check(!ps4_firstboot_wanted(true), "not while a remote script runs");
        Touch("/data/switch-emu/first-boot-test");
        Check(ps4_firstboot_wanted(true), "first-boot-test shows it anyway");
        remove("/data/switch-emu/first-boot-test");
        remove("/data/switch-emu/remote/active.txt");
        Touch("/data/switch-emu/first-boot-done");
    }

    printf("31. Diagnosis reports (1.1.0): consent popup, a crash and a slow session queued and sent, scrubbing, No\n");
    {
        const auto write = [](const std::string& p, const std::string& text) {
            if (FILE* f = ::fopen((g_root + p).c_str(), "w")) {
                fputs(text.c_str(), f);
                ::fclose(f);
            }
        };
        const auto restart = [] { // a new start of the app
            diag::g_started = false, diag::g_loaded = false, diag::g_popup_done = false, diag::g_popup_shown = false;
        };
        const auto reports = [] {
            int n = 0;
            if (DIR* d = ::opendir((g_root + "/data/switch-emu/reports").c_str())) {
                while (dirent* e = readdir(d))
                    n += e->d_name[0] == 'r';
                closedir(d);
            }
            return n;
        };
        diag::g_diag_sync = true;
        ::mkdir((g_root + "/data/switch-emu/logs").c_str(), 0777);
        g_profile_name = "Kimberly";
        username::g_value_loaded = false; // (the name is cached)
        // Not chosen yet: the popup, Cross = Yes please.
        remove("/data/switch-emu/diagnosis.txt");
        restart();
        g_dlg_title.clear();
        Script({X, X});
        ps4_menu_run();
        Check(Read("/data/switch-emu/diagnosis.txt").find("consent yes") != std::string::npos, "Yes saved");
        const std::string state = Read("/data/switch-emu/diagnosis.txt");
        const size_t inst = state.find("install ");
        Check(inst != std::string::npos && state.size() >= inst + 8 + 32, "a random install ID made");
        Check(ps4_diagnosis_choice() == 1, "choice reads yes");
        // A crashed game run, then the next start sends its report (file:// test URL).
        std::string trace = "[   0.300] [int 1 KiB] username: 0.8.0 auto name on, profile name \"Kimberly\"\n"
                            "[   8.000] [int 1 KiB] diagnosis: game 0100000000010000 version 1.3.0 title Super Mario Odyssey\n"
                            "[  11.000] [int 1 KiB] saves: user 5a17c0de-1234-4abc-8def-0123456789ab, existing save at /data/x\n";
        for (int i = 0; i < 30; i++)
            trace += "[  " + std::to_string(20 + 5 * i) + ".000] [int 1 KiB] perf: game 30.0 fps, emulation speed 100%\n";
        trace += "[ 200.000] [int 1 KiB] net: connected to 10.0.0.42 from aa:bb:cc:dd:ee:ff as Kimberly\n"
                 "[ 200.100] [int 1 KiB] save dir 715F6E856C9C58253FA3244EA37BB33E, path /user/home/1a2b3c4d/x, jit 0x1020a15300\n"
                 "crashed (see crash.log)\n";
        write("/data/switch-emu/logs/boot-trace.prev.log", trace);
        write("/data/switch-emu/logs/crash.log", "\n=== signal 11 (code 1), fault address 0x10, thread old\nrip 0x1 elf 0x2\n"
                                                 "\n=== signal 11 (code 2), fault address 0x0, thread GPU\n"
                                                 "rip 0x8001234 elf 0x401234, rsp 0x7ee000000, text at 0x400000\n"
                                                 "rdi 0x1  rsi 0x2  rdx 0x3  rcx 0x4\ncode addresses on the stack (elf):\n"
                                                 "  [rsp+0x8] 0x401111\n  [rsp+0x10] 0x402222\n");
        write("/data/switch-emu/diagnosis-test-url", "file:///data/switch-emu/sent.json\n");
        restart();
        Script({X});
        ps4_menu_run();
        std::string sent = Read("/data/switch-emu/sent.json");
        Check(sent.find("\"kind\": \"crash\"") != std::string::npos, "crash report sent");
        Check(sent.find("\"game\": \"Super Mario Odyssey\"") != std::string::npos &&
                  sent.find("\"title_id\": \"0100000000010000\"") != std::string::npos &&
                  sent.find("\"game_version\": \"1.3.0\"") != std::string::npos,
              "game, title ID and version in it");
        Check(sent.find("\"model\": \"PS4 Pro\"") != std::string::npos, "model (this test's console is a Pro)");
        Check(sent.find("\"avg_fps\": 30.0") != std::string::npos, "average fps in it");
        Check(sent.find("fault address 0x0, thread GPU") != std::string::npos && sent.find("0x402222") != std::string::npos &&
                  sent.find("thread old") == std::string::npos && sent.find("rdi 0x1") == std::string::npos,
              "crash summary: the last entry, without registers");
        Check(sent.find("Kimberly") == std::string::npos && sent.find("192.168") == std::string::npos &&
                  sent.find("aa:bb") == std::string::npos && sent.find("5a17c0de") == std::string::npos &&
                  sent.find("715F6E85") == std::string::npos && sent.find("1a2b3c4d") == std::string::npos,
              "scrubbed: no names, IPs, MACs, user / save / home IDs");
        Check(sent.find("<ip>") != std::string::npos && sent.find("<mac>") != std::string::npos &&
                  sent.find("<user>") != std::string::npos && sent.find("0x1020a15300") != std::string::npos &&
                  sent.find("[line removed]") != std::string::npos,
              "scrub markers there, code addresses kept");
        Check(reports() == 0, "the queue is empty after sending");
        // The same run isn't reported twice.
        remove("/data/switch-emu/sent.json");
        restart();
        Script({X});
        ps4_menu_run();
        Check(!Exists("/data/switch-emu/sent.json"), "the same run isn't reported again");
        // A slow session: 70 perf lines (almost 6 minutes of frames) at 10 fps, no crash.
        trace = "[   8.000] [int 1 KiB] diagnosis: game 0100F2C0115B6000 version 1.2.1 title Slow Game\n";
        for (int i = 0; i < 70; i++)
            trace += "[  " + std::to_string(20 + 5 * i) + ".000] [int 1 KiB] perf: game 10.0 fps, emulation speed 100%\n";
        write("/data/switch-emu/logs/boot-trace.prev.log", trace);
        restart();
        Script({X});
        ps4_menu_run();
        sent = Read("/data/switch-emu/sent.json");
        Check(sent.find("\"kind\": \"slow\"") != std::string::npos && sent.find("\"minutes\": 5") != std::string::npos &&
                  sent.find("\"crash\": \"\"") != std::string::npos,
              "slow session (10 fps, 5+ min) sent");
        // Slow but short (2 minutes): nothing.
        remove("/data/switch-emu/sent.json");
        trace = "[   8.000] [int 1 KiB] diagnosis: game 0100F2C0115B6000 version 1.2.1 title Slow Game\n";
        for (int i = 0; i < 24; i++)
            trace += "[  " + std::to_string(20 + 5 * i) + ".000] [int 1 KiB] perf: game 9.0 fps\n";
        write("/data/switch-emu/logs/boot-trace.prev.log", trace);
        restart();
        Script({X});
        ps4_menu_run();
        Check(!Exists("/data/switch-emu/sent.json") && reports() == 0, "a short slow session: no report");
        // No connection: kept, five tries, then dropped.
        write("/data/switch-emu/diagnosis-test-url", "file:///data/switch-emu/no-such-dir/sent.json\n");
        write("/data/switch-emu/logs/boot-trace.prev.log", trace + "crashed (see crash.log)\n");
        restart();
        Script({X});
        ps4_menu_run();
        Check(reports() == 1, "not sent: kept for the next start");
        for (int i = 0; i < 4; i++) {
            restart();
            Script({X});
            ps4_menu_run();
        }
        Check(reports() == 1, "still kept after 5 tries");
        restart();
        Script({X});
        ps4_menu_run();
        Check(reports() == 0, "dropped at the 6th start (5 tries)");
        // The queue's cap.
        for (int i = 0; i < 12; i++)
            write("/data/switch-emu/reports/r000000000" + std::to_string(i % 10) + "-00" + std::to_string(i) + ".t0.json", "{}");
        write("/data/switch-emu/logs/boot-trace.prev.log", trace + "crashed (see crash.log)\n\n");
        {
            std::lock_guard lock(diag::g_mutex);
            diag::TrimQueueLocked();
        }
        Check(reports() == diag::kMaxQueued, "the queue keeps at most 8 reports");
        // No: the queue and the install ID go, and nothing is written or sent after.
        ps4_diagnosis_set_choice(false);
        Check(Read("/data/switch-emu/diagnosis.txt") == "consent no\n", "No: only the choice is kept");
        Check(reports() == 0, "No: the queue is deleted");
        write("/data/switch-emu/diagnosis-test-url", "file:///data/switch-emu/sent.json\n");
        write("/data/switch-emu/logs/boot-trace.prev.log", trace + "crashed (see crash.log)\n\n\n");
        restart();
        g_dlg_title.clear();
        Script({X});
        ps4_menu_run();
        Check(!Exists("/data/switch-emu/sent.json") && reports() == 0 && g_dlg_title.empty(),
              "No: no popup, nothing queued or sent");
        Check(Read("/data/switch-emu/diagnosis.txt") == "consent no\n", "No: diagnosis.txt unchanged");
        // Not chosen, Circle = No thank you; a remote script keeps the popup away.
        remove("/data/switch-emu/diagnosis.txt");
        restart();
        Script({Cir, X});
        ps4_menu_run();
        Check(Read("/data/switch-emu/diagnosis.txt") == "consent no\n", "Circle: No thank you");
        remove("/data/switch-emu/diagnosis.txt");
        restart();
        ::mkdir((g_root + "/data/switch-emu/remote").c_str(), 0777);
        Touch("/data/switch-emu/remote/active.txt");
        ps4_diagnosis_launcher_start(true);
        Check(!ps4_diagnosis_tick(0) && !Exists("/data/switch-emu/diagnosis.txt"), "not while a remote script runs");
        remove("/data/switch-emu/remote/active.txt");
        remove("/data/switch-emu/diagnosis-test-url");
        write("/data/switch-emu/diagnosis.txt", "consent no\n");
        restart();
        g_profile_name = "Eden";
        username::g_value_loaded = false;
    }

    printf("\n%s (%s)\n", g_failures ? "FAILED" : "all passed", g_root.c_str());
    return g_failures ? 1 : 0;
}
