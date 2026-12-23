// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Dev builds: a newer eboot.bin put in /data/switch-emu/dev/ over FTP runs instead of the installed
// package's (/app0/eboot.bin), without reinstalling the .pkg. Every restart of the app goes through
// ps4_exec_self(), which starts the dev build when one is usable; the installed program, started
// from the PS4's home screen, switches to it at once (ps4_dev_startup). Safety: a file is used only
// when complete (SELF magic, size, unchanged for 2 s, the size in info.txt if given); three starts
// in a row that never reach the launcher set it aside (eboot.bad); a refused LoadExec too; L1 held
// at start skips it. See docs/DEVELOPMENT.md ("Dev builds").

#pragma once

#include <cstddef>

extern "C" {
// SDL_AppInit, first thing (PS4): notes which program runs (boot-trace "dev: running ..."), and in
// the installed program switches to a usable dev build (returns only if it doesn't).
void ps4_dev_startup(int argc, char** argv);
// Where a restart goes: the dev build when usable, else /app0/eboot.bin.
const char* ps4_self_path();
// Restarts the app into ps4_self_path() (a refused dev build: set aside, then /app0). On a PS4 it
// returns only if every LoadExec failed (false); true only in tools/menu-test (LoadExec accepted).
bool ps4_exec_self();
// The dev build reached the launcher (or started a program): its starts count as good again.
void ps4_dev_boot_ok();
// Remote testing, once a second in the launcher: a usable dev build other than the running program
// (seen unchanged on two calls in a row).
bool ps4_dev_update_ready();
// Remote "update": a usable dev build (0: none, 1: ready and not running, 2: it is what runs).
int ps4_dev_update_state();
// The running program, for status.txt's build line: "installed v0.1.8" / "dev <version> (<built>)".
const char* ps4_dev_build_line();
// The running build's version as shown to the user: "v0.6.0" (installed package), "v0.6.0-dev1"
// (a dev build, from its info.txt), "" if unknown. Call after ps4_dev_startup.
const char* ps4_dev_version();
// Settings > Tools > Dev build: the value shown, and Cross (toast: what it did). Cross turns a dev
// build off (eboot.bin -> eboot.off) or back on (eboot.off/.bad -> eboot.bin); true: restart now
// (the caller shows the toast, then calls ps4_exec_self).
void ps4_dev_settings_value(char* out, size_t size);
bool ps4_dev_settings_action(char* toast, size_t size);
// crashlog.cpp's signal handler (via ps4_menu_after_crash; system calls only): program_started
// false - a dev build that crashed in its own start or launcher goes back to /app0 (the installed
// program); true - restart into ps4_self_path() as before. Returns if nothing was started.
void ps4_dev_after_crash(bool program_started);

// 0.7.0 (agent B) - the update slot, /data/switch-emu/update (updater.cpp fills it): run like a
// dev build (dev/eboot.bin keeps priority; L1 at start runs the installed program; three starts
// that never reach the launcher, or a refused LoadExec, set it aside as eboot.bad).
// Semantic version order ("v1.2.3", "1.2.3-dev1" < "1.2.3"): <0, 0, >0.
int ps4_version_compare(const char* a, const char* b);
// The running program's version without "v": the update's, the dev build's info.txt, or the
// installed package's version.txt ("" if unknown).
const char* ps4_running_version();
// Started from the PS4's home screen (not restarted by the app itself, e.g. after a game).
bool ps4_started_from_home();
// A message for the launcher when the update was set aside at this start ("" if none; taken once).
const char* ps4_update_slot_notice();
// The version of an update that was set aside (update/eboot.bad), "" if none.
const char* ps4_update_bad_version();
// Moves a verified download into the slot (eboot.bin.part -> eboot.bin, info.txt, .sig) and resets
// its start counter. False (error: why) if it couldn't.
bool ps4_update_slot_install(const char* eboot_part, const char* sig_part, const char* version, long long size,
                             char* error, size_t error_size);
// 0.8.0 (agent I): the updater's restart into the slot it just filled - only the update slot, no
// fallback LoadExec of /app0. On a PS4 it returns only if that failed (false, why: for the user; a
// refused LoadExec sets the update aside), and the app keeps running. True only in tools/menu-test.
bool ps4_update_slot_restart(char* why, size_t why_size);
}
