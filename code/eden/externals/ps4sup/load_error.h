// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.8.0 (agent H): a clear message when a game can't be loaded, and a note in the library on game
// files whose title and icon couldn't be read.
//
// A failed load (yuzu.cpp -> ps4_menu_load_failed) leaves an error note of kind "load" (the
// error-pending note of error_screen.cpp); the launcher then shows a page that says what is wrong,
// from the loader's result: a damaged / incomplete file (copy it again), missing or wrong keys
// (see the setup check), missing firmware, or anything else (with the error number).
//
// The library scan (yuzu.cpp PS4ScanLibrary) marks a .nsp/.xci whose title and icon it couldn't read:
// /data/switch-emu/titles/<file>.bad holds the file's size and time and prod.keys' size and time,
// so a file copied again (or new keys) is read again at the next start; the launcher shows
// "Can't read this file" for it. Off switch: /data/switch-emu/unreadable-mark-off (the error page
// itself follows error-screen-off, like every error page).

#pragma once

#include <string>

// What went wrong, from the result Core::System::Load returned (Core::SystemResultStatus).
enum Ps4LoadErrorKind { kLoadErrorOther = 0, kLoadErrorDamaged = 1, kLoadErrorKeys = 2, kLoadErrorFirmware = 3 };
int ps4_load_error_kind(int system_code);
// The loader's own number (Loader::ResultStatus, the "Error 12" in emulator.log), or -1 if the
// failure wasn't the loader's.
int ps4_load_error_loader_code(int system_code);

// The page's text for a failed load. what: the note's "what" ("<code> <file name>"); game: its title
// ("" if unknown); prod_keys: whether keys/prod.keys exists now.
struct Ps4LoadErrorText {
    std::string heading, title, body, detail;
};
Ps4LoadErrorText ps4_load_error_text(const std::string& what, const std::string& game, bool prod_keys);

extern "C" {
// ps4_menu_load_failed (the game's process, about to restart into the launcher): leaves the note
// and marks a damaged file in the library. path: the game file.
void ps4_load_error_note(int system_code, const char* path);
// 0.9.0-dev3 (agent AB): before ps4_load_error_note - the failure was a sub-program relaunch
// (ExecuteProgram, yuzu.cpp): the note's what becomes "sub<index> <code> <file>" and the page says
// that part of the game couldn't be started (system code -1: the relaunch couldn't be prepared).
void ps4_load_error_set_subprogram(int index);

// The library: the scan read the file at path (readable: a title or an icon came out), or the game
// started (readable). Unreadable .nsp/.xci files get the .bad marker; a readable one loses it.
void ps4_library_note_read(const char* path, bool readable);
// True if the game file (a name in /data/switch-emu/games/) is marked unreadable and hasn't changed
// since (nor have the keys). One stat() when it isn't marked.
bool ps4_library_unreadable(const char* file);
}
