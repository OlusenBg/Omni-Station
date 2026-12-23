// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.9.0 (agent Y): the first-boot setup's logic - see first_boot.h. The pages are drawn by
// status_screen.cpp (firstboot.inc).

#include "first_boot.h"
#include "edition.h" // 0.9.0 (agent AC): the tester edition's note

#include <cstdio>
#include <cstring>
#include <string>

#include <sys/stat.h>

#include "ps4_launcher.h"
#include "ps4_text.h"
#include "ps4_username.h"

extern "C" {
void ps4_boot_trace(const char* stage);
}

namespace firstboot {

constexpr const char* kFbDoneFile = "/data/switch-emu/first-boot-done";
constexpr const char* kFbTestFile = "/data/switch-emu/first-boot-test";
constexpr const char* kFbRemoteActive = "/data/switch-emu/remote/active.txt";
constexpr const char* kFbRemoteCmd = "/data/switch-emu/remote/cmd.txt";
constexpr uint32_t kFbUp = 0x0010, kFbDown = 0x0040, kFbLeft = 0x0080, kFbRight = 0x0020, kFbCross = 0x4000,
                   kFbCircle = 0x2000, kFbTriangle = 0x1000, kFbOptions = 0x0008;

bool g_fb_active = false, g_fb_remote = false;
Ps4FirstBootView g_fb_view;
char g_fb_name[64] = "";

void FbTrace(const std::string& line) {
    ps4_boot_trace(("first boot: " + line).c_str());
}

bool FbExists(const char* path) {
    struct stat st;
    return stat(path, &st) == 0;
}

void FbMarkDone(const char* how) {
    if (FILE* f = fopen(kFbDoneFile, "w")) {
        fprintf(f, "0.9.0\n%s\n", how);
        fclose(f);
    }
}

void FbPublish() {
    snprintf(g_fb_name, sizeof(g_fb_name), "%s", ps4_username_value());
    g_fb_view.username = g_fb_name;
    ps4_firstboot_show(&g_fb_view);
}

void FbFinish(const char* how) {
    g_fb_active = false;
    FbMarkDone(how);
    ps4_firstboot_show(nullptr);
    FbTrace(std::string(how) + ", language " + ps4_lang_info(ps4_lang_current()).code);
}

} // namespace firstboot

extern "C" {

bool ps4_firstboot_wanted(bool remote) {
    using namespace firstboot;
    if (FbExists(kFbTestFile)) {
        FbTrace("first-boot-test: shown");
        return true;
    }
    if (FbExists(kFbDoneFile))
        return false;
    if (remote && (FbExists(kFbRemoteActive) || FbExists(kFbRemoteCmd))) {
        FbTrace("not shown: a remote testing script is running (shown at a later start)");
        return false;
    }
    return true;
}

void ps4_firstboot_start(bool remote, bool keys, bool firmware, bool games) {
    using namespace firstboot;
    g_fb_active = true;
    g_fb_remote = remote;
    g_fb_view = Ps4FirstBootView{};
    for (int i = 0; i < ps4_lang_count() && g_fb_view.count < kFirstBootMaxLanguages; i++)
        if (ps4_lang_available(i)) {
            if (i == ps4_lang_current())
                g_fb_view.selected = g_fb_view.count;
            g_fb_view.language[g_fb_view.count++] = i;
        }
    g_fb_view.keyboard = true;
    g_fb_view.items_ok[0] = keys, g_fb_view.items_ok[1] = firmware, g_fb_view.items_ok[2] = games;
    g_fb_view.tester_note = !ps4_edition_public();
    FbTrace("shown (" + std::to_string(g_fb_view.count) + " languages, now " + ps4_lang_info(ps4_lang_current()).code + ")");
    FbPublish();
}

bool ps4_firstboot_active() {
    return firstboot::g_fb_active;
}

int ps4_firstboot_poll(uint32_t pressed) {
    using namespace firstboot;
    if (!g_fb_active)
        return 0;
    // A remote script arriving while it shows: out of its way (not marked done).
    if (g_fb_remote && !FbExists(kFbTestFile) && (FbExists(kFbRemoteActive) || FbExists(kFbRemoteCmd))) {
        g_fb_active = false;
        ps4_firstboot_show(nullptr);
        FbTrace("closed: a remote testing script started");
        return 3;
    }
    if (pressed & kFbOptions) {
        if (g_fb_view.step == kFirstBootLanguage)
            ps4_lang_select(g_fb_view.language[g_fb_view.selected], true);
        ps4_sound_play(kSoundBack);
        FbFinish("skipped");
        return 3;
    }
    switch (g_fb_view.step) {
    case kFirstBootLanguage:
        if (pressed & (kFbUp | kFbDown | kFbLeft | kFbRight)) {
            const int rows = (g_fb_view.count + 1) / 2; // two columns
            int s = g_fb_view.selected;
            if (pressed & kFbUp)
                s = s % rows == 0 ? s : s - 1;
            if (pressed & kFbDown)
                s = (s % rows == rows - 1 || s + 1 >= g_fb_view.count) ? s : s + 1;
            if (pressed & kFbLeft)
                s = s >= rows ? s - rows : s;
            if (pressed & kFbRight)
                s = s + rows < g_fb_view.count ? s + rows : s;
            if (s != g_fb_view.selected) {
                g_fb_view.selected = s;
                ps4_lang_select(g_fb_view.language[s], false); // the page changes as you move
                ps4_sound_play(kSoundMove);
                FbPublish();
            }
        } else if (pressed & kFbCross) {
            ps4_lang_select(g_fb_view.language[g_fb_view.selected], true);
            g_fb_view.step = kFirstBootName;
            ps4_sound_play(kSoundConfirm);
            FbPublish();
        } else if (pressed & kFbCircle) {
            ps4_lang_select(g_fb_view.language[g_fb_view.selected], true);
            ps4_sound_play(kSoundBack);
            FbFinish("skipped");
            return 3;
        }
        return 1;
    case kFirstBootName:
        if (pressed & kFbTriangle) {
            ps4_sound_play(kSoundConfirm);
            ps4_username_settings_action(g_fb_remote); // the keyboard; ps4_username_poll renames
        } else if (pressed & kFbCross) {
            g_fb_view.step = kFirstBootGames;
            ps4_sound_play(kSoundConfirm);
        } else if (pressed & kFbCircle) {
            g_fb_view.step = kFirstBootLanguage;
            ps4_sound_play(kSoundBack);
        }
        if (pressed || strcmp(g_fb_name, ps4_username_value()) != 0)
            FbPublish(); // (a new step, or the name changed after the keyboard)
        return 1;
    default:
        if (pressed & kFbCross) {
            ps4_sound_play(kSoundConfirm);
            FbFinish("done");
            return 2;
        }
        if (pressed & kFbCircle) {
            g_fb_view.step = kFirstBootName;
            ps4_sound_play(kSoundBack);
            FbPublish();
        }
        return 1;
    }
}

} // extern "C"
