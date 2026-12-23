// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.8.0 (agent F): the tester and public editions, Dev mode, the per-tester ID and the beta expiry.
//
// One program for both editions: scripts/package-eden.sh writes /app0/edition.txt into the .pkg
// (next to version.txt), so one build gives one .pkg per tester without rebuilding:
//   line 1: "tester" or "public"
//   line 2: "id <TESTER_ID>" (tester edition only, optional)
// No file (a dev build's own package from before 0.8.0, tools) = the tester edition, no ID.
// The tester edition ends at 1.0.0: a running version 1.0.0 or later (e.g. 1.0.0 installed by the
// updater over a tester .pkg, whose edition.txt stays) is always the public edition.
//
// Dev mode (Settings > Tools > Dev mode): on shows the testing settings (the Tester category,
// remote testing, benchmarks, dev build) and allows tester mode; off hides them and turns tester
// mode off (no review after a game). Tester edition: on by default, off switch
// /data/switch-emu/dev-mode-off. Public edition: off by default, on switch /data/switch-emu/dev-mode-on.
// The other -off files (tester-mode-off...) keep working underneath.
//
// Beta expiry (tester edition only, below 1.0.0): when the PS4's date is after 2026-12-24, every
// start from the PS4's home screen shows "This beta has ended" (Cross continues; nothing is
// deleted or locked). /data/switch-emu/expiry-test-date ("YYYY-MM-DD") stands in for today.

#pragma once

#include <cstdint>

extern "C" {
// True in the public edition (or when 1.0.0 or later runs).
bool ps4_edition_public();
// "tester" or "public".
const char* ps4_edition_name();
// The tester ID from the package ("" if none; always "" in the public edition).
const char* ps4_edition_tester_id();
// For logs and reviews: "tester, tester ID TOREX" / "tester" / "public".
const char* ps4_edition_line();
// Appended to the version shown to the user: " (tester)" or "".
const char* ps4_edition_suffix();

// Dev mode (the flag files, stat'ed once and cached; boot-trace line).
bool ps4_dev_mode();
void ps4_dev_mode_set(bool on);

// The beta has ended (tester edition below 1.0.0, today - or expiry-test-date - after 2026-12-24).
bool ps4_beta_expired();
// The launcher's loop, every poll (after the tester review, before the updater): shows the "beta
// has ended" message once per start from the home screen. True while it shows (the press was for
// it). remote: remote testing is on (the message closes by itself after 10 s).
bool ps4_beta_notice_tick(uint32_t pressed, bool remote);
}
