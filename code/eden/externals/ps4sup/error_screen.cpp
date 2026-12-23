// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.7.0 (agent C): error screens and the first-run setup guide - see error_screen.h.

#include "error_screen.h"
#include "ps4_text.h" // 0.9.0 (agent Y)
#include "load_error.h" // 0.8.0 (agent H): the failed-load page
#include "ps4_username.h" // 0.8.0 (agent G): the name games use, on the setup page

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

extern "C" {
void ps4_boot_trace(const char* stage);
// Optional parts (weak: absent in host test tools, or the feature isn't linked).
__attribute__((weak)) const char* ps4_launcher_loading_title(); // status_screen.cpp
__attribute__((weak)) unsigned ps4_heap_failures();             // dps4/ps4_runtime.cpp
// vk_swapchain.cpp: the frozen-game page goes over the game's last picture.
__attribute__((weak)) bool ps4_swapchain_overlay_begin_nowait();
__attribute__((weak)) void ps4_swapchain_overlay_draw(void (*draw)(uint32_t*, const uint32_t*, int, void*), void* ctx);
__attribute__((weak)) void ps4_swapchain_overlay_end();
__attribute__((weak)) unsigned long long ps4_swapchain_flip_count();
// 0.9.0 (agent AC): a GPU hang - the overlay without any wait for the GPU (vk_swapchain.cpp), and how
// long the GPU has had work and finished none of it (sampler.cpp's watchdog).
__attribute__((weak)) bool ps4_swapchain_overlay_begin_gpu_hung();
__attribute__((weak)) unsigned ps4_gpu_hang_seconds();
}

namespace {

constexpr const char* kNote = "/data/switch-emu/error-pending";
constexpr const char* kSetupMemo = "/data/switch-emu/setup-guide-shown";
constexpr const char* kSaveDir = "/data/switch-emu/nand/user/save";
constexpr const char* kLauncherPrefs = "/data/switch-emu/launcher.txt";
constexpr uint32_t kPadCross = 0x4000, kPadCircle = 0x2000; // OrbisPad bits (the launcher's)

void Trace(const std::string& text) {
    ps4_boot_trace(("error screen: " + text).c_str());
}

// Off switches (stat once, cached; a trace line says which way it went).
bool FlagOff(const char* name, int& cache) {
    if (cache < 0) {
        struct stat st;
        const std::string path = std::string("/data/switch-emu/") + name;
        cache = stat(path.c_str(), &st) == 0 ? 1 : 0;
        Trace(std::string(name[0] == 'e' ? "error pages" : name[0] == 'f' ? "frozen-game page" : "setup guide") +
              (cache ? " OFF (" : " on (off switch ") + name + ")");
    }
    return cache == 1;
}
int g_error_off = -1, g_freeze_off = -1, g_setup_off = -1;

// --- the note a crash leaves (system calls only: crashlog.cpp's signal handler) ------------------

std::atomic<bool> g_noted{false};

void Put(char*& p, const char* end, const char* s) {
    while (s && *s && p < end - 1) {
        const char c = *s++;
        *p++ = (c == '\n' || c == '\r') ? ' ' : c;
    }
}
void PutLine(char*& p, const char* end, const char* key, const char* value) {
    Put(p, end, key);
    Put(p, end, " ");
    Put(p, end, value);
    if (p < end - 1)
        *p++ = '\n';
}
void PutNumber(char* out, long long v) {
    char digits[24];
    int n = 0;
    const bool negative = v < 0;
    unsigned long long u = negative ? 0ull - (unsigned long long)v : (unsigned long long)v;
    do {
        digits[n++] = char('0' + u % 10);
        u /= 10;
    } while (u && n < 22);
    if (negative)
        digits[n++] = '-';
    for (int i = 0; i < n; i++)
        out[i] = digits[n - 1 - i];
    out[n] = 0;
}

void WriteNote(const char* kind, const char* what, bool shown) {
    if (g_noted.exchange(true))
        return; // the first note of a process wins (terminate -> abort -> SIGABRT)
    char buf[640];
    char* p = buf;
    const char* end = buf + sizeof(buf);
    char number[24];
    PutLine(p, end, "kind", kind);
    PutLine(p, end, "shown", shown ? "1" : "0");
    PutNumber(number, (long long)time(nullptr));
    PutLine(p, end, "time", number);
    PutLine(p, end, "game", ps4_launcher_loading_title ? ps4_launcher_loading_title() : "");
    PutLine(p, end, "what", what);
    const int fd = open(kNote, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0)
        return;
    const char* q = buf;
    while (q < p) {
        const ssize_t n = write(fd, q, size_t(p - q));
        if (n <= 0)
            break;
        q += n;
    }
    close(fd);
}

// Out of memory: the heap refused an allocation in this run (a crash after that is almost
// always its consequence), or the exception was std::bad_alloc.
const char* CrashKind(const char* message) {
    if (message && (strstr(message, "bad_alloc") || strstr(message, "bad_array_new_length")))
        return "oom";
    if (ps4_heap_failures && ps4_heap_failures() > 0)
        return "oom";
    return "crash";
}

// --- the launcher's pages ---------------------------------------------------------------------

struct Note {
    std::string kind, game, what;
    long long time = 0;
    bool shown = false;
};

bool ReadNote(Note& note) {
    FILE* f = fopen(kNote, "r");
    if (!f)
        return false;
    char line[400];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        char* value = strchr(line, ' ');
        if (!value)
            continue;
        *value++ = 0;
        if (strcmp(line, "kind") == 0)
            note.kind = value;
        else if (strcmp(line, "game") == 0)
            note.game = value;
        else if (strcmp(line, "what") == 0)
            note.what = value;
        else if (strcmp(line, "time") == 0)
            note.time = atoll(value);
        else if (strcmp(line, "shown") == 0)
            note.shown = atoi(value) != 0;
    }
    fclose(f);
    remove(kNote); // read once: a launcher that crashes while showing it doesn't loop
    return !note.kind.empty();
}

// Any save file written in [from, to] (seconds since 1970)? -1: couldn't look.
int SavedBetween(const std::string& dir, long long from, long long to, int depth, int& budget) {
    DIR* d = opendir(dir.c_str());
    if (!d)
        return depth == 0 ? -1 : 0;
    int found = 0;
    while (dirent* e = readdir(d)) {
        if (e->d_name[0] == '.' || --budget <= 0)
            continue;
        const std::string path = dir + "/" + e->d_name;
        struct stat st;
        if (stat(path.c_str(), &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth < 8 && SavedBetween(path, from, to, depth + 1, budget) == 1)
                found = 1;
        } else if ((long long)st.st_mtime >= from && (long long)st.st_mtime <= to) {
            found = 1;
        }
        if (found)
            break;
    }
    closedir(d);
    return found;
}

// What the page says about the game's saves. Saves are written in place (no journal), so a crash
// while the game writes one may damage it: say "safe" only if nothing was written just before.
std::string SaveLine(const Note& note) {
    if (note.game.empty())
        return "";
    int budget = 20000;
    const int saved = note.time > 0 ? SavedBetween(kSaveDir, note.time - 5, note.time + 2, 0, budget) : -1;
    Trace(std::string("save files written in the 5 s before the stop: ") +
          (saved == 1 ? "yes" : saved == 0 ? "no" : "couldn't look"));
    if (saved == 0)
        return Tr("Your saves are safe: the game wasn't saving when it stopped. Progress since your last save is lost.");
    if (saved == 1)
        return Tr("The game was saving just before it stopped, so its newest save may be damaged. If it doesn't "
                  "load and you made a save backup (Settings > Tools), copy that back.");
    return Tr("Progress since your last save is lost.");
}

// The page being shown: 0 none, 1 the error page, 2 the setup guide.
int g_err_stage = 0;
bool g_remote = false;
double g_shown_at = 0;
Note g_note;
bool g_setup_pending = false;
// Kept for the page (the status screen copies them, but keep them anyway while shown).
std::string g_err_title, g_err_body, g_err_detail;
std::string g_item_label[kPageMaxItems], g_item_text[kPageMaxItems];

double Now() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return double(ts.tv_sec) + double(ts.tv_nsec) / 1e9;
}

void ShowErrorPage(const Note& note) {
    Ps4Page page;
    page.icon = kPageIconError;
    page.heading = N_("SOMETHING WENT WRONG");
    if (note.kind == "load") { // 0.8.0 (agent H): the game couldn't be loaded (load_error.cpp)
        struct stat keys;
        const Ps4LoadErrorText t = ps4_load_error_text(note.what, note.game,
                                                       stat("/data/switch-emu/keys/prod.keys", &keys) == 0);
        static std::string heading;
        heading = t.heading;
        g_err_title = t.title, g_err_body = t.body, g_err_detail = t.detail;
        page.heading = heading.c_str();
        page.title = g_err_title.c_str();
        page.body = g_err_body.c_str();
        page.detail = g_err_detail.c_str();
        page.cross = N_("Back to the launcher");
        ps4_status_set_page(&page);
        g_err_stage = 1;
        g_shown_at = Now();
        Trace("failed-load page: " + g_err_title);
        return;
    }
    const std::string save = SaveLine(note);
    if (note.kind == "oom") {
        g_err_title = Tr("Out of memory");
        g_err_body = note.game.empty() ? std::string(Tr("Omni-Station ran out of memory and had to stop."))
                                       : TrF("Omni-Station ran out of memory in {} and had to stop the game.", note.game);
        if (!save.empty())
            g_err_body += "\n" + save;
        if (!note.game.empty())
            g_err_body += std::string("\n") + Tr("Big games can run short of memory on the PS4. Starting the game again often works.");
    } else if (note.game.empty()) {
        g_err_title = Tr("Omni-Station restarted");
        g_err_body = Tr("Omni-Station hit an error and had to restart.");
    } else {
        g_err_title = Tr("The game stopped");
        g_err_body = TrF("Omni-Station hit an error in {} and had to stop the game.", note.game);
        if (!save.empty())
            g_err_body += "\n" + save;
    }
    g_err_detail = Tr("The crash report is in /data/switch-emu/logs/crash.log, the log of that run in "
                      "logs/boot-trace.prev.log.\nPlease include both when you report this.");
    page.title = g_err_title.c_str();
    page.body = g_err_body.c_str();
    page.detail = g_err_detail.c_str();
    page.cross = N_("Back to the launcher");
    ps4_status_set_page(&page);
    g_err_stage = 1;
    g_shown_at = Now();
}

// The setup page: what was found and what is missing, and where each thing goes.
void ShowSetupPage(bool prod_keys, bool title_keys, int firmware_files, int games) {
    const bool all = prod_keys && firmware_files > 0 && games > 0;
    Ps4Page page;
    page.icon = kPageIconSetup;
    page.heading = N_("SETUP CHECK");
    g_err_title = all ? Tr("Everything is set up") : Tr("A few things are missing");
    g_err_body = all ? Tr("Keys, firmware and games were found. Have fun!")
                 : Tr("Omni-Station needs a few files from your own Switch. Copy them to the PS4 over FTP into the "
                      "folders below, then start Omni-Station again.");
    page.items = 4;
    g_item_label[0] = prod_keys ? Tr("prod.keys: found") : Tr("prod.keys: missing");
    g_item_text[0] = Tr("The keys from your own Switch. Put prod.keys in /data/switch-emu/keys/");
    g_item_label[1] = title_keys ? Tr("title.keys: found") : Tr("title.keys: missing (some games need it)");
    g_item_text[1] = Tr("From your own Switch too, next to prod.keys in /data/switch-emu/keys/");
    g_item_label[2] = firmware_files > 0 ? TrF("Firmware: found ({} files)", firmware_files)
                                         : std::string(Tr("Firmware: missing"));
    g_item_text[2] = Tr("Your Switch's firmware: its .nca files, loose, in /data/switch-emu/nand/system/Contents/registered/");
    g_item_label[3] = games > 0 ? TrF("Games: {} found", games) : std::string(Tr("Games: none yet"));
    g_item_text[3] = Tr("Your own games as .nsp or .xci files in /data/switch-emu/games/");
    const bool ok[4] = {prod_keys, title_keys, firmware_files > 0, games > 0};
    for (int i = 0; i < 4; i++) {
        page.item_label[i] = g_item_label[i].c_str();
        page.item_text[i] = g_item_text[i].c_str();
        page.item_ok[i] = ok[i];
    }
    g_err_detail = TrF("Games will call you {} (Settings > System > Username).", ps4_username_value()) + "\n" +
                   Tr("/data/switch-emu/README.txt explains every folder.") + "\n" +
                   Tr("Check again any time in Settings > System > Setup check.");
    page.title = g_err_title.c_str();
    page.body = g_err_body.c_str();
    page.detail = g_err_detail.c_str();
    page.cross = N_("OK");
    ps4_status_set_page(&page);
    g_err_stage = 2;
    g_shown_at = Now();
}

int g_setup_args[4] = {};
bool g_setup_held = false; // 0.9.0 (agent Y): ps4_error_setup_guide_hold

void AfterErrorPage() {
    if (ps4_tester_after_error) {
        Trace("tester mode hook (ps4_tester_after_error) for kind " + g_note.kind);
        ps4_tester_after_error(g_note.kind.c_str(), g_note.game.c_str());
    }
}

// Something missing: once per missing state (setup-guide-shown keeps the last one shown).
bool SetupGuideWanted(bool prod_keys, int firmware_files, int games) {
    const int missing = (prod_keys ? 0 : 1) | (firmware_files > 0 ? 0 : 4) | (games > 0 ? 0 : 8);
    int shown = -1;
    if (FILE* f = fopen(kSetupMemo, "r")) {
        if (fscanf(f, "missing %d", &shown) != 1)
            shown = -1;
        fclose(f);
    }
    if (missing == 0) {
        if (shown >= 0)
            remove(kSetupMemo); // all there now: a later gap shows the guide again
        return false;
    }
    if (missing == shown)
        return false;
    if (FILE* f = fopen(kSetupMemo, "w")) {
        fprintf(f, "missing %d\n", missing);
        fclose(f);
    }
    return true;
}

bool RemoteFromPrefs() {
    bool remote = false;
    if (FILE* f = fopen(kLauncherPrefs, "r")) {
        char key[32];
        int value = 0;
        while (fscanf(f, "%31s %d", key, &value) == 2)
            if (strcmp(key, "remote") == 0)
                remote = value != 0;
        fclose(f);
    }
    return remote;
}

// The frozen-game page (drawn into a swap image by the overlay).
struct FreezeDraw {
    const Ps4Page* page;
    bool ok;
};
void DrawFreeze(uint32_t* dst, const uint32_t*, int pitch, void* ctx) {
    auto* f = static_cast<FreezeDraw*>(ctx);
    f->ok = ps4_status_draw_page(dst, pitch, f->page);
}

} // namespace

extern "C" {

void ps4_error_note_signal(int sig) {
    char what[32] = "signal ";
    PutNumber(what + 7, sig);
    WriteNote(CrashKind(nullptr), what, false);
}

void ps4_error_note_exception(const char* message) {
    WriteNote(CrashKind(message), message, false);
}

// 0.8.0 (agent H): a game that couldn't be loaded (load_error.cpp); what = "<code> <file name>".
void ps4_error_note_load(const char* what) {
    WriteNote("load", what, false);
}

void ps4_error_pages_begin(bool remote, bool prod_keys, bool title_keys, int firmware_files, int games) {
    g_remote = remote;
    g_err_stage = 0;
    Note note;
    const bool have = ReadNote(note);
    const long long age = have ? (long long)time(nullptr) - note.time : 0;
    if (have)
        Trace("note from the last run: " + note.kind + " in \"" + note.game + "\" (" + note.what + "), " +
              std::to_string(age) + " s ago" + (note.shown ? ", already shown in game" : ""));
    g_note = note;
    if (have && !note.shown && age >= -60 && age <= 7 * 24 * 3600 && !FlagOff("error-screen-off", g_error_off))
        ShowErrorPage(note);
    else if (have)
        AfterErrorPage(); // seen already (the frozen-game page) or pages off: tester mode still gets it
    g_setup_args[0] = prod_keys, g_setup_args[1] = title_keys, g_setup_args[2] = firmware_files, g_setup_args[3] = games;
    g_setup_pending = !FlagOff("setup-guide-off", g_setup_off) && SetupGuideWanted(prod_keys, firmware_files, games);
    if (g_setup_pending && g_setup_held) { // 0.9.0 (agent Y): the first-boot setup shows it as its last step
        Trace("setup guide: held for the first-boot setup (it ends on the setup page)");
        g_setup_pending = false;
    }
    if (g_setup_pending)
        Trace("setup guide: something is missing (prod.keys " + std::to_string(prod_keys) + ", firmware files " +
              std::to_string(firmware_files) + ", games " + std::to_string(games) + ")");
    if (g_err_stage == 0 && g_setup_pending) {
        g_setup_pending = false;
        ShowSetupPage(prod_keys, title_keys, firmware_files, games);
    }
}

bool ps4_error_pages_input(uint32_t pressed) {
    if (g_err_stage == 0)
        return false;
    const bool timed_out = g_remote && Now() - g_shown_at >= 10.0; // remote testing: don't block the script
    if (!(pressed & (kPadCross | kPadCircle)) && !timed_out)
        return true;
    if (timed_out)
        Trace("page closed by itself (remote testing is on)");
    const int was = g_err_stage;
    g_err_stage = 0;
    ps4_status_set_page(nullptr);
    if (was == 1) {
        AfterErrorPage();
        if (g_setup_pending) {
            g_setup_pending = false;
            ShowSetupPage(g_setup_args[0], g_setup_args[1], g_setup_args[2], g_setup_args[3]);
        }
    }
    return true;
}

void ps4_error_setup_page(bool prod_keys, bool title_keys, int firmware_files, int games) {
    Trace("setup check opened from Settings");
    g_setup_pending = false;
    ShowSetupPage(prod_keys, title_keys, firmware_files, games);
}

void ps4_error_setup_guide_hold(bool hold) {
    g_setup_held = hold;
}

bool ps4_error_page_active() {
    return g_err_stage == 1;
}

int ps4_error_freeze_prompt(const Ps4FreezeIo* io) {
    if (!io || !io->buttons || FlagOff("error-screen-off", g_error_off) || FlagOff("freeze-screen-off", g_freeze_off))
        return 0;
    if (!ps4_swapchain_overlay_begin_nowait || !ps4_swapchain_overlay_draw || !ps4_swapchain_overlay_end) {
        Trace("frozen-game page: no overlay in this build");
        return 0;
    }
    const std::string game = ps4_launcher_loading_title && ps4_launcher_loading_title()[0]
                                 ? std::string(ps4_launcher_loading_title())
                                 : std::string(N_("The game"));
    Trace("no new frame for 20 s - frozen-game page for \"" + game + "\"");
    // 0.9.0 (agent AC): a real GPU hang (work submitted, none finished for 10 s): nothing may wait
    // for the GPU now - not the overlay, not the way out. Cross restarts into the launcher at once;
    // if the page can't be drawn, or nobody presses anything for 30 s, the same happens by itself
    // (the game can't recover from a GPU hang).
    const unsigned gpu_stuck = ps4_gpu_hang_seconds ? ps4_gpu_hang_seconds() : 0;
    const bool gpu_hung = gpu_stuck >= 10;
    const char* const kind = gpu_hung ? "freeze-gpu" : "freeze";
    const auto leave = [&](const char* why) {
        Trace(std::string("frozen game: back to the launcher (") + why + ")");
        WriteNote(kind, gpu_hung ? "GPU hang: no GPU work finished, left from the frozen-game page"
                                 : "no new frame for 20 s, left from the frozen-game page", true);
        if (io->restart_to_launcher)
            io->restart_to_launcher();
    };
    const auto hung_fallback = [&](const char* what) {
        Trace(std::string("frozen-game page: ") + what + " with the GPU hung - back to the launcher in 30 s");
        for (int i = 0; i < 30 * 60; i++) { // (the page isn't up: wait without it)
            if (io->heartbeat)
                io->heartbeat();
            usleep(16 * 1000);
        }
        leave("GPU hang, the page couldn't show, 30 s");
        return 0;
    };
    if (gpu_hung)
        Trace("frozen-game page: GPU hang (no GPU work finished for " + std::to_string(gpu_stuck) +
              " s) - the page and the way out don't wait for the GPU");
    if (gpu_hung ? !(ps4_swapchain_overlay_begin_gpu_hung && ps4_swapchain_overlay_begin_gpu_hung())
                 : !ps4_swapchain_overlay_begin_nowait()) {
        if (gpu_hung)
            return hung_fallback("no picture to draw over");
        Trace("frozen-game page: no picture to draw over");
        return 0;
    }
    const std::string body = TrF("{} hasn't shown a new picture for 20 seconds. It may still be loading, or it "
                                 "may be stuck.\nIf you go back to the launcher, progress since your last save is lost.",
                                 game == "The game" ? std::string(Tr("The game")) : game);
    Ps4Page page;
    page.icon = kPageIconFrozen;
    page.heading = N_("NOT RESPONDING");
    page.title = N_("The game seems frozen");
    page.body = body.c_str();
    page.detail = N_("What every thread was doing is in /data/switch-emu/logs/hang.log.");
    page.cross = N_("Back to the launcher");
    page.circle = N_("Keep waiting");
    FreezeDraw draw{&page, false};
    ps4_swapchain_overlay_draw(DrawFreeze, &draw);
    if (!draw.ok) {
        Trace("frozen-game page couldn't be drawn");
        ps4_swapchain_overlay_end();
        if (gpu_hung)
            return hung_fallback("the page couldn't be drawn");
        return 0;
    }
    const unsigned long long flips = ps4_swapchain_flip_count ? ps4_swapchain_flip_count() : 0;
    uint32_t previous = io->buttons(); // what's held already doesn't count
    const double start = Now();
    const double give_up = RemoteFromPrefs() ? 10.0 : gpu_hung ? 30.0 : 60.0; // remote testing: don't hold its script up
    for (;;) {
        if (io->heartbeat)
            io->heartbeat();
        usleep(16 * 1000);
        const uint32_t now = io->buttons();
        const uint32_t pressed = now & ~previous;
        previous = now;
        if (pressed & io->cross) {
            leave("Cross");
            ps4_swapchain_overlay_end(); // (only if the restart didn't happen)
            return 0;
        }
        if (gpu_hung && Now() - start >= give_up && !RemoteFromPrefs()) { // 0.9.0 (agent AC)
            leave("GPU hang, no press in 30 s");
            ps4_swapchain_overlay_end();
            return 0;
        }
        const char* why = (pressed & io->circle)                                          ? "keep waiting (Circle)"
                          : ps4_swapchain_flip_count && ps4_swapchain_flip_count() != flips ? "the game drew again"
                          : Now() - start >= give_up                                       ? "no press in time"
                          : io->poll && io->poll()                                         ? "remote testing"
                                                                                           : nullptr;
        if (why) {
            Trace(std::string("frozen-game page closed: ") + why);
            ps4_swapchain_overlay_end();
            return 0;
        }
    }
}

} // extern "C"
