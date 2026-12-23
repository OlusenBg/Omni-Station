// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.7.0 (agent C): full pages - error screens and the setup guide (error_screen.h). Included at the
// end of status_screen.cpp (it uses its drawing helpers); tools/ui-preview gets it the same way.
// The launcher draws the page in place of its tabs (DrawFrame -> DrawPage); in game the frozen-game
// page is drawn into a swap chain image (ps4_status_draw_page).

#include "error_screen.h"

namespace {

// The page as set (copied: the caller's strings may go; the status thread reads it under Lock()).
struct PageCopy {
    int icon = kPageIconError;
    // (0.9.0 agent Y: larger, room for translations)
    char heading[192] = "", title[288] = "", body[3072] = "", detail[1024] = "", cross[160] = "", circle[160] = "";
    int items = 0;
    char item_label[kPageMaxItems][160] = {};
    char item_text[kPageMaxItems][768] = {};
    bool item_ok[kPageMaxItems] = {};
};
PageCopy g_page;
std::atomic<bool> g_page_on{false};

// Like CopyText, but keeps the '\n' between paragraphs / lines (0.9.0: and UTF-8).
void CopyLines(char* dst, size_t size, const char* src) {
    size_t i = 0;
    for (; src && src[i] && i + 1 < size; i++)
        dst[i] = src[i] == '\n' || static_cast<unsigned char>(src[i]) >= 32 ? src[i] : ' ';
    while (i > 0 && src && src[i] && (static_cast<unsigned char>(src[i]) & 0xC0) == 0x80)
        i--; // (not inside a character)
    dst[i] = 0;
}

// 0.9.0 (agent Y): page texts are translated whole when set (bodies are split into paragraphs).
const char* PageTr(const char* s) {
    return s ? Tr(s) : "";
}

void CopyPage(PageCopy& out, const Ps4Page& in) {
    out.icon = in.icon;
    CopyText(out.heading, sizeof(out.heading), PageTr(in.heading));
    CopyText(out.title, sizeof(out.title), PageTr(in.title));
    CopyLines(out.body, sizeof(out.body), PageTr(in.body));
    CopyLines(out.detail, sizeof(out.detail), PageTr(in.detail));
    CopyText(out.cross, sizeof(out.cross), PageTr(in.cross));
    CopyText(out.circle, sizeof(out.circle), PageTr(in.circle));
    out.items = std::clamp(in.items, 0, kPageMaxItems);
    for (int i = 0; i < out.items; i++) {
        CopyText(out.item_label[i], sizeof(out.item_label[i]), PageTr(in.item_label[i]));
        CopyText(out.item_text[i], sizeof(out.item_text[i]), PageTr(in.item_text[i]));
        out.item_ok[i] = in.item_ok[i];
    }
}

// The page's symbol in a ring: "!" (error), a clock (frozen), a check list (setup).
void DrawPageIcon(int cx, int cy, int icon) {
    const uint32_t c = icon == kPageIconSetup ? kWhite : kBad;
    Ring(cx, cy, 46, 4, c);
    if (icon == kPageIconError) {
        Line(cx, cy - 24, cx, cy + 8, 7, c);
        Disc(cx, cy + 22, 5, c);
    } else if (icon == kPageIconFrozen) {
        Line(cx, cy, cx, cy - 26, 5, c);
        Line(cx, cy, cx + 18, cy + 10, 5, c);
        Disc(cx, cy, 5, c);
    } else {
        for (int i = 0; i < 3; i++) {
            const int y = cy - 18 + i * 18;
            Disc(cx - 16, y, 4, c);
            Line(cx - 4, y, cx + 20, y, 4, c);
        }
    }
}

// Paragraphs ('\n' between them) wrapped in max_w; returns the y after them.
int DrawParagraphs(const Font& f, int x, int y, const char* text, int max_w, int max_lines, uint32_t color, int gap) {
    char para[3072];
    const char* p = text;
    while (*p) {
        const char* end = strchr(p, '\n');
        const size_t len = std::min(end ? size_t(end - p) : strlen(p), sizeof(para) - 1);
        memcpy(para, p, len);
        para[len] = 0;
        if (para[0])
            y = DrawWrapped(f, x, y, para, max_w, max_lines, color) + gap;
        if (!end)
            break;
        p = end + 1;
    }
    return y;
}

// The page into g_frame (any size of text: what doesn't fit is cut). backdrop: the launcher's glow
// behind it (else black: in game).
void NuDrawPageInto(const PageCopy& pg, bool backdrop); // 0.8.2 (agent J): the New interface's (ui_new.inc)
void DrawPageInto(const PageCopy& pg, bool backdrop) {
    if (UiNew())
        return NuDrawPageInto(pg, backdrop);
    if (backdrop) {
        DrawBackground();
        FillBlend(0, 0, kWidth, kHeight, kBackground, 150);
    } else {
        FillRect(0, 0, kWidth, kHeight, kBackground);
    }
    constexpr int kX = 300, kW = kWidth - 2 * kX, kTextX = kX + 130;
    DrawPageIcon(kX + 46, 214, pg.icon);
    if (pg.heading[0])
        DrawText(kBold, kTextX, 150, pg.heading, kFaint);
    DrawText(kTitleFont, kTextX, 194, pg.title, kWhite, kX + kW);
    int y = 330;
    y = DrawParagraphs(kRegular, kTextX, y, pg.body, kW - 130, 4, kText, 22);
    // The checklist.
    if (pg.items > 0)
        y += 6;
    for (int i = 0; i < pg.items; i++) {
        const uint32_t dot = pg.item_ok[i] ? kWhite : kBad;
        Disc(kTextX + 10, y + kBoldFontHeight / 2, 9, dot);
        DrawText(kBold, kTextX + 40, y, pg.item_label[i], pg.item_ok[i] ? kDim : kWhite, kX + kW);
        y += kBoldFontHeight + 2;
        y = DrawWrapped(kRegular, kTextX + 40, y, pg.item_text[i], kW - 170, 2, pg.item_ok[i] ? kFaint : kDim) + 16;
    }
    // Where the logs are: at the bottom, above the button hints.
    if (pg.detail[0]) {
        int lines = 1;
        for (const char* c = pg.detail; *c; c++)
            lines += *c == '\n';
        const int dy = std::max(y + 10, kHintY - 30 - lines * (kStatusFontHeight + 6));
        FillBlend(kTextX, dy - 18, kW - 130, 1, kWhite, kLineAlpha);
        int ly = dy;
        const char* p = pg.detail;
        while (*p) {
            const char* end = strchr(p, '\n');
            char line[600];
            const size_t len = std::min(end ? size_t(end - p) : strlen(p), sizeof(line) - 1);
            memcpy(line, p, len);
            line[len] = 0;
            DrawText(kRegular, kTextX, ly, line, kDim, kX + kW);
            ly += kStatusFontHeight + 6;
            if (!end)
                break;
            p = end + 1;
        }
    }
    HintItem hints[2];
    int n = 0;
    if (pg.circle[0])
        hints[n++] = {int(Button::Circle), nullptr, pg.circle};
    if (pg.cross[0])
        hints[n++] = {int(Button::Cross), nullptr, pg.cross};
    DrawHints(hints, n);
}

// DrawFrame (launcher on): the page instead of the launcher, if one is set.
bool DrawPage() {
    if (!g_page_on.load())
        return false;
    static PageCopy shown;
    Lock();
    shown = g_page;
    Unlock();
    DrawPageInto(shown, true);
    return true;
}

} // namespace

extern "C" {

void ps4_status_set_page(const Ps4Page* page) {
    if (page) {
        Lock();
        CopyPage(g_page, *page);
        Unlock();
    }
    g_page_on = page != nullptr;
    g_dirty++;
}

bool ps4_status_draw_page(uint32_t* dst, int pitch, const Ps4Page* page) {
    if (!dst || !page || pitch < kWidth)
        return false;
    // A scratch frame, kept (allocated once: in game memory may be short later). Without one, a
    // swap image as wide as the frame is drawn into directly.
    static uint32_t* frame = nullptr;
    if (!frame)
        frame = static_cast<uint32_t*>(malloc(kFrameBytes));
    const bool direct = !frame && pitch == kWidth;
    if (!frame && !direct)
        return false;
    static PageCopy copy;
    CopyPage(copy, *page);
    uint32_t* const saved = g_frame;
    g_frame = direct ? dst : frame;
    DrawPageInto(copy, false);
    g_frame = saved;
    if (!direct)
        for (int y = 0; y < kHeight; y++)
            memcpy(dst + size_t(y) * size_t(pitch), frame + size_t(y) * kWidth, size_t(kWidth) * 4);
    return true;
}

} // extern "C"
