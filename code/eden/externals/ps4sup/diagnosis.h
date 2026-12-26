// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 1.1.0 (agent BC): opt-in diagnosis reports (plan-1.1.0.md, Phase 2).
//
// The choice: a popup at a launcher start while it isn't made yet ("Help speed up Omni-Station's
// development by sending crash and performance reports?" Yes please / No thank you), changed later in
// Settings > System > Send reports. Kept in /data/switch-emu/diagnosis.txt ("consent yes|no").
//   - No (or not chosen yet): nothing is written or sent. The boot trace says so at every start.
//   - Yes: a random install ID is made once (diagnosis.txt; nothing tied to the console). At each
//     launcher start, a background thread looks at the last run's trace (logs/boot-trace.prev.log):
//     if it was a game that crashed, or that showed frames for 5+ minutes at under 15 fps on average,
//     a report is queued in /data/switch-emu/reports/ (at most 8, 16 KiB each). Then the queue is
//     sent over HTTPS (updater.cpp's libSceHttp code) to https://report.omni-station.com/v1/report,
//     8 s timeouts; a report that couldn't be sent waits for the next start (5 tries, then dropped).
//     Switching to No deletes the queue and the install ID.
// A report: PS4 model ("PS4", "PS4 Slim", "PS4 Pro"), the game's name, title ID and version, the
// Omni-Station version, the average fps, the crash summary (crash.log's last entry, without
// registers) and the last 40 lines of the trace - scrubbed: no PSN or profile name, no user or save
// IDs, no IP or MAC addresses, no long hex IDs, no /user/home paths.
// Flag files in /data/switch-emu (read once):
//   diagnosis-off                 no popup, nothing written or sent, whatever was chosen
//   diagnosis-test-url            (dev) the first line replaces the relay's URL; http:// allowed
//                                 (wrangler dev on the PC), file:///data/... writes the body there
//   diagnosis-model-probe-off     don't ask the system for the model number (Slim / original)
// The relay (GitHub issues) is src/tools/relay; the privacy text src/tools/relay/PRIVACY.md.

#pragma once

#include <cstdint>

extern "C" {
// The launcher, once per start, after the error pages and first-boot setup were started: reads the
// choice (trace line), and with Yes queues a report from the last run and sends the queue in the
// background. remote: Remote testing is on (the popup waits while a script runs).
void ps4_diagnosis_launcher_start(bool remote);
// Every launcher poll (OrbisPad bits pressed this frame): shows the consent popup while the choice
// isn't made. True: the popup is up and took the buttons.
bool ps4_diagnosis_tick(uint32_t pressed);
// Another dialog (the updater's) replaced the popup this frame: it is shown again afterwards.
void ps4_diagnosis_dialog_lost();
// The choice: 1 yes, 0 no, -1 not chosen yet.
int ps4_diagnosis_choice();
// Settings > System > Send reports (and the popup): yes makes the install ID, no deletes it and the
// queue. Saved at once.
void ps4_diagnosis_set_choice(bool yes);
}
