// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.9.0 (agent Y): the first-boot setup - three short pages over the launcher, once:
//   1. Language (the PS4's language preselected; the pages change as you move)
//   2. Username (the Switch profile's name, already set from the PS4 account by ps4_username.cpp;
//      Triangle opens the PS4 keyboard)
//   3. "Add your games, keys and firmware": where each goes; Cross opens the Setup check page.
// Circle on the first page (Options on any) skips it. Done or skipped:
// /data/switch-emu/first-boot-done (0.9.0) - existing users upgrading see it once too. Settings >
// System > First-boot setup runs it again.
// Remote testing: while a script runs (remote/active.txt or cmd.txt) it isn't shown at start (the
// script's presses would land in it); /data/switch-emu/first-boot-test shows it anyway, and the
// Settings row works with scripted presses ("ui" commands) as any other screen.

#pragma once

#include <cstdint>

constexpr int kFirstBootMaxLanguages = 16;
enum Ps4FirstBootStep { kFirstBootLanguage = 0, kFirstBootName = 1, kFirstBootGames = 2, kFirstBootSteps = 3 };

struct Ps4FirstBootView {
    int step = 0;
    int count = 0;                                // languages offered
    int language[kFirstBootMaxLanguages] = {};    // ps4_lang_info indexes
    int selected = 0;                             // row in language[]
    const char* username = "";
    bool keyboard = true;                         // Triangle (change the name) is offered
    bool items_ok[3] = {};                        // the last page: keys, firmware, games found
    bool tester_note = false;                     // the last page: the tester edition's note (0.9.0 agent AC)
};

extern "C" {
// status_screen.cpp (firstboot.inc): drawn over the launcher while set; nullptr hides it.
void ps4_firstboot_show(const Ps4FirstBootView* view);

// first_boot.cpp, for the launcher (ps4_menu.cpp):
// Whether it should show at this start (not done yet, and no remote script running - or the
// first-boot-test file).
bool ps4_firstboot_wanted(bool remote);
// Shows the first page. keys / firmware / games: the setup check's findings (the last page).
void ps4_firstboot_start(bool remote, bool keys, bool firmware, bool games);
// Every launcher poll (OrbisPad bits): 0 not showing; 1 showing (the press was for it); 2 it just
// ended with Cross on the last page (open the Setup check now); 3 it just ended otherwise (skipped).
int ps4_firstboot_poll(uint32_t pressed);
bool ps4_firstboot_active();
}
