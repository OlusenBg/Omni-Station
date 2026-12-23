// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.8.0 (agent G): the Switch profile's name ("Username"), which some games greet the player with.
//
// The emulated Switch has one user profile (Service::Account::ProfileManager, saved in
// /data/switch-emu/nand/system/save/8000000000000010/su/avators/profiles.dat). Eden creates it as
// "Eden". Here:
// - First start (once): the profile still called "Eden" gets the PS4 account's name (at most 10
//   characters; "Player" if there's none). Done once - /data/switch-emu/username-set notes it - so a
//   name chosen later is never overwritten. Off switch: /data/switch-emu/username-auto-off.
// - Settings > System > Username: the PS4 keyboard (tester_mode.cpp's), then the profile is renamed.
// Only the name changes: the profile's ID (which the saves belong to) stays the same.

#pragma once

#include <cstdint>

extern "C" {
// Implemented by the frontend (src/yuzu_cmd/ps4_profile.cpp) on the emulator's ProfileManager:
// the current profile's name (UTF-8) into name (false: no profile), and renaming it (its UUID is
// kept; written to profiles.dat at once - false if it couldn't be).
bool ps4_profile_get_name(char* name, int size);
bool ps4_profile_set_name(const char* name);

// Called once per start by the frontend, after the emulator's profiles are loaded and before the
// launcher: the first-start rename described above.
void ps4_username_startup();

// Settings row value: the current name ("Unknown" if there's no profile).
const char* ps4_username_value();
// Settings row pressed: opens the keyboard (or toasts why not). remote (Remote testing on): no
// keyboard; the first line of /data/switch-emu/username-test is used as the typed name, else a toast.
void ps4_username_settings_action(bool remote);
// Every launcher poll (pressed: OrbisPad bits): true while the keyboard is open (the launcher then
// ignores the buttons). When it closes, the typed name is applied and a toast says what happened.
// Never blocks forever: Circle reaching the launcher while it is open, or 10 minutes, closes it.
bool ps4_username_poll(uint32_t pressed);
// The typed name: trimmed, at most 10 characters, not empty. Renames the profile and writes a
// short message (for a toast) to msg. Returns true if renamed.
bool ps4_username_apply(const char* typed, char* msg, int size);
}
