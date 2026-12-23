// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Remote testing (Settings > Tools > Remote testing): a PC on the network drives the app through
// files under /data/switch-emu/remote/ (GoldHEN's FTP server moves them). The PC uploads cmd.txt,
// a line-based script; the app runs it - starting games, pressing buttons, taking screenshots -
// and reports in status.txt and log.txt. The script survives the app's restarts (a game started
// from a game, "quit", "restart"): its place is kept in state.txt. See docs/DEVELOPMENT.md.

#pragma once

#include <cstdint>

// Where the app is, for the script runner.
enum Ps4RemoteContext {
    kRemoteUnknown = 0,  // starting up
    kRemoteLauncher = 1, // the launcher shows (ps4_menu_run's loop)
    kRemoteBooting = 2,  // ps4_menu_run returned: a program is loading
    kRemoteGame = 3,     // the game's controllers are set up (ps4_remote_attach_game)
};

// Player 1's injected state: buttons as 1 << Switch button (the virtual gamepad's numbering: A B X Y
// LSTICK RSTICK L R ZL ZR PLUS MINUS DLEFT DUP DRIGHT DDOWN), sticks -1..1 (y: 1 is up).
typedef void (*Ps4RemoteInputFn)(uint32_t buttons, float lx, float ly, float rx, float ry);
typedef bool (*Ps4RemoteReadyFn)();

extern "C" {
// The launcher: Remote testing on/off (from launcher.txt at start, and when the setting changes).
// The first "on" starts the runner thread; while off it polls nothing.
void ps4_remote_enable(bool on);
void ps4_remote_set_context(int context);
// The launcher's loop, every poll: a game the script wants started (its file name in
// /data/switch-emu/games), or false. ps4_remote_launch_failed: that file isn't a game.
bool ps4_remote_take_launch(char* file, int size);
void ps4_remote_launch_failed();
// The launcher's loop, every poll: scripted presses as launcher buttons (OrbisPad bits), once each.
uint32_t ps4_remote_take_menu_buttons();
// The launcher's loop, every poll: restart into the dev build now (a new one arrived, or the
// script's "update"; ps4_dev.h). ps4_remote_update_failed: the LoadExec didn't happen.
bool ps4_remote_take_update();
void ps4_remote_update_failed();
// yuzu.cpp, once the game's controllers are set up: how to press Player 1's buttons, and whether
// the game's first frame is on screen.
void ps4_remote_attach_game(Ps4RemoteInputFn input, Ps4RemoteReadyFn first_frame);
// yuzu.cpp's main loop (one atomic load each when idle): 1 = go back to the launcher now (the app
// restarts; for "restart" the autostart file is already written), else 0.
int ps4_remote_exec_wanted();
// yuzu.cpp's main loop: an in-game screenshot is wanted (claim: take the request - the flag
// clears). The picture comes back through ps4_remote_screenshot_done (any thread; bgra: w * h * 4
// bytes as the renderer's screenshot gives them, copied; flip_y: bottom row first).
bool ps4_remote_screenshot_wanted(bool claim);
void ps4_remote_screenshot_done(const uint8_t* bgra, int w, int h, bool flip_y);
// status_screen.cpp: the launcher's current frame scaled to w x h RGB (false: the launcher isn't
// drawing, or no frame within timeout_ms).
bool ps4_status_capture(uint8_t* rgb, int w, int h, int timeout_ms);
}
