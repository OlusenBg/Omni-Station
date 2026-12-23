// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.8.0 (agent G): the Username setting and the first-start profile name - see ps4_username.h.
//
// tools/menu-test includes this file: only fopen/stat touch files; the PS4 calls are stubbed there.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>

#include <strings.h>
#include <sys/stat.h>

#include "ps4_launcher.h"
#include "ps4_username.h"
#include "ps4_text.h" // 0.9.0 (agent Y): languages
#include "tester_mode.h" // ps4_keyboard_open / ps4_keyboard_poll (the review comment's keyboard)

extern "C" {
void ps4_boot_trace(const char* stage);
int32_t sceUserServiceGetInitialUser(int32_t* user);
int32_t sceUserServiceGetUserName(int32_t user, char* name, size_t size);
}

namespace username {

constexpr const char* kAutoOffFile = "/data/switch-emu/username-auto-off";
constexpr const char* kSetFile = "/data/switch-emu/username-set"; // the first-start rename is done
constexpr int kMaxChars = 10;  // the Switch's limit
constexpr int kMaxBytes = 31;  // profiles.dat keeps 32 bytes (kept 0-terminated)

char g_value[64] = "";
bool g_value_loaded = false;
bool g_typing = false;
double g_typing_since = 0;
constexpr const char* kRemoteTestFile = "/data/switch-emu/username-test"; // remote testing: the "typed" name
constexpr uint32_t kNameCirclePressed = 0x2000; // OrbisPad Circle

double NameNow() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return double(ts.tv_sec) + double(ts.tv_nsec) / 1e9;
}

void NameTrace(const std::string& line) {
    ps4_boot_trace(("username: " + line).c_str());
}

bool NameExists(const char* path) {
    struct stat st;
    return stat(path, &st) == 0;
}

void NameNoteSet(const std::string& name, const char* how) {
    if (FILE* f = fopen(kSetFile, "w")) {
        fprintf(f, "%s\n%s\n", name.c_str(), how);
        fclose(f);
    }
}

void NameRefresh() {
    char name[64] = "";
    if (ps4_profile_get_name(name, sizeof(name)) && name[0])
        snprintf(g_value, sizeof(g_value), "%s", name);
    else
        snprintf(g_value, sizeof(g_value), N_("Unknown"));
    g_value_loaded = true;
}

bool NameIsSpace(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

void NameTrim(std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && NameIsSpace(static_cast<unsigned char>(s[a])))
        a++;
    while (b > a && NameIsSpace(static_cast<unsigned char>(s[b - 1])))
        b--;
    s = s.substr(a, b - a);
}

// Trimmed, control characters dropped, at most kMaxChars characters (UTF-8 aware) and kMaxBytes bytes.
std::string NameClean(const char* typed) {
    std::string in = typed ? typed : "";
    NameTrim(in);
    std::string out;
    int chars = 0;
    for (size_t i = 0; i < in.size() && chars < kMaxChars;) {
        const unsigned char c = static_cast<unsigned char>(in[i]);
        size_t len = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 0;
        if (len == 0 || i + len > in.size()) { // a broken byte: skipped
            i++;
            continue;
        }
        if (len == 1 && c < 0x20) { // control characters: skipped
            i++;
            continue;
        }
        if (out.size() + len > size_t(kMaxBytes))
            break;
        out.append(in, i, len);
        i += len;
        chars++;
    }
    NameTrim(out);
    return out;
}

// Eden's default name (and yuzu's, for old profiles).
bool NameIsDefaultName(const char* name) {
    return strcasecmp(name, "Eden") == 0 || strcasecmp(name, "yuzu") == 0;
}

} // namespace username

extern "C" {

void ps4_username_startup() {
    using namespace username;
    char current[64] = "";
    if (!ps4_profile_get_name(current, sizeof(current))) {
        NameTrace("no Switch profile (auto name skipped)");
        return;
    }
    const bool off = NameExists(kAutoOffFile);
    const bool done = NameExists(kSetFile);
    NameTrace(std::string("0.8.0 auto name ") + (off ? "off (username-auto-off)" : "on") + ", profile name \"" + current +
          "\"" + (done ? ", already set before" : ""));
    if (off || done)
        return;
    if (!NameIsDefaultName(current)) { // someone chose a name already: keep it
        NameNoteSet(current, "kept (not the default name)");
        return;
    }
    char ps4_name[64] = "";
    int32_t user = -1;
    if (sceUserServiceGetInitialUser(&user) != 0 || user < 0 ||
        sceUserServiceGetUserName(user, ps4_name, sizeof(ps4_name) - 1) != 0)
        ps4_name[0] = 0;
    ps4_name[sizeof(ps4_name) - 1] = 0;
    std::string name = NameClean(ps4_name);
    if (name.empty())
        name = "Player";
    if (!ps4_profile_set_name(name.c_str())) {
        NameTrace("auto name: renaming to \"" + name + "\" failed (tried again next start)");
        return;
    }
    NameNoteSet(name, ps4_name[0] ? "from the PS4 account" : "default (no PS4 name)");
    NameTrace("auto name: profile renamed \"" + std::string(current) + "\" -> \"" + name + "\"");
    g_value_loaded = false;
}

const char* ps4_username_value() {
    if (!username::g_value_loaded)
        username::NameRefresh();
    return username::g_value;
}

bool ps4_username_apply(const char* typed, char* msg, int size) {
    using namespace username;
    const std::string name = NameClean(typed);
    if (name.empty()) {
        snprintf(msg, size_t(size), "%s", Tr("The name can't be empty - nothing changed"));
        return false;
    }
    char current[64] = "";
    if (!ps4_profile_get_name(current, sizeof(current))) {
        snprintf(msg, size_t(size), "%s", Tr("No Switch profile found - nothing changed"));
        NameTrace("rename: no profile");
        return false;
    }
    if (name == current) {
        snprintf(msg, size_t(size), "%s", TrF("Username is still {}", name).c_str());
        NameNoteSet(name, "chosen in Settings");
        return true;
    }
    if (!ps4_profile_set_name(name.c_str())) {
        snprintf(msg, size_t(size), "%s", Tr("The name couldn't be saved - see logs/boot-trace.log"));
        NameTrace("rename: saving \"" + name + "\" failed");
        return false;
    }
    NameNoteSet(name, "chosen in Settings");
    NameTrace("rename: \"" + std::string(current) + "\" -> \"" + name + "\"");
    g_value_loaded = false;
    snprintf(msg, size_t(size), "%s", TrF("Username is now {}", name).c_str());
    return true;
}

void ps4_username_settings_action(bool remote) {
    using namespace username;
    if (g_typing)
        return;
    if (remote) {
        // Remote testing: a script can't type (and the open keyboard would hide the launcher from its
        // presses). The first line of username-test stands in for the typed name.
        if (FILE* f = fopen(kRemoteTestFile, "r")) {
            char line[128] = "";
            if (!fgets(line, sizeof(line), f))
                line[0] = 0;
            fclose(f);
            line[strcspn(line, "\r\n")] = 0;
            char msg[320];
            NameTrace(std::string("remote testing: typed text from username-test: \"") + line + "\"");
            ps4_username_apply(line, msg, sizeof(msg));
            ps4_launcher_toast(msg);
        } else {
            NameTrace("remote testing: keyboard not opened (no username-test)");
            ps4_launcher_toast(N_("Keyboard is off during Remote testing"));
        }
        return;
    }
    static std::u16string title, placeholder; // (0.9.0 agent Y: translated; kept while the keyboard is open)
    title = ps4_utf16(Tr("Your name in games"));
    placeholder = ps4_utf16(Tr("Up to 10 characters"));
    if (!ps4_keyboard_open(ps4_username_value(), title.c_str(), placeholder.c_str(), kMaxChars)) {
        ps4_launcher_toast(N_("The PS4 keyboard isn't available"));
        return;
    }
    g_typing = true;
    g_typing_since = NameNow();
}

bool ps4_username_poll(uint32_t pressed) {
    using namespace username;
    if (!g_typing)
        return false;
    bool ok = false;
    char text[128] = "";
    if (!ps4_keyboard_poll(&ok, text, sizeof(text))) {
        // Still open. While the keyboard shows, the system has the buttons: a press reaching the
        // launcher (after a moment), or 10 minutes, means it is gone or stuck - close it.
        const double open_for = NameNow() - g_typing_since;
        const bool press = open_for > 1.0 && (pressed & kNameCirclePressed) != 0;
        if (!press && open_for < 600.0)
            return true;
        NameTrace(press ? "keyboard: Circle reached the launcher while it was open - closed"
                        : "keyboard: open for 10 minutes - closed");
        ps4_keyboard_close();
        g_typing = false;
        ps4_launcher_toast(N_("Username not changed"));
        return true;
    }
    g_typing = false;
    if (!ok) {
        ps4_launcher_toast(N_("Username not changed"));
        return true;
    }
    char msg[320];
    ps4_username_apply(text, msg, sizeof(msg));
    ps4_launcher_toast(msg);
    return true;
}

} // extern "C"
