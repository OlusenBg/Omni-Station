// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.7.0 (agent B): the in-app updater. Reads the latest GitHub release of OlusenBg/Omni-Station,
// asks before installing, downloads eboot.bin + eboot.bin.sig into /data/switch-emu/update, checks
// the SHA-256 and the Ed25519 signature against the release key compiled in (updater.cpp,
// kReleasePublicKey), then restarts into it (the update slot, ps4_dev.cpp: rolled back after three
// failed starts). Release steps: RELEASING.md. Flag files in /data/switch-emu:
//   updater-off       no check when the app starts (Settings > Check for updates still works)
//   update-test-url   (dev) a URL used instead of the GitHub API: https://, http:// or file://
//   update-test-key   (dev, only with update-test-url) the test release key, 64 hex digits

#pragma once

#include <cstddef>
#include <cstdint>

extern "C" {
// The launcher's loop, once per frame with the buttons pressed this frame. The first call starts
// the check in the background (when started from the home screen, unless updater-off) and shows a
// rollback notice if there is one. True: a dialog is up and took the buttons (the caller does
// nothing else with them this frame).
bool ps4_updater_tick(uint32_t pressed);
// Settings > System > Check for updates: Cross starts a check (its result shows in a dialog).
void ps4_updater_check_now();
// That row's value ("v0.7.0", "Checking...", "v1.0.1 available", ...).
const char* ps4_updater_settings_value();
// 1.1.0 (agent BC): one HTTPS POST of a JSON body over the updater's libSceHttp code (diagnosis.cpp's
// reports). timeout_s: seconds per step (resolve, connect, send, receive). https:// only unless
// allow_plain (a dev test URL: http://, or file:// which writes the body to that file). Blocks: call
// it from a background thread. Returns the HTTP status, 0 if there was no answer (error: why).
int ps4_http_post_json(const char* url, const char* body, size_t size, int timeout_s, bool allow_plain, char* error,
                       size_t error_size);
}
