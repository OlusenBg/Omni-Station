// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.8.0 (agent H): finding a USB drive (Copy tester folder to USB, save backup and restore).
//
// 0.7.0 looked only at /mnt/usb0-7, which an app in the PS4's sandbox doesn't have: there the drives
// show at the sandbox's root, /usb0-7 (seen over FTP in /mnt/sandbox/SWEM00001_000/: no mnt folder,
// usb0-usb7 at the top). Both places are tried now. The mount points exist with no drive in them
// too (empty, read-only, size 0), so a folder is only made on one that looks mounted: another
// device than its parent folder, or something in it, or a non-zero size, and not an empty
// read-only mount point. Every place tried is written to the boot trace ("usb: ...").

#pragma once

#include <string>

// The first USB drive where <drive>/<folder> exists, made if create; its root ("/usb0"), or "".
std::string ps4_usb_find(const char* folder, bool create);

// 0.8.3 (agent U): games on a USB drive (default on; /data/switch-emu/usb-games-off turns it off).
//
// Read only: each drive's omni-station/games/ and switch-emu/games/ (the internal library's layout)
// are listed, flat, for .nsp .xci .nro .nso .nca files, on /mnt/usb0-7 and /usb0-7. Capped at 500
// files and about 1.5 s in all, so a slow or huge drive can't hold up the library. Nothing is
// written to the drive. Games are known by file name (the same keys as /data/switch-emu/games: the
// titles cache, settings and play time live in /data/switch-emu as before); a name that is also in
// /data/switch-emu/games, or on an earlier drive, is left to that one. One boot-trace line per scan.
#include <vector>

struct Ps4UsbGame {
    std::string file; // "Game.nsp"
    std::string path; // "/mnt/usb0/omni-station/games/Game.nsp"
};

// Lists the drives' games now (and remembers them for ps4_usb_game_path). Empty when off.
std::vector<Ps4UsbGame> ps4_usb_games_scan();
// The full path of a USB game by file name from the last scan (scans once if none ran yet), or "".
std::string ps4_usb_game_path(const std::string& file);
