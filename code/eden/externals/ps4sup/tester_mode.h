// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Tester mode (0.7.0) and save backups to USB. tester_mode.cpp keeps track of game sessions and
// saves a log and a review per session:
//   /data/switch-emu/tester/<Game-Name>/<YYYY-MM-DD h-mmam> <Game-Name>.log
//   /data/switch-emu/tester/<Game-Name>/<YYYY-MM-DD h-mmam> <Game-Name>.review.txt
// A game start writes /data/switch-emu/tester/session.txt (the "session open" marker); a clean end
// (quit to launcher, restart, the program exiting) adds an "end" line to it. The next launcher
// start finds it: with an end line the session was clean, without one the game crashed (or the
// app was closed). Either way the review screen shows first (tester_screen.inc draws it).
// On by default; off switch /data/switch-emu/tester-mode-off (Settings > Tester > Tester mode).
// The PS4 keyboard (sceImeDialog) for comments: off switch /data/switch-emu/tester-keyboard-off.

#pragma once

#include <cstdint>

// What the review / confirmation screen shows (status_screen.cpp via tester_screen.inc).
enum Ps4ReviewPage {
    kReviewStars = 0,    // choose 0-5 stars
    kReviewTyping = 1,   // the PS4 keyboard is open
    kReviewConfirm = 2,  // stars + comment, X saves
    kReviewMessage = 3,  // a modal message (a backup/restore question or "Copying...")
};
struct Ps4ReviewView {
    int page;               // Ps4ReviewPage
    const char* title;      // the game's
    const uint32_t* icon;   // kLauncherIconSize^2 or nullptr (must stay valid while shown)
    const char* detail;     // "Played for 12 min - today 1:20 pm"
    bool crashed;           // the session ended without returning to the launcher
    int stars;              // 0..5
    const char* comment;    // "" when none
    // kReviewMessage: a heading, a text and up to three button hints (Cross, Circle, Left/Right).
    const char* heading;
    const char* text;
    const char* cross;      // nullptr: no hint
    const char* circle;
    const char* arrows;
};

extern "C" {
// status_screen.cpp (tester_screen.inc): shows the review / message screen over the launcher, or
// hides it (nullptr). The strings are copied.
void ps4_review_show(const Ps4ReviewView* view);

// --- ps4_menu.cpp hooks ---
// Tester mode on (the off switch file, stat'ed once and cached; boot-trace line on/off).
bool ps4_tester_enabled();
void ps4_tester_set_enabled(bool on);
// Launcher start: a session that ended (or crashed) since: its logs are collected into its tester
// folder and its review is due. Returns the game's file name (for its icon), or nullptr. remote:
// remote testing is on (no keyboard: a script can't type).
const char* ps4_tester_prepare_review(bool remote);
// Then: shows the review screen (icon: the game's, may be nullptr; must stay valid).
void ps4_tester_show_review(const uint32_t* icon);
// Every launcher poll: true while the review (or a backup/restore screen) has the screen - the
// launcher then ignores the buttons (OrbisPad bits).
bool ps4_tester_review_poll(uint32_t pressed);
// A game is starting (file name in /data/switch-emu/games, its title): opens the session marker.
// A review still pending (e.g. remote testing launched a game) is saved as not reviewed first.
void ps4_tester_session_start(const char* file, const char* title);
// Home menu "Restart game": the same session goes on in the next process (its log so far is kept).
void ps4_tester_session_continue();
// A clean end of the game (before the app restarts into the launcher): how = "quit", "exited"...
void ps4_tester_session_end(const char* how);

// ps4_tester_after_error(kind, game): defined in tester_mode.cpp, declared (weak) in error_screen.h
// (agent C): its error page for the last session closed - kind "oom", "crash", "freeze" or "freeze-gpu" (0.9.0 agent AC: a GPU hang).

// Settings rows (the toast text is written to msg).
void ps4_tester_copy_to_usb(char* msg, int size);
// Save backup to USB: a dated copy of the saves; restore opens a screen (picked through
// ps4_tester_review_poll) listing the backups, newest first, and asks before overwriting.
void ps4_saves_backup_to_usb(char* msg, int size);
void ps4_saves_restore_from_usb(char* msg, int size);

// 0.8.0 (agent G): the PS4 keyboard for other screens (Settings > System > Username). open: false if
// it can't (PS4 only; tester-keyboard-off turns it off too). title/placeholder nullptr: the review's.
// poll: false while open; then true with ok (entered) and the text (UTF-8, cut to size).
bool ps4_keyboard_open(const char* initial, const char16_t* title, const char16_t* placeholder, int max_len);
bool ps4_keyboard_poll(bool* ok, char* text, int size);
// Closes an open keyboard (one that seems stuck); nothing if none is open.
void ps4_keyboard_close();
}
