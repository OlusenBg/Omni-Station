// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Tester mode's screens (0.7.0, tester_mode.h): the review after a game session (0-5 stars and a
// comment) and the save backup/restore messages, drawn over the launcher. Included at the end of
// status_screen.cpp (its drawing helpers); DrawFrame calls DrawTesterReview() instead of the
// launcher while one shows.

#include "tester_mode.h"

namespace {

struct ReviewScreen {
    bool on = false;
    int page = 0;
    char title[128] = ""; // (0.9.0 agent Y: larger, room for translations)
    char detail[320] = "";
    char comment[520] = "";
    char heading[288] = "";
    char text[1560] = ""; // may hold '\n' (paragraphs)
    char cross[120] = "", circle[120] = "", arrows[120] = "";
    const uint32_t* icon = nullptr;
    bool crashed = false;
    int stars = 0;
};
ReviewScreen g_review;

// Like CopyText, but keeps '\n' (0.9.0 agent Y: and UTF-8 - the launcher draws it now).
void CopyParagraphs(char* dst, size_t size, const char* src) {
    size_t n = 0;
    for (; src && src[n] && n + 1 < size; n++)
        dst[n] = src[n] == '\n' || static_cast<unsigned char>(src[n]) >= 32 ? src[n] : ' ';
    while (n > 0 && src && src[n] && (static_cast<unsigned char>(src[n]) & 0xC0) == 0x80)
        n--; // (not inside a character)
    dst[n] = 0;
}

// A five-pointed star centred at (cx, cy), outer radius r: anti-aliased (4 x 4 samples a pixel).
void DrawStar(int cx, int cy, int r, uint32_t color, uint32_t alpha) {
    float px[10], py[10];
    for (int i = 0; i < 10; i++) {
        const float a = -3.14159265f / 2 + float(i) * 3.14159265f / 5;
        const float rr = (i % 2) ? float(r) * 0.42f : float(r);
        px[i] = float(cx) + rr * std::cos(a);
        py[i] = float(cy) + rr * std::sin(a);
    }
    const auto inside = [&](float x, float y) {
        bool in = false;
        for (int i = 0, j = 9; i < 10; j = i++)
            if ((py[i] > y) != (py[j] > y) && x < (px[j] - px[i]) * (y - py[i]) / (py[j] - py[i]) + px[i])
                in = !in;
        return in;
    };
    for (int y = cy - r; y <= cy + r; y++) {
        if (y < 0 || y >= kHeight)
            continue;
        for (int x = cx - r; x <= cx + r; x++) {
            if (x < 0 || x >= kWidth)
                continue;
            int hits = 0;
            for (int sy = 0; sy < 4; sy++)
                for (int sx = 0; sx < 4; sx++)
                    hits += inside(float(x) + (float(sx) + 0.5f) / 4, float(y) + (float(sy) + 0.5f) / 4);
            if (hits)
                g_frame[y * kWidth + x] = Blend(g_frame[y * kWidth + x], color, alpha * uint32_t(hits) / 16);
        }
    }
}

void DrawCentered(const Font& f, int y, const char* text, uint32_t color) {
    DrawText(f, (kWidth - TextWidth(f, text)) / 2, y, text, color, kWidth);
}

// Paragraphs ('\n') wrapped in max_w, centred as a block at x; returns the y after them.
int DrawParagraphs(const Font& f, int x, int y, const char* text, int max_w, int max_lines, uint32_t color) {
    char para[1600];
    int lines = 0;
    while (*text && lines < max_lines) {
        size_t n = strcspn(text, "\n");
        const size_t take = std::min(n, sizeof(para) - 1);
        memcpy(para, text, take);
        para[take] = 0;
        const int before = y;
        y = para[0] ? DrawWrapped(f, x, y, para, max_w, max_lines - lines, color) : y + f.height / 2;
        lines += std::max(1, (y - before) / (f.height + 2));
        text += n;
        if (*text == '\n')
            text++;
    }
    return y;
}

bool NuDrawTesterReview(); // 0.8.2 (agent J): the New interface's (ui_new.inc)
bool DrawTesterReview() {
    if (UiNew())
        return NuDrawTesterReview();
    Lock();
    const ReviewScreen r = g_review;
    if (r.on && r.page != kReviewMessage)
        SetBackdrop(r.icon);
    Unlock();
    if (!r.on)
        return false;
    bool moving = UpdateBackdrop();
    RepaintBackground(0, kHeight);
    const double now = Elapsed();

    if (r.page == kReviewMessage) {
        FillBlend(0, 0, kWidth, kHeight, kShadow, 120);
        DrawBrand();
        constexpr int kW = 1200, kX = (kWidth - kW) / 2;
        DrawCentered(kTitleFont, 300, r.heading, kWhite);
        DrawParagraphs(kRegular, kX, 300 + kTitleFontHeight + 40, r.text, kW, 9, kText);
        HintItem hints[3];
        int n = 0;
        if (r.arrows[0])
            hints[n++] = {-1, N_("Left / Right"), r.arrows};
        if (r.cross[0])
            hints[n++] = {int(Button::Cross), nullptr, r.cross};
        if (r.circle[0])
            hints[n++] = {int(Button::Circle), nullptr, r.circle};
        if (n == 0) { // working: a spinner
            DrawSpinner(kWidth / 2, 800, now);
            moving = true;
        }
        DrawHints(hints, n);
    } else {
        DrawBrand();
        DrawCentered(kTitleFont, 110, r.crashed ? N_("The game stopped - how did it run?") : N_("How did it run?"), kWhite);
        GameEntry game{};
        CopyText(game.title, sizeof(game.title), r.title);
        game.icon = r.icon;
        game.accent = game.icon ? AverageColor(game.icon) : TileColor(game.title);
        constexpr int kCard = 200;
        DrawCard(static_cast<const GameEntry&>(game), (kWidth - kCard) / 2, 220, kCard, false);
        DrawCentered(kBold, 444, r.title, kWhite);
        DrawCentered(kRegular, 494, r.detail, kDim);
        if (r.crashed)
            DrawCentered(kRegular, 536, N_("This session ended without going back to the launcher. Its log is saved."), kBad);

        // The stars: filled up to the choice.
        constexpr int kStarR = 46, kStep = 132, kStarY = 640;
        const int x0 = kWidth / 2 - 2 * kStep;
        for (int i = 0; i < 5; i++) {
            const bool lit = i < r.stars;
            DrawStar(x0 + i * kStep, kStarY, kStarR, kWhite, lit ? 255 : 46);
        }
        static const char* const kWords[] = {N_("Didn't work"), N_("Unplayable"), N_("Major problems"), N_("Playable with problems"),
                                             N_("Minor problems"), N_("Perfect")};
        char words[320];
        snprintf(words, sizeof(words), "%s  -  %s", (r.stars == 1 ? TrF("{} star", r.stars) : TrF("{} stars", r.stars)).c_str(),
                 Tr(kWords[std::clamp(r.stars, 0, 5)]));
        DrawCentered(kBold, kStarY + kStarR + 30, words, kText);

        // The comment (after the keyboard), or what happens next.
        constexpr int kBoxW = 1100, kBoxX = (kWidth - kBoxW) / 2, kBoxY = 790, kBoxH = 160;
        if (r.page == kReviewConfirm || r.page == kReviewTyping) {
            RoundRect(kBoxX, kBoxY, kBoxW, kBoxH, 18, kShadow, 150);
            RoundOutline(kBoxX, kBoxY, kBoxW, kBoxH, 18, 2, kWhite, kLineAlpha);
            DrawText(kBold, kBoxX + 28, kBoxY + 16, N_("What went wrong?"), kDim, kBoxX + kBoxW - 28);
            char comment[520];
            CopyParagraphs(comment, sizeof(comment), r.comment);
            const char* shown = r.page == kReviewTyping ? N_("Type on the keyboard, then press Done.")
                                : comment[0]         ? comment
                                : r.text[0]          ? r.text
                                                     : N_("No comment.");
            DrawWrapped(kRegular, kBoxX + 28, kBoxY + 16 + kBoldFontHeight + 8, shown, kBoxW - 56, 2,
                        comment[0] && r.page != kReviewTyping ? kText : kDim);
        } else {
            DrawCentered(kRegular, kBoxY + 20,
                         r.stars == 5 ? N_("Perfect: Cross saves the review.") : N_("Cross: tell us what went wrong (PS4 keyboard)."),
                         kDim);
        }
        HintItem hints[3];
        int n = 0;
        if (r.page == kReviewStars) {
            hints[n++] = {-1, N_("Left / Right"), N_("Stars")};
            hints[n++] = {int(Button::Cross), nullptr, r.stars == 5 ? N_("Save") : N_("Next")};
            hints[n++] = {int(Button::Circle), nullptr, N_("Skip")};
        } else if (r.page == kReviewConfirm) {
            hints[n++] = {int(Button::Cross), nullptr, N_("Save")};
            hints[n++] = {int(Button::Triangle), nullptr, N_("Change comment")};
            hints[n++] = {int(Button::Circle), nullptr, N_("Back")};
        }
        DrawHints(hints, n);
    }
    DrawToast(now);
    moving |= g_toast[0] && now < g_toast_until;
    g_animating = moving;
    return true;
}

} // namespace

extern "C" void ps4_review_show(const Ps4ReviewView* v) {
    Lock();
    if (!v) {
        g_review.on = false;
    } else {
        ReviewScreen& r = g_review;
        r.on = true;
        r.page = v->page;
        CopyText(r.title, sizeof(r.title), v->title);
        CopyText(r.detail, sizeof(r.detail), v->detail ? Tr(v->detail) : "");
        CopyParagraphs(r.comment, sizeof(r.comment), v->comment);
        CopyText(r.heading, sizeof(r.heading), v->heading ? Tr(v->heading) : "");
        CopyParagraphs(r.text, sizeof(r.text), v->text ? Tr(v->text) : ""); // (0.9.0: translated whole)
        CopyText(r.cross, sizeof(r.cross), v->cross ? Tr(v->cross) : "");
        CopyText(r.circle, sizeof(r.circle), v->circle ? Tr(v->circle) : "");
        CopyText(r.arrows, sizeof(r.arrows), v->arrows ? Tr(v->arrows) : "");
        r.icon = v->icon;
        r.crashed = v->crashed;
        r.stars = v->stars;
    }
    Unlock();
    g_dirty++;
}
