// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.7.0 (agent C): error screens and the first-run setup guide.
//
// Instead of the app closing without a word:
//  - a crash, abort or uncaught exception (crashlog.cpp's handlers) leaves a note,
//    /data/switch-emu/error-pending (system calls only), and the app restarts into the launcher as
//    before; the launcher then shows a full page saying what happened (out of memory or an error),
//    in which game, whether the game was saving at that moment, and where the logs are.
//  - a game that drew frames and then shows nothing new for 20 s (yuzu.cpp's watchdog) gets a page
//    over its picture: Cross back to the launcher, Circle keep waiting.
//  - the first-run guide: missing keys, firmware or games get a page saying exactly what goes where
//    (once per missing state; again from Settings > System > Setup check).
// If anything here fails (no note, no picture), the app behaves as before.
// Flag files in /data/switch-emu (off switches): error-screen-off, freeze-screen-off, setup-guide-off.
//
// Tester mode (agent A) hook: ps4_tester_after_error (weak, below) is called in the launcher once
// the error page for a crashed / frozen session is closed (or at once if the page was already seen
// in game, the freeze case).

#pragma once

#include <cstdint>

// A full page (drawn by status_screen.cpp, error_page.inc). Strings are copied when set.
enum Ps4PageIcon { kPageIconError = 0, kPageIconFrozen = 1, kPageIconSetup = 2 };
constexpr int kPageMaxItems = 5;
struct Ps4Page {
    int icon = kPageIconError;
    const char* heading = nullptr; // small text above the title ("SOMETHING WENT WRONG")
    const char* title = nullptr;
    const char* body = nullptr;   // paragraphs, '\n' between them
    const char* detail = nullptr; // dim lines at the bottom ('\n' between): where the logs are
    const char* cross = nullptr;  // the Cross hint ("Back to the launcher"); nullptr: none
    const char* circle = nullptr; // the Circle hint; nullptr: none
    // A checklist (the setup guide): a dot (ok: white, else red), a label and a line of help.
    int items = 0;
    const char* item_label[kPageMaxItems] = {};
    const char* item_text[kPageMaxItems] = {};
    bool item_ok[kPageMaxItems] = {};
};

extern "C" {
// status_screen.cpp (error_page.inc): shown instead of the launcher while set; nullptr hides it.
void ps4_status_set_page(const Ps4Page* page);
// The same page drawn into a 1920x1080 image (pitch in pixels), e.g. a swap chain image in game.
// False if it couldn't be drawn (no memory for the scratch frame).
bool ps4_status_draw_page(uint32_t* dst, int pitch, const Ps4Page* page);

// --- error_screen.cpp ---
// crashlog.cpp's handlers (system calls only). The first note of a process wins.
void ps4_error_note_signal(int sig);
void ps4_error_note_exception(const char* message);
// 0.8.0 (agent H): a game that couldn't be loaded (load_error.cpp; not a signal handler).
void ps4_error_note_load(const char* what);
// The launcher (ps4_menu.cpp), once its loop is about to start: what the setup check found and
// whether remote testing is on (pages then close by themselves after 10 s). Shows the error page
// for a note left by the last run, then the setup guide if something is missing.
void ps4_error_pages_begin(bool remote, bool prod_keys, bool title_keys, int firmware_files, int games);
// The launcher's loop, every poll, with the newly pressed buttons (OrbisPad bits): true while a
// page shows (the press was for it; skip the rest of the loop).
bool ps4_error_pages_input(uint32_t pressed);
// Settings > System > Setup check: the setup page with the current state (shown even when all is found).
void ps4_error_setup_page(bool prod_keys, bool title_keys, int firmware_files, int games);
// 0.9.0 (agent Y): before ps4_error_pages_begin - the first-boot setup will run and ends on the setup
// page itself, so the automatic setup guide isn't shown this time.
void ps4_error_setup_guide_hold(bool hold);
// True while an error page is pending or shows in the launcher (tester mode waits for it).
bool ps4_error_page_active();

// yuzu.cpp's main loop: the game drew frames, then nothing for 20 s. Shows the frozen-game page
// over its picture and waits: Cross - back to the launcher (doesn't return); Circle - returns 0
// (keep waiting). Also returns 0 if the page can't be shown, when the game draws again, after
// 60 s without a press, or when poll() returns true (remote testing wants the main loop).
struct Ps4FreezeIo {
    uint32_t (*buttons)();         // pumps events; the buttons held now
    uint32_t cross, circle;        // their bits in buttons()
    void (*heartbeat)();           // the hang watchdog's (a waiting page isn't a hang)
    bool (*poll)();                // nullptr, or true: give the main loop back now
    void (*restart_to_launcher)(); // doesn't return
};
int ps4_error_freeze_prompt(const Ps4FreezeIo* io);

// Agent A (tester mode) defines this; weak here. kind: "oom", "crash", "freeze" or "freeze-gpu" (0.9.0 agent AC: a GPU hang); game: its title
// ("" if none). Called on the launcher's thread from inside its loop, after the error page closed.
// It may show its own screen before returning.
__attribute__((weak)) void ps4_tester_after_error(const char* kind, const char* game);
}
