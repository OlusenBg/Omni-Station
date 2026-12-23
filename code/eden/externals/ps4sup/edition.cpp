// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.8.0 (agent F): editions, Dev mode, tester ID, beta expiry (see edition.h).
//
// tools/menu-test includes this file: only fopen/stat/remove touch files.

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>

#include <sys/stat.h>

#include "edition.h"
#include "ps4_text.h" // 0.9.0 (agent Y): N_
#include "ps4_dev.h"
#include "ps4_launcher.h"

extern "C" void ps4_boot_trace(const char* stage);

namespace ps4edition {

const char* g_edition_file = "/app0/edition.txt"; // (menu-test points it elsewhere)
constexpr const char* kDevModeOff = "/data/switch-emu/dev-mode-off"; // tester edition
constexpr const char* kDevModeOn = "/data/switch-emu/dev-mode-on";   // public edition
constexpr const char* kExpiryTestDate = "/data/switch-emu/expiry-test-date";
constexpr int kBetaLastDay = 20261224; // the beta ends after this day (YYYYMMDD)

bool g_loaded = false;
bool g_file_public = false; // edition.txt says "public"
bool g_released = false;    // the running version is 1.0.0 or later (looked at once, in Load)
std::string g_id;           // edition.txt's "id ..." (tester edition)
int g_dev = -1;             // Dev mode cached: -1 not looked at yet
bool g_dev_public = false;  // ...for this edition
int g_expired = -1;         // cached
bool g_notice_done = false; // the beta notice: decided / shown this run
bool g_notice_on = false;
double g_notice_since = 0;

void EdTrace(const std::string& line) {
    ps4_boot_trace(line.c_str());
}

bool EdExists(const char* path) {
    struct stat st;
    return stat(path, &st) == 0;
}

std::string Trim(const char* s) {
    std::string t = s;
    while (!t.empty() && isspace(static_cast<unsigned char>(t.back())))
        t.pop_back();
    size_t i = 0;
    while (i < t.size() && isspace(static_cast<unsigned char>(t[i])))
        i++;
    return t.substr(i);
}

// A tester ID as package-eden.sh allows it: letters, digits, '-', '_', '.', at most 24.
std::string CleanId(const std::string& s) {
    std::string out;
    for (const char c : s)
        if (isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.')
            out += c;
    return out.substr(0, 24);
}

bool Released();

// Once (after ps4_dev_startup, which knows the running program): edition.txt and the version.
void Load() {
    if (g_loaded)
        return;
    g_loaded = true;
    g_released = Released();
    g_file_public = false;
    g_id.clear();
    bool found = false;
    if (FILE* f = fopen(g_edition_file, "r")) {
        found = true;
        char line[128];
        if (fgets(line, sizeof(line), f))
            g_file_public = Trim(line) == "public";
        while (fgets(line, sizeof(line), f)) {
            const std::string t = Trim(line);
            if (t.rfind("id ", 0) == 0)
                g_id = CleanId(Trim(t.c_str() + 3));
        }
        fclose(f);
    }
    EdTrace(std::string("edition: 0.8.0 ") + (g_file_public ? "public" : "tester") + " edition" +
          (found ? "" : " (no edition.txt: tester by default)") + (g_id.empty() ? "" : ", tester ID " + g_id + (g_file_public ? " (ignored)" : "")) +
          (g_released && !g_file_public ? " - running 1.0.0 or later: public" : ""));
}

// The running version is 1.0.0 or later: the tester edition is over.
bool Released() {
    const char* v = ps4_running_version();
    return v && v[0] && ps4_version_compare(v, "1.0.0") >= 0;
}

bool Public() {
    Load();
    return g_file_public || g_released;
}

// Today as YYYYMMDD: expiry-test-date if there is one (a dev flag), else the PS4's clock.
int Today(bool* test) {
    *test = false;
    if (FILE* f = fopen(kExpiryTestDate, "r")) {
        char line[32] = "";
        const bool ok = fgets(line, sizeof(line), f) != nullptr;
        fclose(f);
        int y = 0, m = 0, d = 0;
        if (ok && sscanf(line, "%d-%d-%d", &y, &m, &d) == 3 && y > 2000 && m >= 1 && m <= 12 && d >= 1 && d <= 31) {
            *test = true;
            return y * 10000 + m * 100 + d;
        }
        EdTrace("edition: expiry-test-date is not YYYY-MM-DD: ignored");
    }
    const time_t now = time(nullptr);
    tm t{};
    if (const tm* local = localtime(&now)) // (as tester_mode.cpp: the PS4's local time)
        t = *local;
    return (t.tm_year + 1900) * 10000 + (t.tm_mon + 1) * 100 + t.tm_mday;
}

double EdSeconds() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return double(ts.tv_sec) + double(ts.tv_nsec) / 1e9;
}

// For tools/menu-test: forget everything cached.
void Reset() {
    g_loaded = false;
    g_dev = -1;
    g_expired = -1;
    g_notice_done = g_notice_on = false;
}

} // namespace ps4edition

extern "C" {

bool ps4_edition_public() {
    return ps4edition::Public();
}

const char* ps4_edition_name() {
    return ps4edition::Public() ? "public" : "tester";
}

const char* ps4_edition_tester_id() {
    using namespace ps4edition;
    return Public() ? "" : g_id.c_str();
}

const char* ps4_edition_line() {
    using namespace ps4edition;
    static std::string text;
    text = Public() ? "public" : g_id.empty() ? "tester" : "tester, tester ID " + g_id;
    return text.c_str();
}

const char* ps4_edition_suffix() {
    return ps4edition::Public() ? "" : " (tester)";
}

bool ps4_dev_mode() {
    using namespace ps4edition;
    const bool pub = Public();
    if (g_dev < 0 || g_dev_public != pub) {
        g_dev_public = pub;
        if (pub) {
            g_dev = EdExists(kDevModeOn) ? 1 : 0;
            EdTrace(g_dev ? "edition: dev mode on (dev-mode-on)" : "edition: dev mode off (public default; on: dev-mode-on)");
        } else {
            g_dev = EdExists(kDevModeOff) ? 0 : 1;
            EdTrace(g_dev ? "edition: dev mode on (tester default; off: dev-mode-off)" : "edition: dev mode off (dev-mode-off)");
        }
    }
    return g_dev == 1;
}

void ps4_dev_mode_set(bool on) {
    using namespace ps4edition;
    const bool pub = Public();
    // Public: the on switch; tester: the off switch. The other edition's file is left alone.
    const char* file = pub ? kDevModeOn : kDevModeOff;
    const bool want_file = pub ? on : !on;
    if (!want_file)
        remove(file);
    else if (FILE* f = fopen(file, "w"))
        fclose(f);
    g_dev = on ? 1 : 0;
    g_dev_public = pub;
    EdTrace(std::string("edition: dev mode turned ") + (on ? "on" : "off"));
}

bool ps4_beta_expired() {
    using namespace ps4edition;
    if (Public())
        return false;
    if (g_expired < 0) {
        bool test = false;
        const int today = Today(&test);
        g_expired = today > kBetaLastDay ? 1 : 0;
        char line[160];
        snprintf(line, sizeof(line), "edition: beta expiry: today %04d-%02d-%02d (%s), the beta ends after 2026-12-24: %s",
                 today / 10000, today / 100 % 100, today % 100, test ? "expiry-test-date" : "PS4 clock",
                 g_expired ? "ended" : "still running");
        EdTrace(line);
    }
    return g_expired == 1;
}

bool ps4_beta_notice_tick(uint32_t pressed, bool remote) {
    using namespace ps4edition;
    constexpr uint32_t kCross = 0x4000, kCircle = 0x2000;
    if (!g_notice_done) {
        g_notice_done = true;
        // Once per start from the PS4's home screen (not after every game).
        if (!ps4_started_from_home() || !ps4_beta_expired())
            return false;
        g_notice_on = true;
        g_notice_since = EdSeconds();
        EdTrace("edition: the \"beta has ended\" message shows");
        ps4_launcher_dialog(N_("Thank you for testing!"),
                            N_("This beta has ended - get Omni-Station 1.0.0 from github.com/OlusenBg/Omni-Station\n\n"
                            "You can keep using this version: it still works and nothing has been deleted."),
                            N_("Continue"), nullptr);
        return true;
    }
    if (!g_notice_on)
        return false;
    if ((pressed & (kCross | kCircle)) || (remote && EdSeconds() - g_notice_since > 10)) {
        g_notice_on = false;
        ps4_launcher_dialog(nullptr, nullptr, nullptr, nullptr);
        ps4_sound_play(kSoundConfirm);
        EdTrace("edition: the \"beta has ended\" message closed");
    }
    return true;
}
}
