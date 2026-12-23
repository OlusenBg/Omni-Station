// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.9.0 (agent Y): the first-boot setup's pages (first_boot.h), drawn over the launcher. Included at
// the end of status_screen.cpp (its drawing helpers); tools/ui-preview gets it the same way.

#include "first_boot.h"

namespace {

struct FirstBootCopy {
    bool on = false;
    Ps4FirstBootView v;
    char username[64] = "";
};
FirstBootCopy g_firstboot;

// Paragraph text, wrapped; returns the y after it.
int FbParagraph(int x, int y, const char* text, int max_w, uint32_t color) {
    return DrawWrapped(kRegular, x, y, text, max_w, 4, color);
}

void FbSteps(int x, int y, int step) {
    // Three dots, the current one wide.
    for (int i = 0; i < kFirstBootSteps; i++) {
        const int w = i == step ? 44 : 14;
        RoundRect(x, y, w, 14, 7, i == step ? kWhite : Rgb(90, 90, 90));
        x += w + 12;
    }
}

bool DrawFirstBoot() {
    Lock();
    const bool on = g_firstboot.on;
    const FirstBootCopy fb = g_firstboot;
    Unlock();
    if (!on)
        return false;
    const Ps4FirstBootView& v = fb.v;
    DrawBackground();
    FillBlend(0, 0, kWidth, kHeight, kBackground, 170);
    constexpr int kX = 260, kW = kWidth - 2 * kX;
    DrawBrand();
    FbSteps(kX, 196, v.step);
    const char* titles[kFirstBootSteps] = {N_("Choose your language"), N_("Your name in games"),
                                           N_("Add your games, keys and firmware")};
    DrawText(kTitleFont, kX, 226, titles[std::clamp(v.step, 0, 2)], kWhite, kX + kW);
    int y = 226 + kTitleFontHeight + 18;
    HintItem hints[3];
    int n = 0;
    if (v.step == kFirstBootLanguage) {
        y = FbParagraph(kX, y, N_("Welcome to Omni-Station! A few quick steps - change any of it later in Settings."),
                        kW, kText) + 24;
        const int rows = (v.count + 1) / 2, col_w = kW / 2, row_h = 66;
        for (int i = 0; i < v.count; i++) {
            const Ps4Language& l = ps4_lang_info(v.language[i]);
            const int cx = kX + (i / rows) * col_w, cy = y + (i % rows) * row_h;
            const bool sel = i == v.selected;
            if (sel)
                RoundRect(cx - 24, cy - 6, col_w - 40, row_h - 8, 26, Rgb(48, 48, 48));
            int tx = DrawText(kBold, cx, cy + (row_h - 8 - kBoldFontHeight) / 2 - 6, l.native, sel ? kWhite : kText,
                              cx + col_w - 60);
            if (strcmp(l.native, l.english) != 0)
                DrawText(kRegular, tx + 18, cy + (row_h - 8 - kStatusFontHeight) / 2 - 6, l.english, kDim, cx + col_w - 60);
            if (sel)
                Chevron(cx + col_w - 90, cy + (row_h - 8) / 2 - 6, 1, kWhite);
        }
        hints[n++] = {int(Button::Circle), nullptr, N_("Skip")};
        hints[n++] = {int(Button::Cross), nullptr, N_("Next")};
    } else if (v.step == kFirstBootName) {
        y = FbParagraph(kX, y,
                        N_("Games greet you with the name of the Switch profile. It was taken from your PS4 account - "
                           "change it if you like. Your saves stay as they are."),
                        kW, kText) + 50;
        RoundRect(kX - 24, y - 10, 760, kTitleFontHeight + 40, 30, Rgb(40, 40, 40));
        DrawTextRaw(kTitleFont, kX + 10, y + 10, fb.username[0] ? fb.username : "-", kWhite, kX + 720);
        y += kTitleFontHeight + 60;
        DrawText(kRegular, kX, y, N_("At most 10 characters. Settings > System > Username changes it later."), kDim, kX + kW);
        hints[n++] = {int(Button::Circle), nullptr, N_("Back")};
        if (v.keyboard)
            hints[n++] = {int(Button::Triangle), nullptr, N_("Change name")};
        hints[n++] = {int(Button::Cross), nullptr, N_("Next")};
    } else {
        y = FbParagraph(kX, y,
                        N_("Omni-Station plays your own games and needs a few files from your own Switch. Copy them "
                           "to the PS4 over FTP (GoldHEN's FTP server), then start Omni-Station again."),
                        kW, kText) + 30;
        const char* labels[3] = {N_("Keys (prod.keys, title.keys)"), N_("Firmware (.nca files)"),
                                 N_("Games (.nsp, .xci) and homebrew (.nro)")};
        const char* where[3] = {"/data/switch-emu/keys/", "/data/switch-emu/nand/system/Contents/registered/",
                                "/data/switch-emu/games/"};
        for (int i = 0; i < 3; i++) {
            Disc(kX + 10, y + kBoldFontHeight / 2, 9, v.items_ok[i] ? kWhite : kBad);
            int tx = DrawText(kBold, kX + 40, y, labels[i], kWhite, kX + kW);
            DrawText(kRegular, tx + 18, y + 4, v.items_ok[i] ? N_("found") : N_("missing"), v.items_ok[i] ? kDim : kBad,
                     kX + kW);
            y += kBoldFontHeight + 2;
            DrawText(kRegular, kX + 40, y, where[i], kDim, kX + kW);
            y += kStatusFontHeight + 22;
        }
        DrawText(kRegular, kX, y + 10, N_("Cross opens the Setup check: what is found and what is still missing."), kDim,
                 kX + kW);
        if (v.tester_note) // 0.9.0 (agent AC): the tester edition - controller payloads break the pads
            FbParagraph(kX, y + 10 + kStatusFontHeight + 24,
                        N_("Don't run controller payloads such as AnyPad or OneFamily while using Omni-Station; if "
                           "controllers stop working, restart the PS4."),
                        kW, kText);
        hints[n++] = {int(Button::Circle), nullptr, N_("Back")};
        hints[n++] = {int(Button::Cross), nullptr, N_("Setup check")};
    }
    DrawHints(hints, n);
    return true;
}

} // namespace

extern "C" void ps4_firstboot_show(const Ps4FirstBootView* view) {
    Lock();
    g_firstboot.on = view != nullptr;
    if (view) {
        g_firstboot.v = *view;
        CopyText(g_firstboot.username, sizeof(g_firstboot.username), view->username);
        g_firstboot.v.username = nullptr;
    }
    Unlock();
    g_dirty++;
}
