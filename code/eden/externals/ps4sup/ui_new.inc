// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.8.2 (agent J): the "New" launcher interface. Settings > Launcher > Interface picks New or Old;
// Old is status_screen.cpp's drawing, untouched. Included at the very end of status_screen.cpp (it
// reuses that file's renderer, fonts and helpers; no new assets); each Old screen function has a
// one-line hook at its top that hands over to the Nu* version here while New is on.
//
// The look follows the logo ("Halves": two white controller halves on black, flat where they meet,
// slid out of line). Black, white and greys; ONE accent colour, amber, for the focus, toasts and
// error marks only. The focus always looks the same: a "plate" shaped like one of the logo's halves
// lying down (flat on the left, rounded on the right) with an amber bar on its flat side, and the
// focused thing slid a little out of line. No coloured glow behind the screens (plain black, which
// also skips the backdrop's two 2 MB buffers).
//
// Which interface: launcher.txt's "ui" (1 New, the default; 0 Old), read once per process the first
// time anything is drawn (the splash, a game's loading screen and Home menu, pages in game), then set
// live by the launcher (ps4_launcher_set_ui). The flag file /data/switch-emu/new-ui-off forces Old.

namespace {

// --- the New theme -------------------------------------------------------------------------------

struct UiTheme {
    uint32_t ground;    // the screen: true black, the logo's ground
    uint32_t panel;     // a side panel (settings categories, the Home menu)
    uint32_t plate;     // the focus plate; dialogs, boxes
    uint32_t line;      // hairlines, idle outlines, empty tracks, unlit stars
    uint32_t dim;       // secondary text
    uint32_t text;      // body text
    uint32_t bright;    // titles, focused labels, the logo
    uint32_t accent;    // amber: the focus bar, toasts, error marks - nothing else
    uint32_t on_accent; // text on the accent
    int bar;            // the focus bar's thickness
    int lift;           // how far a focused card slides up, out of line (the logo's halves)
    int plate_r;        // the plate's rounded side
    int box_r;          // boxes, panels, outlines
};
constexpr UiTheme kNu{
    Rgb(0, 0, 0),       Rgb(14, 14, 14),    Rgb(38, 38, 38),  Rgb(58, 58, 58),
    Rgb(156, 156, 156), Rgb(228, 228, 228), Rgb(255, 255, 255),
    Rgb(255, 170, 0),   Rgb(0, 0, 0),
    8, 16, 22, 16,
};

// Geometry shared by the New pages.
constexpr int kNuHeaderH = 112;   // the header (brand, tabs, clock); page cross-fades start below it
constexpr int kNuPanelW = 600;    // settings: the categories' panel
constexpr int kNuLoadX = kM, kNuLoadY = 300; // the loading screen's card (the launch zoom ends there)

std::atomic<int> g_ui_mode{-1};         // -1 not read yet, 0 Old, 1 New
std::atomic<bool> g_ui_switched{false}; // changed while running: the launcher cross-fades into it

// launcher.txt's "ui" and the off switch (once per process).
int UiReadPref() {
    struct stat st;
    const bool off = stat("/data/switch-emu/new-ui-off", &st) == 0;
    int ui = 1;
    if (FILE* f = fopen("/data/switch-emu/launcher.txt", "r")) {
        char key[32];
        int value = 0;
        while (fscanf(f, "%31s %d", key, &value) == 2)
            if (strcmp(key, "ui") == 0)
                ui = value ? 1 : 0;
        fclose(f);
    }
    if (ps4_boot_trace)
        ps4_boot_trace(off ? "interface: Old (new-ui-off)" : ui ? "interface: New" : "interface: Old (Settings)");
    return off ? 0 : ui;
}

bool UiNew() {
    int m = g_ui_mode.load(std::memory_order_relaxed);
    if (m < 0) {
        int expected = -1;
        g_ui_mode.compare_exchange_strong(expected, UiReadPref());
        m = g_ui_mode.load();
    }
    return m == 1;
}

// --- New drawing helpers -------------------------------------------------------------------------

// FillRect clipped on every side.
void NuFill(int x, int y, int w, int h, uint32_t color) {
    const int x0 = std::max(x, 0), y0 = std::max(y, 0), x1 = std::min(x + w, kWidth), y1 = std::min(y + h, kHeight);
    for (int row = y0; row < y1; row++)
        std::fill(g_frame + size_t(row) * kWidth + x0, g_frame + size_t(row) * kWidth + std::max(x0, x1), color);
}

// The focus plate: one of the logo's halves lying down - flat on the left (where the accent bar
// sits), rounded on the right. bg: the colour under it; t: how much it shows (0..1).
void NuPlate(int x, int y, int w, int h, uint32_t bg, float t = 1.0f, uint32_t color = kNu.plate) {
    if (t <= 0.01f || w <= 0 || h <= 0)
        return;
    const uint32_t c = Mix(bg, color, std::min(t, 1.0f));
    const int r = std::min(kNu.plate_r, std::min(h, w) / 2);
    RoundRect(x, y, w, h, r, c);
    NuFill(x, y, r, h, c);
}

// The accent bar on a plate's flat side (vertical) or under a card (horizontal, centred).
void NuBar(int x, int y, int h, uint32_t bg, float t = 1.0f) {
    if (t > 0.01f)
        NuFill(x, y, kNu.bar, h, Mix(bg, kNu.accent, std::min(t, 1.0f)));
}
void NuUnderBar(int x, int y, int w, float t) {
    const int bw = int(float(w) * Ease(t));
    if (bw > 2)
        RoundRect(x + (w - bw) / 2, y, bw, kNu.bar, kNu.bar / 2, kNu.accent);
}

// An error mark: a small amber disc with a black "!" (beside error titles and missing items).
void NuErrorMark(int cx, int cy, int r) {
    Disc(cx, cy, r, kNu.accent);
    const int s = std::max(2, r / 5);
    NuFill(cx - s / 2, cy - r / 2, s + 1, r * 5 / 8, kNu.on_accent);
    NuFill(cx - s / 2, cy + r / 3, s + 1, s + 1, kNu.on_accent);
}

// "SOMETHING WENT WRONG" -> "Something went wrong" (the callers' headings are in capitals).
void NuSentenceCase(char* text, size_t size) {
    // 0.9.0 (agent Y): UTF-8 - Latin-1, Latin Extended-A and Cyrillic capitals too, Turkish I/İ.
    const bool turkish = strcmp(ps4_lang_info(ps4_lang_current()).code, "tr") == 0;
    std::string out;
    bool first = true;
    for (const char* p = text; *p;) {
        const int n = ps4_utf8_len(p);
        uint32_t c = static_cast<unsigned char>(*p);
        if (n == 2)
            c = ((c & 0x1F) << 6) | (static_cast<unsigned char>(p[1]) & 0x3F);
        const bool upper = (c >= 'A' && c <= 'Z') || (c >= 0xC0 && c <= 0xDE && c != 0xD7) ||
                           (c >= 0x100 && c <= 0x17F && c != 0x130 && c != 0x131 && c != 0x138 && c != 0x149 &&
                            (((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E)) ? (c % 2 == 1) : (c % 2 == 0))) ||
                           (c >= 0x400 && c <= 0x42F) || c == 0x130;
        const bool letter = upper || (c >= 'a' && c <= 'z') || c >= 0xC0;
        if (upper && !first) {
            uint32_t l = c;
            if (c == 'I' && turkish)
                l = 0x131; // ı
            else if (c == 0x130)
                l = 'i';
            else if (c < 0x80 || (c >= 0xC0 && c <= 0xDE))
                l = c + 32;
            else if (c >= 0x100 && c <= 0x17F)
                l = c + 1;
            else if (c >= 0x410 && c <= 0x42F)
                l = c + 32;
            else if (c >= 0x400 && c <= 0x40F)
                l = c + 80;
            if (l < 0x80) {
                out += char(l);
            } else {
                out += char(0xC0 | (l >> 6));
                out += char(0x80 | (l & 0x3F));
            }
        } else {
            out.append(p, size_t(n));
        }
        if (letter)
            first = false;
        p += n;
    }
    if (out.size() < size)
        memcpy(text, out.c_str(), out.size() + 1);
}

// The logo (64 px) and the name; returns the x after them.
int NuBrand(int y = 30) {
    for (int ly = 0; ly < kLogoSize; ly++)
        for (int lx = 0; lx < kLogoSize; lx++) {
            const uint32_t p = kLogoPixels[ly * kLogoSize + lx];
            uint32_t& dst = g_frame[(y + ly) * kWidth + kM + lx];
            dst = Blend(dst, p, p >> 24);
        }
    const int x = kM + kLogoSize + 18;
    return DrawText(kBold, x, y + (kLogoSize - kBoldFontHeight) / 2, kAppName, kNu.bright);
}

void NuClock(int right, int y) {
    const time_t clock_now = time(nullptr);
    if (const tm* local = localtime(&clock_now)) {
        char clock_text[16];
        snprintf(clock_text, sizeof(clock_text), "%d:%02d", local->tm_hour, local->tm_min);
        DrawText(kRegular, right - TextWidth(kRegular, clock_text), y, clock_text, kNu.dim);
    }
}

// A switch: off - a grey outline and knob; on - a white track with a black knob.
void NuToggle(int x_right, int y, float pos) {
    constexpr int kW = 64, kH = 34;
    const int x = x_right - kW;
    if (pos < 1)
        RoundOutline(x, y, kW, kH, kH / 2, 2, kNu.line, uint32_t(255 * (1 - pos)));
    if (pos > 0)
        RoundRect(x, y, kW, kH, kH / 2, kNu.bright, uint32_t(255 * pos));
    const int knob = x + kH / 2 + int(float(kW - kH) * Ease(pos));
    Disc(knob, y + kH / 2, kH / 2 - 7, Mix(kNu.dim, kNu.ground, pos));
}

// The 256 px logo's left or right half at (cx, cy) (the whole logo's centre), scaled and faded:
// the splash slides the two halves together.
void NuLogoHalf(int cx, int cy, float scale, float alpha, bool left) {
    const int size = int(kLogoBigSize * scale);
    if (size < 2 || alpha <= 0)
        return;
    const int x0 = cx - size / 2, y0 = cy - size / 2;
    const float step = float(kLogoBigSize - 1) / float(size - 1);
    const int split = size / 2;
    for (int y = 0; y < size; y++) {
        const int fy = y0 + y;
        if (fy < 0 || fy >= kHeight)
            continue;
        const float sy = float(y) * step;
        const int iy = std::min(int(sy), kLogoBigSize - 2);
        const float wy = sy - float(iy);
        for (int x = left ? 0 : split; x < (left ? split : size); x++) {
            const int fx = x0 + x;
            if (fx < 0 || fx >= kWidth)
                continue;
            const float sx = float(x) * step;
            const int ix = std::min(int(sx), kLogoBigSize - 2);
            const float wx = sx - float(ix);
            const uint32_t* row0 = kLogoBigPixels + iy * kLogoBigSize + ix;
            const uint32_t* row1 = row0 + kLogoBigSize;
            float c[4];
            for (int k = 0; k < 4; k++) {
                const int sh = k * 8;
                const float top = float((row0[0] >> sh) & 255) * (1 - wx) + float((row0[1] >> sh) & 255) * wx;
                const float bottom = float((row1[0] >> sh) & 255) * (1 - wx) + float((row1[1] >> sh) & 255) * wx;
                c[k] = top * (1 - wy) + bottom * wy;
            }
            const uint32_t a = uint32_t(c[3] * alpha);
            if (a == 0)
                continue;
            const uint32_t px = uint32_t(c[0]) | (uint32_t(c[1]) << 8) | (uint32_t(c[2]) << 16);
            uint32_t& dst = g_frame[size_t(fy) * kWidth + size_t(fx)];
            dst = Blend(dst, px, std::min(a, 255u));
        }
    }
}

// --- the launcher --------------------------------------------------------------------------------

struct NuAnim {
    float tab_x = -1, tab_w = 0;
    float grid_scroll = 0;
    float grow[kMaxGames] = {};
    float shelf_pos = -1;
    float cat_bar = -1, row_bar = -1, row_scroll = 0, rows_fade = 1;
    int rows_cat = -1;
    float toggle[kMaxSettings] = {};
    bool toggle_known[kMaxSettings] = {};
    float help_fade = 1;
    int help_key = -1;
    float page_fade = 0;
    int last_tab = -1, last_layout = -1;
    char last_scope[96] = "";
    int sel_x = 0, sel_y = 0, sel_size = 0; // where the selected card was last drawn (the launch zoom)
    int header_end = 0;                     // where the header's tabs end (0: no header on this screen)
    double last = 0;
} g_nu;

// The selected game's title (large) and its details line; the details stop at max_x (the hints).
void NuGameCaption(const GameEntry& g, int y, int details_max_x, bool details) {
    char title[256];
    CopyText(title, sizeof(title), g.title);
    Ellipsize(kTitleFont, title, sizeof(title), kRightEdge - kM);
    DrawText(kTitleFont, kM, y, title, kNu.bright, kWidth);
    if (!details) // (the line holds N_("Connect a controller"))
        return;
    const char* played = g.played[0] ? g.played : N_("Not played yet");
    const char* parts[] = {played, g.last, g.detail};
    DrawDotted(kRegular, kM, kHintY + 1, parts, 3, kNu.dim, details_max_x);
}

int NuHintsWidth(const HintItem* items, int n) {
    int w = 0;
    for (int i = 0; i < n; i++)
        w += HintItemWidth(items[i]) + (i + 1 < n ? 40 : 0);
    return w;
}

// Grid: 7 columns (Up/Down move by a row of 7), three rows at a time. The selected card slides up
// out of line with an amber bar growing under it; its title, large, below the grid.
bool NuGamesGrid(int game_sel, int game_count, float k, int hints_w) {
    constexpr int kCols = kLauncherColumns, kRows = 3, kTop = 150;
    constexpr int kGapX = (kRightEdge - kM - kCols * kTile) / (kCols - 1), kPitchX = kTile + kGapX;
    constexpr int kPitchY = kTile + 40, kBottom = kTop + (kRows - 1) * kPitchY + kTile;
    bool moving = false;
    const int rows = (game_count + kCols - 1) / kCols;
    const int sel_row = game_sel / kCols;
    const int first_row = rows <= kRows ? 0 : std::clamp(sel_row - 1, 0, rows - kRows);
    moving |= Approach(g_nu.grid_scroll, float(first_row * kPitchY), k);
    const int scroll = int(g_nu.grid_scroll);
    for (int i = 0; i < game_count; i++)
        moving |= ApproachUnit(g_nu.grow[i], i == game_sel ? 1.0f : 0.0f, k);
    Lock();
    const auto draw = [&](int i) {
        const int x = kM + (i % kCols) * kPitchX, y = kTop + (i / kCols) * kPitchY - scroll;
        if (y + kTileSel < kTop - 60 || y > kBottom + 30)
            return;
        const float e = Ease(g_nu.grow[i]);
        const int size = kTile + int(float(kTileSel - kTile) * e);
        const int off = (size - kTile) / 2, lift = int(float(kNu.lift) * e);
        const int cx = x - off, cy = y - off - lift;
        DrawCardImage(g_games[i], cx, cy, size);
        if (g_nu.grow[i] > 0.01f)
            NuUnderBar(cx, cy + size + 12, size, g_nu.grow[i]);
        if (i == game_sel)
            g_nu.sel_x = cx, g_nu.sel_y = cy, g_nu.sel_size = size;
    };
    for (int i = 0; i < game_count; i++)
        if (i != game_sel)
            draw(i);
    draw(game_sel); // last: on top
    const GameEntry info = g_games[game_sel]; // (its scaled copies aren't used below)
    const bool has_pad = g_has_pad;
    Unlock();
    // What scrolled past the grid's top and bottom.
    NuFill(0, 0, kWidth, kTop - 40, kNu.ground);
    NuFill(0, kBottom + 22, kWidth, kHeight - kBottom - 22, kNu.ground);
    if (rows > kRows) { // a scroll bar at the right edge
        const int track_x = kWidth - 52, track_h = kBottom - kTop;
        NuFill(track_x, kTop, 4, track_h, kNu.line);
        const int thumb_h = std::max(48, track_h * kRows / rows);
        const int thumb_y = kTop + int(float(track_h - thumb_h) * (g_nu.grid_scroll / float((rows - kRows) * kPitchY)));
        RoundRect(track_x, thumb_y, 4, thumb_h, 2, kNu.bright);
    }
    NuGameCaption(info, kBottom + 30, kRightEdge - hints_w - 48, has_pad);
    return moving;
}

// Shelf: one row, the selected card first and large with the amber bar under it; its title, details
// and the two actions below.
bool NuGamesShelf(int game_sel, int game_count, float k) {
    constexpr int kTop = 150, kPitch = kShelfTile + 28, kExtra = kShelfBig - kShelfTile;
    bool moving = false;
    if (g_nu.shelf_pos < 0)
        g_nu.shelf_pos = float(game_sel);
    moving |= ApproachUnit(g_nu.shelf_pos, float(game_sel), k);
    const float s = g_nu.shelf_pos;
    Lock();
    for (int i = game_count - 1; i >= 0; i--) { // right to left: the big card overlaps none
        const float d = float(i) - s;
        const int x = kM + int(d * float(kPitch) + float(kExtra) * std::clamp(d, 0.0f, 1.0f));
        const int size = kShelfTile + int(float(kExtra) * std::max(0.0f, 1.0f - std::fabs(d)));
        if (x > kWidth || x + size < kM - kPitch / 2 || d <= -0.999f)
            continue;
        DrawCardImage(g_games[i], x, kTop, size);
    }
    g_nu.sel_x = kM, g_nu.sel_y = kTop, g_nu.sel_size = kShelfBig;
    const GameEntry info = g_games[game_sel];
    Unlock();
    NuFill(0, 0, kM, kHeight, kNu.ground); // a card gliding out at the left
    RoundRect(kM, kTop + kShelfBig + 14, kShelfBig, kNu.bar, kNu.bar / 2, kNu.accent);
    int y = kTop + kShelfBig + 50;
    char title[256];
    CopyText(title, sizeof(title), info.title);
    Ellipsize(kTitleFont, title, sizeof(title), kRightEdge - kM);
    DrawText(kTitleFont, kM, y, title, kNu.bright, kWidth);
    y += kTitleFontHeight + 2;
    const char* played = info.played[0] ? info.played : N_("Not played yet");
    const char* parts[] = {played, info.last, info.detail};
    DrawDotted(kRegular, kM, y, parts, 3, kNu.text, kRightEdge);
    y += kStatusFontHeight + 44;
    // The actions as buttons (what Cross and Square do): Play filled white, Game settings outlined.
    const int r = 14, h = 64;
    const int w = 52 + TextWidth(kBold, N_("Play")) + 44;
    RoundRect(kM, y, w, h, h / 2, kNu.bright);
    const int cx = kM + 24 + r, cy = y + h / 2;
    Line(cx - 6, cy - 6, cx + 6, cy + 6, 3, kNu.ground);
    Line(cx - 6, cy + 6, cx + 6, cy - 6, 3, kNu.ground);
    Ring(cx, cy, r, 2, kNu.ground);
    DrawText(kBold, cx + r + 14, y + (h - kBoldFontHeight) / 2, N_("Play"), kNu.ground);
    const int x2 = kM + w + 20, w2 = 52 + TextWidth(kBold, N_("Game settings")) + 44;
    RoundOutline(x2, y, w2, h, h / 2, 2, kNu.line);
    const int cx2 = x2 + 24 + r;
    RoundOutline(cx2 - 7, cy - 7, 15, 15, 2, 2, kNu.bright);
    Ring(cx2, cy, r, 2, kNu.bright);
    DrawText(kBold, cx2 + r + 14, y + (h - kBoldFontHeight) / 2, N_("Game settings"), kNu.text);
    return moving;
}

// Settings: a dark panel on the left with whose settings these are and the categories; the
// category's rows on the right, the focused one on the plate; its help under them.
bool NuSettingsPage(int setting_sel, int setting_count, bool rows_focus, const char* scope, float k, int& sel_kind,
                    int& sel_status) {
    constexpr int kCatX = kM, kListTop = 262, kCatH = 66, kPlateX = kM - 28;
    constexpr int kPaneX = kNuPanelW + 80, kPaneR = kRightEdge, kRowH = 76, kRowsBottom = 836, kHelpY = 870;
    constexpr int kShift = 12; // the focused label slides this far right (out of line)
    bool moving = false;
    static SettingEntry rows[kMaxSettings];
    Lock();
    const int n = std::min(setting_count, kMaxSettings);
    memcpy(rows, g_settings, sizeof(SettingEntry) * size_t(n));
    GameEntry game{};
    constexpr int kIcon = 72;
    if (scope[0] && g_game_count > 0) {
        game = g_games[std::clamp(g_game_sel, 0, g_game_count - 1)];
        game.small = const_cast<uint32_t*>(ScaledOnce(game.icon, kIcon));
        game.small_size = game.small ? kIcon : 0;
        game.big = nullptr, game.big_size = 0;
        if (!game.small)
            game.icon = nullptr;
    }
    Unlock();
    const int sel = std::clamp(setting_sel, 0, std::max(0, n - 1));
    sel_kind = n > 0 ? rows[sel].kind : kSettingText;
    sel_status = n > 0 ? rows[sel].status : 0;
    int cat_first[kMaxSettings], cat_count = 0, sel_cat = 0;
    for (int i = 0; i < n; i++) {
        if (i == 0 || strcmp(rows[i].group, rows[i - 1].group) != 0)
            cat_first[cat_count++] = i;
        if (i == sel)
            sel_cat = cat_count - 1;
    }
    NuFill(0, kNuHeaderH + 16, kNuPanelW, kHeight - kNuHeaderH - 16, kNu.panel);
    if (n == 0)
        return false;
    const int first = cat_first[sel_cat];
    const int last = sel_cat + 1 < cat_count ? cat_first[sel_cat + 1] : n;
    const int sel_in_cat = sel - first;

    // Categories: the plate glides; with the focus here it carries the amber bar.
    if (g_nu.cat_bar < 0)
        g_nu.cat_bar = float(sel_cat);
    moving |= ApproachUnit(g_nu.cat_bar, float(sel_cat), k * 1.3f);
    const int bar_y = kListTop + int(g_nu.cat_bar * float(kCatH));
    if (!rows_focus) {
        NuPlate(kPlateX, bar_y, kNuPanelW - kPlateX - 40, kCatH - 8, kNu.panel);
        NuBar(kPlateX, bar_y, kCatH - 8, kNu.panel);
    } else {
        NuFill(kPlateX, bar_y + 16, 4, kCatH - 40, kNu.bright); // where the rows belong
    }
    for (int c = 0; c < cat_count; c++) {
        const int y = kListTop + c * kCatH;
        const bool on = c == sel_cat;
        const float cover = rows_focus ? 0.0f : std::clamp(1.0f - std::fabs(g_nu.cat_bar - float(c)), 0.0f, 1.0f);
        const Font& f = on ? kBold : kRegular;
        DrawText(f, kCatX + int(float(kShift) * cover), y + (kCatH - 8 - f.height) / 2, rows[cat_first[c]].group,
                 on ? kNu.bright : Mix(kNu.dim, kNu.bright, cover), kNuPanelW - 40);
    }

    // The category's rows.
    if (g_nu.rows_cat != sel_cat) {
        if (g_nu.rows_cat >= 0)
            g_nu.rows_fade = 0, g_nu.row_bar = float(sel_in_cat), g_nu.row_scroll = 0;
        g_nu.rows_cat = sel_cat;
    }
    moving |= ApproachUnit(g_nu.rows_fade, 1.0f, k * 1.2f);
    const uint32_t op = uint32_t(256 * Ease(g_nu.rows_fade));
    const int count = last - first, view = kRowsBottom - kListTop;
    const int target = std::clamp(sel_in_cat * kRowH - view / 2 + kRowH, 0, std::max(0, count * kRowH - view));
    moving |= Approach(g_nu.row_scroll, float(target), k);
    const int scroll = int(g_nu.row_scroll);
    if (g_nu.row_bar < 0)
        g_nu.row_bar = float(sel_in_cat);
    moving |= ApproachUnit(g_nu.row_bar, float(sel_in_cat), k * 1.4f);
    if (rows_focus) {
        const int py = kListTop + int(g_nu.row_bar * float(kRowH)) - scroll;
        NuPlate(kPaneX - 28, py, kPaneR - kPaneX + 48, kRowH - 8, kNu.ground);
        NuBar(kPaneX - 28, py, kRowH - 8, kNu.ground);
    }
    const int vr = kPaneR - 8;
    for (int j = 0; j < count; j++) {
        const int i = first + j;
        const SettingEntry& e = rows[i];
        const int y = kListTop + j * kRowH - scroll, mid = y + (kRowH - 8) / 2;
        if (y < kListTop - kRowH / 2 || y + kRowH > kRowsBottom + kRowH / 2)
            continue;
        const float cover = rows_focus ? std::clamp(1.0f - std::fabs(g_nu.row_bar - float(j)), 0.0f, 1.0f) : 0.0f;
        const bool hl = cover > 0.5f;
        const int lx = kPaneX + int(float(kShift) * cover);
        if (e.changed) // a game's own value
            Disc(kPaneX - 12, mid, 5, kNu.bright);
        DrawText(hl ? kBold : kRegular, lx, mid - (hl ? kBoldFontHeight : kStatusFontHeight) / 2, e.label,
                 hl ? kNu.bright : kNu.text, vr - 220, op);
        if (e.kind == kSettingToggle) {
            const float on = strcmp(e.value, "On") == 0 ? 1.0f : 0.0f;
            if (!g_nu.toggle_known[i])
                g_nu.toggle[i] = on, g_nu.toggle_known[i] = true;
            moving |= ApproachUnit(g_nu.toggle[i], on, k * 1.4f);
            NuToggle(vr, mid - 17, g_nu.toggle[i]);
            continue;
        }
        const uint32_t vc = e.kind == kSettingAction ? (hl ? kNu.text : kNu.dim) : kNu.bright;
        int right = vr;
        if (e.kind == kSettingChoice && hl) {
            Chevron(right - 6, mid, 1, kNu.bright);
            right -= 30;
        } else if (e.kind == kSettingAction) {
            Chevron(right - 6, mid, 1, hl ? kNu.bright : kNu.line);
            right -= 30;
        }
        char value[256];
        CopyText(value, sizeof(value), e.value);
        Ellipsize(kBold, value, sizeof(value), vr - kPaneX - 420);
        const int vw = TextWidth(kBold, value);
        DrawText(kBold, right - vw, mid - kBoldFontHeight / 2, value, vc, kWidth, op);
        if (e.kind == kSettingChoice && hl)
            Chevron(right - vw - 24, mid, -1, kNu.bright);
        if (e.status > 0)
            Disc(right - vw - 24, mid, 7, kNu.bright);
        else if (e.status < 0)
            NuErrorMark(right - vw - 30, mid, 13);
    }
    // What scrolled past the rows' ends; then what sits there.
    NuFill(kNuPanelW, kNuHeaderH, kWidth - kNuPanelW, kListTop - 24 - kNuHeaderH, kNu.ground);
    NuFill(kNuPanelW, kRowsBottom + 4, kWidth - kNuPanelW, kHeight - kRowsBottom - 4, kNu.ground);
    DrawText(kTitleFont, kPaneX, 134, rows[first].group, kNu.bright, kWidth);
    if (scope[0]) {
        DrawCardImage(game, kCatX, 146, kIcon);
        char title[256];
        CopyText(title, sizeof(title), game.title);
        Ellipsize(kBold, title, sizeof(title), kNuPanelW - kCatX - kIcon - 60);
        DrawText(kBold, kCatX + kIcon + 20, 146, title, kNu.bright);
        DrawText(kRegular, kCatX + kIcon + 20, 146 + kBoldFontHeight, scope, kNu.dim);
    } else {
        DrawText(kBold, kCatX, 146, N_("All games"), kNu.bright);
        DrawText(kRegular, kCatX, 146 + kBoldFontHeight, N_("Every game uses these"), kNu.dim);
    }
    // Help: the focused row's, or the category's purpose.
    const int key = rows_focus ? sel : -1 - sel_cat;
    if (key != g_nu.help_key)
        g_nu.help_key = key, g_nu.help_fade = 0;
    moving |= ApproachUnit(g_nu.help_fade, 1.0f, k);
    const char* help = rows_focus ? rows[sel].help : CategoryBlurb(rows[first].group);
    NuFill(kPaneX - 28, kHelpY - 24, kPaneR - kPaneX + 48, 2, kNu.line);
    DrawWrapped(kRegular, kPaneX, kHelpY, help, kPaneR - kPaneX, 2, kNu.dim, uint32_t(256 * Ease(g_nu.help_fade)));
    return moving;
}

bool NuControllersPage() {
    Ps4LauncherPad pads[kLauncherMaxPads];
    Lock();
    const int n = std::min(g_pad_count, kLauncherMaxPads);
    memcpy(pads, g_pads, sizeof(Ps4LauncherPad) * size_t(n));
    Unlock();
    if (n == 0) {
        DrawText(kTitleFont, kM, 380, N_("No controller"), kNu.bright);
        DrawText(kRegular, kM, 380 + kTitleFontHeight + 12,
                 N_("Turn on a DualShock 4 and sign in with it: each signed-in user's controller is a player."), kNu.text);
        return false;
    }
    constexpr int kTop = 150, kH = 660, kGap = 36;
    const int w = std::min(560, (kRightEdge - kM - (n - 1) * kGap) / n);
    const int x0 = (kWidth - (n * w + (n - 1) * kGap)) / 2;
    const float s = std::min(1.25f, float(w - 30) / 400.0f);
    for (int i = 0; i < n; i++) {
        const Ps4LauncherPad& p = pads[i];
        const int x = x0 + i * (w + kGap);
        RoundOutline(x, kTop, w, kH, kNu.box_r, 2, kNu.line);
        const uint32_t light = Rgb(uint8_t(p.light >> 16), uint8_t(p.light >> 8), uint8_t(p.light));
        char player[96];
        snprintf(player, sizeof(player), "%s", TrF("Player {}", p.player).c_str());
        Disc(x + 44, kTop + 52, 9, p.connected ? light : kNu.line); // the light bar's own colour
        DrawText(kBold, x + 66, kTop + 52 - kBoldFontHeight / 2, player, kNu.bright);
        char name[32];
        CopyText(name, sizeof(name), p.name);
        Ellipsize(kRegular, name, sizeof(name), w - 70);
        DrawText(kRegular, x + 34, kTop + 84, name, kNu.dim);
        DrawPad(p, x + w / 2, kTop + 360, s);
        const char* status = !p.connected                     ? N_("Controller off")
                             : (p.rumble_big | p.rumble_small) ? N_("Rumbling")
                             : p.buttons || p.touches          ? N_("Input")
                                                               : N_("Connected");
        const int sw = TextWidth(kBold, status);
        const int sx = x + (w - sw) / 2, sy = kTop + kH - 76;
        if (!p.connected)
            NuErrorMark(sx - 26, sy + kBoldFontHeight / 2, 13);
        DrawText(kBold, sx, sy, status, p.connected ? kNu.text : kNu.bright);
    }
    DrawText(kRegular, x0, kTop + kH + 30, N_("Players follow sign-in order. Press L2 or R2 to test a controller's rumble."),
             kNu.dim);
    return false;
}

// A message box: a plate with the amber bar down its flat side, over the dimmed launcher.
void NuDrawDialog() {
    Lock();
    const DialogText d = g_dialog;
    Unlock();
    if (!d.on)
        return;
    FillBlend(0, 0, kWidth, kHeight, kNu.ground, 200);
    constexpr int kW = 1080, kPad = 64;
    char lines[16][640]; // 0.9.0 (agent Y): room for translated lines
    int count = 0;
    for (const char* p = d.body; *p && count < 16;) {
        const char* eol = strchr(p, '\n');
        const size_t n = std::min<size_t>(eol ? size_t(eol - p) : strlen(p), sizeof(lines[0]) - 1);
        memcpy(lines[count], p, n);
        lines[count++][n] = 0;
        if (!eol)
            break;
        p = eol + 1;
    }
    const auto wrapped = [](const char* p, int max_w) { return WrappedLines(kRegular, p, max_w, 3); };
    int body_lines = 0;
    for (int i = 0; i < count; i++)
        body_lines += lines[i][0] ? wrapped(lines[i], kW - 2 * kPad) : 1;
    body_lines = std::min(body_lines, 14);
    // The title large when it fits, else bold.
    const bool big = TextWidth(kTitleFont, d.title) <= kW - 2 * kPad;
    const Font& tf = big ? kTitleFont : kBold;
    const bool hints = d.confirm[0] || d.cancel[0];
    const int h = kPad + tf.height + 20 + body_lines * (kStatusFontHeight + 2) + (hints ? 44 + 48 : 0) + kPad - 10;
    const int x = (kWidth - kW) / 2, y = (kHeight - h) / 2;
    NuPlate(x, y, kW, h, kNu.ground, 1.0f, Rgb(24, 24, 24));
    NuBar(x, y, h, kNu.ground);
    DrawText(tf, x + kPad, y + kPad - 14, d.title, kNu.bright, x + kW - kPad);
    int ty = y + kPad - 14 + tf.height + 20, used = 0;
    for (int i = 0; i < count && used < body_lines; i++) {
        if (!lines[i][0]) {
            ty += kStatusFontHeight + 2, used++;
            continue;
        }
        const int max_lines = std::min(3, body_lines - used);
        const int after = DrawWrapped(kRegular, x + kPad, ty, lines[i], kW - 2 * kPad, max_lines, kNu.text);
        used += (after - ty) / (kStatusFontHeight + 2);
        ty = after;
    }
    if (hints) {
        HintItem items[2];
        int n = 0;
        if (d.confirm[0])
            items[n++] = {int(Button::Cross), nullptr, d.confirm};
        if (d.cancel[0])
            items[n++] = {int(Button::Circle), nullptr, d.cancel};
        DrawHints(items, n, x + kW - kPad, y + h - kPad - 30);
    }
}

// Toasts: an amber plate over the clock at the top right (in the header: it covers no content; one
// too long for the space beside the tabs comes just under the header instead), black text, a few seconds.
void NuDrawToast(double now) {
    char text[kLineLen];
    CopyText(text, sizeof(text), g_toast);
    if (!text[0] || now >= g_toast_until)
        return;
    const double left = g_toast_until - now, age = now - (g_toast_until - g_toast_time);
    const float in = EaseOut(float(age / 0.25));
    const float fade = left < 0.4 ? float(left / 0.4) : 1.0f;
    Ellipsize(kBold, text, sizeof(text), 1600); // (0.9.0 agent AC: was 1000)
    const int w = TextWidth(kBold, text) + 72, h = 64, x = kRightEdge - w + 20;
    const int y = (x < g_nu.header_end + 24 ? kNuHeaderH + 8 : 30) - int(24 * (1 - in));
    // Fades by mixing toward the black under it (the plate takes no alpha).
    NuPlate(x, y, w, h, kNu.ground, fade, kNu.accent);
    DrawText(kBold, x + 36, y + (h - kBoldFontHeight) / 2, text, Mix(kNu.ground, kNu.on_accent, fade), kWidth,
             uint32_t(256 * fade));
}

// The chosen game's card glides and grows into the loading screen's place while the launcher fades.
bool NuDrawLaunch(double now) {
    if (!g_launch_snapped)
        g_launch_snapped = SnapshotFrame();
    const float t = Ease(float((now - g_launch_t0) / 0.32));
    Lock();
    const int sel = std::clamp(g_game_sel, 0, std::max(0, g_game_count - 1));
    char title[256] = "";
    if (g_game_count > 0)
        CopyText(title, sizeof(title), g_games[sel].title);
    Unlock();
    SetBackdrop(nullptr, true);
    DrawBackground();
    NuBrand();
    BlendPrev(0, uint32_t((1.0f - t) * 256.0f));
    const float from_x = float(g_nu.sel_x), from_y = float(g_nu.sel_y), from_size = float(std::max(g_nu.sel_size, 1));
    const int size = int(from_size + (float(kLoadingCard) - from_size) * t);
    const int x = int(from_x + (float(kNuLoadX) - from_x) * t), y = int(from_y + (float(kNuLoadY) - from_y) * t);
    if (g_game_count > 0) {
        Lock();
        DrawCardImage(g_games[sel], x, y, size);
        Unlock();
    }
    const int tx = kNuLoadX + kLoadingCard + 64;
    Ellipsize(kTitleFont, title, sizeof(title), kRightEdge - tx);
    DrawText(kTitleFont, tx, kNuLoadY + 10, title, kNu.bright, kWidth, uint32_t(256 * t));
    return t < 1.0f;
}

// The header: brand, the tabs between their shoulder buttons (a white line glides under the
// current one), the clock.
bool NuHeader(int tab, float k) {
    bool moving = false;
    const int brand_end = NuBrand();
    const char* tabs[kLauncherTabCount] = {N_("Games"), N_("Controllers"), N_("Settings")};
    int tx = DrawPill(brand_end + 72, 42, "L1") + 22;
    int xs[kLauncherTabCount], ws[kLauncherTabCount];
    for (int i = 0; i < kLauncherTabCount; i++) {
        ws[i] = TextWidth(kBold, tabs[i]);
        xs[i] = tx;
        tx += ws[i] + 48;
    }
    const int t = std::clamp(tab, 0, kLauncherTabCount - 1);
    if (g_nu.tab_x < 0)
        g_nu.tab_x = float(xs[t]), g_nu.tab_w = float(ws[t]);
    moving |= Approach(g_nu.tab_x, float(xs[t]), k);
    moving |= Approach(g_nu.tab_w, float(ws[t]), k);
    NuFill(int(g_nu.tab_x), 92, int(g_nu.tab_w), 4, kNu.bright);
    for (int i = 0; i < kLauncherTabCount; i++)
        DrawText(kBold, xs[i], 41, tabs[i], i == t ? kNu.bright : kNu.dim);
    g_nu.header_end = DrawPill(tx - 48 + 26, 42, "R1");
    NuClock(kRightEdge, 50);
    return moving;
}

void NuDrawLauncher() {
    const double now = Elapsed();
    const float dt = g_nu.last > 0 ? float(std::min(now - g_nu.last, 0.1)) : 1.0f;
    g_nu.last = now;
    const float k = 1.0f - std::exp(-dt * 16.0f);
    bool moving = false;
    if (g_launch_t0 >= 0) {
        g_animating = NuDrawLaunch(now);
        return;
    }
    if (g_saver_on) { // the screensaver as in Old (its backdrop stays black here)
        if (!g_saver.running)
            StartSaver();
        DrawScreensaver();
        g_animating = true;
        g_slow = true;
        return;
    }
    if (g_saver.running) {
        StopSaver();
        if (SnapshotFrame())
            g_nu.page_fade = 1;
    }
    g_slow = false;

    Lock();
    const int tab = g_tab, game_sel = g_game_sel, setting_sel = g_setting_sel, game_count = g_game_count,
              setting_count = g_setting_count, install_count = g_install_count;
    const bool has_pad = g_has_pad, scope_switchable = g_scope_switchable, rows_focus = g_settings_rows;
    const int layout = g_layout;
    char scope[kLineLen];
    CopyText(scope, sizeof(scope), g_scope);
    Unlock();

    if (g_nu.last_tab >= 0 && (tab != g_nu.last_tab || layout != g_nu.last_layout ||
                               (tab == kLauncherSettings && strcmp(scope, g_nu.last_scope) != 0))) {
        if (SnapshotFrame())
            g_nu.page_fade = 1;
        g_nu.rows_cat = -1, g_nu.cat_bar = -1, g_nu.row_bar = -1;
    }
    g_nu.last_tab = tab, g_nu.last_layout = layout;
    CopyText(g_nu.last_scope, sizeof(g_nu.last_scope), scope);

    SetBackdrop(nullptr, true);
    moving |= UpdateBackdrop();
    RepaintBackground(0, kHeight);

    char install_text[48];
    snprintf(install_text, sizeof(install_text), "%s", TrF("Install ({})", install_count).c_str());
    if (tab == kLauncherGames) {
        if (game_count == 0) {
            DrawText(kTitleFont, kM, 300, N_("No games yet"), kNu.bright);
            DrawText(kM, 300 + kTitleFontHeight + 18, N_("Copy games (.nsp, .xci) or homebrew (.nro) to /data/switch-emu/games"),
                     kNu.text);
            DrawText(kM, 300 + kTitleFontHeight + 60, N_("over FTP, then restart the app. Keys and firmware: Settings > System."),
                     kNu.text);
            const HintItem hints[] = {{-1, "R1", N_("Settings")}};
            DrawHints(hints, 1);
        } else {
            HintItem hints[3];
            int n = 0;
            if (layout != kLayoutShelf) {
                hints[n++] = {int(Button::Cross), nullptr, N_("Play")};
                hints[n++] = {int(Button::Square), nullptr, N_("Game settings")};
            }
            if (install_count > 0)
                hints[n++] = {int(Button::Triangle), nullptr, install_text};
            moving |= layout == kLayoutShelf ? NuGamesShelf(game_sel, game_count, k)
                                             : NuGamesGrid(game_sel, game_count, k, NuHintsWidth(hints, n));
            DrawHints(hints, n);
        }
    } else if (tab == kLauncherControllers) {
        moving |= NuControllersPage();
        const HintItem hints[] = {{-1, "L2 / R2", N_("Rumble")}};
        DrawHints(hints, 1);
    } else {
        int kind = kSettingText, status = 0;
        moving |= NuSettingsPage(setting_sel, setting_count, rows_focus, scope, k, kind, status);
        HintItem hints[3];
        int n = 0;
        const char* cross = !rows_focus              ? N_("Open")
                            : kind == kSettingAction ? N_("Select")
                            : kind == kSettingText   ? (status ? N_("Check again") : nullptr)
                                                     : N_("Change");
        if (cross)
            hints[n++] = {int(Button::Cross), nullptr, cross};
        hints[n++] = {int(Button::Circle), nullptr, N_("Back")};
        if (scope_switchable)
            hints[n++] = {int(Button::Square), nullptr, scope[0] ? N_("All games") : N_("This game")};
        DrawHints(hints, n);
    }
    moving |= NuHeader(tab, k);
    NuDrawToast(now);
    moving |= g_toast[0] && now < g_toast_until;
    if (!has_pad) {
        NuErrorMark(kM + 14, kHintY + 20, 14);
        DrawText(kBold, kM + 40, kHintY + (40 - kBoldFontHeight) / 2, N_("Connect a controller"), kNu.bright);
    }
    if (g_nu.page_fade > 0) {
        BlendPrev(kNuHeaderH, uint32_t(Ease(g_nu.page_fade) * 256.0f));
        g_nu.page_fade = std::max(0.0f, g_nu.page_fade - dt / 0.22f);
        moving = true;
    }
    NuDrawDialog();
    g_animating = moving;
}

// DrawLauncher's hook: the interface was switched (cross-fade into it), and New draws here.
bool NuLauncherHook() {
    if (g_ui_switched.exchange(false) && SnapshotFrame()) {
        g_nu.page_fade = 1;
        g_anim.page_fade = 1;
        g_nu.last_tab = g_anim.last_tab = -1; // (no second fade for the page itself)
        g_nu.tab_x = g_anim.tab_x = -1;
    }
    if (!UiNew())
        return false;
    NuDrawLauncher();
    return true;
}

// --- loading screen ------------------------------------------------------------------------------

// Left: the card; right: the title, what is happening now, a progress line; a tip at the bottom.
void NuDrawLoading() {
    const double now = Elapsed();
    if (std::isnan(g_load.shown))
        g_load.shown = now;
    if (std::isnan(g_load.stage_time))
        g_load.stage_time = now;
    GameEntry g{};
    CopyText(g.title, sizeof(g.title), g_loading_title[0] ? g_loading_title : N_("Starting"));
    g.icon = g_loading_icon;
    g.accent = g.icon ? AverageColor(g.icon) : TileColor(g.title);
    SetBackdrop(nullptr, true);
    DrawBackground();
    NuBrand();
    const bool failed = g_load.failed;
    DrawCard(static_cast<const GameEntry&>(g), kNuLoadX, kNuLoadY, kLoadingCard, false);

    constexpr int kX = kNuLoadX + kLoadingCard + 64, kW = kRightEdge - kX;
    char title[256];
    CopyText(title, sizeof(title), g.title);
    Ellipsize(kTitleFont, title, sizeof(title), kW);
    int y = kNuLoadY + 10;
    DrawText(kTitleFont, kX, y, title, kNu.bright, kWidth);
    y += kTitleFontHeight + 26;

    if (failed) {
        NuErrorMark(kX + 16, y + kBoldFontHeight / 2, 16);
        DrawText(kBold, kX + 46, y, N_("The game stopped responding"), kNu.bright);
        y += kBoldFontHeight + 12;
        for (const char* p = g_load.failed_detail; p && *p;) {
            const char* end = std::strchr(p, '\n');
            char text[600];
            CopyText(text, std::min(sizeof(text), size_t((end ? end : p + std::strlen(p)) - p) + 1), p);
            DrawText(kRegular, kX, y, text, kNu.text, kWidth);
            y += kStatusFontHeight + 4;
            p = end ? end + 1 : nullptr;
        }
        const HintItem hints[] = {{int(Button::Circle), nullptr, N_("Back to the launcher")}};
        DrawHints(hints, 1);
        return;
    }
    const int stage = g_load.stage.load();
    const unsigned done = g_load.cache_done.load(), total = g_load.cache_total.load();
    const unsigned long long built = ps4_pipelines_built.load() - g_load.shaders_at_start.load();
    char line[480], second[480] = "";
    if (stage == 0) {
        snprintf(line, sizeof(line), N_("Starting the graphics"));
    } else if (stage == 1) {
        if (total > 0)
            snprintf(line, sizeof(line), "%s", TrF("Loading shaders  {} of {}", std::min(done, total), total).c_str());
        else
            snprintf(line, sizeof(line), N_("Loading shaders"));
    } else {
        const int secs = int(now - g_load.stage_time);
        {
            char clock[16];
            snprintf(clock, sizeof(clock), "%d:%02d", secs / 60, secs % 60);
            snprintf(line, sizeof(line), "%s", TrF("Starting the game  {}", clock).c_str());
        }
        if (built > 0)
            snprintf(second, sizeof(second), "%s", TrF("{} from the cache, {} new so far (saved for next time)", total, built).c_str());
        else if (total == 0)
            snprintf(second, sizeof(second), N_("First start: shaders are built as the game needs them"));
        else
            snprintf(second, sizeof(second), "%s", TrF("{} shaders from the cache", total).c_str());
    }
    DrawText(kBold, kX, y, line, kNu.text, kWidth);
    y += kBoldFontHeight + 18;
    // Progress: a real fill while the cache loads, else a short segment gliding to and fro.
    constexpr int kBarW = 720;
    NuFill(kX, y, kBarW, 6, kNu.line);
    if (stage == 1 && total > 0) {
        NuFill(kX, y, std::max(6, int(int64_t(kBarW) * std::min(done, total) / total)), 6, kNu.bright);
    } else {
        const double ph = std::fmod(now / 1.5, 2.0);
        const float u = Ease(float(ph < 1 ? ph : 2 - ph));
        constexpr int kSeg = 160;
        NuFill(kX + int(u * float(kBarW - kSeg)), y, kSeg, 6, kNu.bright);
    }
    y += 6 + 26;
    if (second[0])
        DrawText(kRegular, kX, y, second, kNu.dim, kWidth);
    const double tip_time = (now - g_load.shown) / 7.0;
    const int tip = int(tip_time) % int(sizeof(kLoadingTips) / sizeof(kLoadingTips[0]));
    const double phase = tip_time - std::floor(tip_time);
    const float fade = float(std::min({1.0, tip_time < 1 ? 1.0 : phase * 14.0, (1.0 - phase) * 14.0}));
    DrawText(kRegular, kM, kHintY, kLoadingTips[tip], kNu.dim, kWidth, uint32_t(256 * fade));
}

// --- Home menu -----------------------------------------------------------------------------------

void NuDrawPause(const Ps4HomeMenu& m) {
    if (g_pause_bg)
        memcpy(g_frame, g_pause_bg, kFrameBytes);
    else
        NuFill(0, 0, kWidth, kHeight, kNu.ground);
    const double now = Elapsed();
    const float dt = float(std::min(now - g_pause_anim.last, 0.1));
    g_pause_anim.last = now;
    const float open = Ease(float((now - g_pause_anim.opened) / 0.25));
    if (g_pause_anim.highlight < 0)
        g_pause_anim.highlight = float(m.selected);
    g_pause_anim.target = float(m.selected);
    ApproachUnit(g_pause_anim.highlight, float(m.selected), 1.0f - std::exp(-dt * 18.0f));

    constexpr int kW = 720, kEdge = 2;
    NuFill(0, 0, kW, kHeight, kNu.panel);
    NuFill(kW, 0, kEdge, kHeight, kNu.line);
    const int px = 96;
    GameEntry g{};
    CopyText(g.title, sizeof(g.title), m.title ? m.title : N_("Paused"));
    g.icon = g_loading_icon;
    g.accent = g.icon ? AverageColor(g.icon) : TileColor(g.title);
    DrawCard(static_cast<const GameEntry&>(g), px, 96, 170, false);
    char title[256];
    CopyText(title, sizeof(title), g.title);
    Ellipsize(kTitleFont, title, sizeof(title), kW - px - 40);
    DrawText(kTitleFont, px, 96 + 170 + 26, title, kNu.bright, kW - 20);
    int sy = 96 + 170 + 26 + kTitleFontHeight + 6;
    if (m.stats && m.stats[0]) {
        DrawText(px, sy, m.stats, kNu.text, kW - 40);
        sy += kStatusFontHeight + 4;
    }
    if (m.play_seconds > 0) {
        char line[320];
        const int s = m.play_seconds;
        char clock[24];
        if (s >= 3600)
            std::snprintf(clock, sizeof(clock), "%d:%02d:%02d", s / 3600, s / 60 % 60, s % 60);
        else
            std::snprintf(clock, sizeof(clock), "%d:%02d", s / 60, s % 60);
        std::string shown = TrF("Playing for {}", clock); // (0.9.0 agent Y: translated)
        if (const int t = m.total_seconds; t >= 60) {
            if (t >= 3600)
                shown += "  -  " + TrF("{} h {} min in all", t / 3600, t / 60 % 60);
            else
                shown += "  -  " + TrF("{} min in all", t / 60);
        }
        std::snprintf(line, sizeof(line), "%s", shown.c_str());
        DrawText(px, sy, line, kNu.dim, kW - 40);
    }
    // The items: the plate with the amber bar glides between them.
    const int list_y = 560, row_h = 80, plate_x = px - 28;
    const float hl = g_pause_anim.highlight;
    const int hy = list_y + int(hl * float(row_h));
    NuPlate(plate_x, hy, kW - plate_x - 48, row_h - 8, kNu.panel);
    NuBar(plate_x, hy, row_h - 8, kNu.panel);
    for (int i = 0; i < m.count; i++) {
        const int ry = list_y + i * row_h;
        const float cover = std::clamp(1.0f - std::fabs(hl - float(i)), 0.0f, 1.0f);
        const int shift = int(12.0f * cover);
        const uint32_t c = Mix(kNu.dim, kNu.bright, cover);
        DrawItemIcon(m.items[i], px + 16 + shift, ry + (row_h - 8) / 2, c, Mix(kNu.panel, kNu.plate, cover));
        DrawText(kBold, px + 56 + shift, ry + (row_h - 8 - kBoldFontHeight) / 2, m.items[i], c, kW - 40);
    }
    int hx = px;
    const int hint_y = kHeight - 100;
    hx = DrawButton(hx, hint_y, Button::Cross);
    hx = Hint(hx, hint_y, N_("Select"));
    hx = DrawButton(hx, hint_y, Button::Circle);
    Hint(hx, hint_y, N_("Resume"));
    if (const int shift = int((1.0f - open) * (kW + kEdge)); shift > 0)
        for (int row = 0; row < kHeight; row++) {
            uint32_t* line = g_frame + size_t(row) * kWidth;
            memmove(line, line + shift, size_t(kW + kEdge - shift) * 4);
            for (int col = kW + kEdge - shift; col < kW + kEdge; col++)
                line[col] = g_pause_bg ? g_pause_bg[size_t(row) * kWidth + col] : kNu.ground;
        }
}

// --- status screen (benchmarks, installing, running without graphics, crashes) -------------------

void NuDrawStatus() {
    char stage[kLineLen], path[256], heading[64];
    Lock();
    CopyText(stage, sizeof(stage), g_stage);
    CopyText(path, sizeof(path), g_watch_path);
    CopyText(heading, sizeof(heading), g_watch_heading);
    Unlock();
    const StatusView v = ReadStatus(stage);
    const double now = Elapsed();
    SetBackdrop(nullptr, true);
    DrawBackground();
    NuBrand();
    NuClock(kRightEdge, 50);
    PollWatchedFile(path);
    const bool side = g_watch_count > 0 || heading[0];
    const int left_w = side ? 960 : kRightEdge - kM;
    constexpr int kX = kM, kTitleY = 170;
    int tx = kX;
    if (v.error) {
        NuErrorMark(kX + 22, kTitleY + kTitleFontHeight / 2, 22);
        tx += 64;
    } else if (!v.finished) {
        DrawSpinner(kX + 22, kTitleY + kTitleFontHeight / 2, now);
        tx += 64;
    }
    char title[256];
    CopyText(title, sizeof(title), v.title);
    Ellipsize(kTitleFont, title, sizeof(title), kX + left_w - tx);
    DrawText(kTitleFont, tx, kTitleY, title, kNu.bright, kWidth);
    int y = kTitleY + kTitleFontHeight + 16;
    if (v.detail[0]) {
        char detail[kLineLen];
        CopyText(detail, sizeof(detail), v.detail);
        Ellipsize(kBold, detail, sizeof(detail), left_w);
        DrawText(kBold, kX, y, detail, kNu.text, kWidth);
        y += kBoldFontHeight + 22;
    }
    if (v.progress >= 0) {
        NuFill(kX, y + 4, left_w, 6, kNu.line);
        NuFill(kX, y + 4, std::max(6, int(float(left_w) * std::clamp(v.progress, 0.0f, 1.0f))), 6,
               v.error ? kNu.accent : kNu.bright);
        y += 12 + 34;
    } else {
        y += 10;
    }
    const int card_y = std::max(y, 400), card_h = 900 - card_y;
    RoundOutline(kX, card_y, left_w, card_h, kNu.box_r, 2, kNu.line);
    DrawText(kBold, kX + 30, card_y + 20, N_("Activity"), kNu.dim);
    {
        const int line_h = kStatusFontHeight + 4;
        const int top = card_y + 22 + line_h + 12, bottom = card_y + card_h - 20;
        const int visible = std::max(0, (bottom - top) / line_h);
        char lines[kLines][kLineLen];
        Lock();
        const int count = g_line_count < kLines ? g_line_count : kLines;
        const int first = count > visible ? count - visible : 0;
        for (int i = first; i < count; i++)
            memcpy(lines[i - first], g_lines[(g_line_count - count + i) % kLines], kLineLen);
        Unlock();
        for (int i = 0; i < count - first; i++) {
            Ellipsize(kRegular, lines[i], sizeof(lines[i]), left_w - 60);
            const bool newest = i == count - first - 1;
            DrawText(kRegular, kX + 30, top + i * line_h, lines[i], newest ? kNu.bright : kNu.dim, kX + left_w - 30);
        }
    }
    if (side) {
        const int px = kX + left_w + 60, pw = kRightEdge - px, py = kTitleY, ph = 900 - kTitleY;
        RoundOutline(px, py, pw, ph, kNu.box_r, 2, kNu.line);
        DrawText(kBold, px + 30, py + 26, heading[0] ? heading : N_("Output"), kNu.bright, px + pw - 30);
        const int line_h = kStatusFontHeight + 6;
        int ly = py + 26 + kBoldFontHeight + 18;
        if (g_watch_count == 0)
            DrawText(kRegular, px + 30, ly, N_("Nothing yet"), kNu.dim);
        for (int i = 0; i < g_watch_count && i < kWatchLines && ly < py + ph - line_h; i++) {
            const char* text = g_watch_lines[i];
            const bool done = strncmp(text, "done", 4) == 0, total = strncmp(text, "end ", 4) == 0;
            if (i == 0 && strstr(text, "lower is faster"))
                continue;
            char shown[kLineLen];
            CopyText(shown, sizeof(shown), text);
            char* split = strstr(shown, ": ");
            if (split && TextWidth(kRegular, shown) > pw - 60) {
                *split = 0;
                Ellipsize(kBold, shown, sizeof(shown), pw - 60);
                DrawText(kBold, px + 30, ly, shown, kNu.bright, px + pw - 30);
                ly += kBoldFontHeight + 2;
                char values[kLineLen];
                CopyText(values, sizeof(values), split + 2);
                Ellipsize(kRegular, values, sizeof(values), pw - 60);
                DrawText(kRegular, px + 30, ly, values, done ? kNu.bright : kNu.text, px + pw - 30);
                ly += line_h + 8;
                continue;
            }
            Ellipsize(kRegular, shown, sizeof(shown), pw - 60);
            DrawText(kRegular, px + 30, ly, shown, done || total ? kNu.bright : kNu.text, px + pw - 30);
            ly += line_h;
        }
    }
    int hx = kX;
    const int hy = kHintY;
    if (g_crashed) {
        Hint(hx, hy, N_("Back to the launcher in a few seconds"));
    } else if ((v.finished && strstr(stage, "Benchmark")) || strstr(stage, "Press any button for the launcher")) {
        hx = DrawButton(hx, hy, Button::Cross);
        Hint(hx, hy, N_("Back to the launcher (any button)"));
    } else if (strstr(stage, "press any button")) {
        Hint(hx, hy, N_("Press any button to stop"));
    } else if (strstr(stage, "Benchmark suite")) {
        hx = DrawButton(hx, hy, Button::Circle);
        Hint(hx, hy, N_("Cancel and go back to the launcher"));
    } else if (strstr(stage, "Install")) {
        Hint(hx, hy, N_("Back to the launcher by itself when the install is done"));
    } else {
        Hint(hx, hy, N_("Please wait - back to the launcher when it's done"));
    }
    const char* logs = N_("Logs: /data/switch-emu/logs");
    DrawText(kRegular, kRightEdge - TextWidth(kRegular, logs), hy + 2, logs, kNu.dim);
}

// --- splash --------------------------------------------------------------------------------------

// The logo's two halves slide together from above and below and settle, slightly out of line, as
// in the logo; the name rises in under them. Holding: "Loading your games" with its spinner.
void NuDrawSplash(double t, bool holding) {
    SetBackdrop(nullptr, true);
    DrawBackground();
    constexpr int cx = kWidth / 2, cy = 420;
    constexpr float kScale = 1.25f;
    const float in = float((t - 0.1) / 0.75);
    const float meet = EaseOutBack(in), alpha = EaseOut(in * 1.8f);
    const int apart = int(150.0f * (1.0f - meet));
    NuLogoHalf(cx, cy - apart, kScale, alpha, true);
    NuLogoHalf(cx, cy + apart, kScale, alpha, false);
    const float name = EaseOut(float((t - 0.65) / 0.5));
    if (name > 0) {
        const int rise = int(24 * (1 - name));
        const int w = TextWidth(kTitleFont, kAppName) + 16 + TextWidth(kBold, kAppSubtitle);
        const int nx = cx - w / 2, ny = 640 + rise;
        DrawText(kTitleFont, nx, ny, kAppName, Mix(kNu.ground, kNu.bright, name));
        DrawText(kBold, nx + TextWidth(kTitleFont, kAppName) + 16, ny + 28, kAppSubtitle, Mix(kNu.ground, kNu.dim, name));
        if (g_version[0]) {
            const int vw = TextWidth(kRegular, g_version);
            DrawText(kRegular, cx - vw / 2, ny + kTitleFontHeight + 20, g_version, Mix(kNu.ground, kNu.dim, name));
        }
    }
    if (holding && t > kSplashMin) {
        const char* text = strncmp(g_stage, "Reading game info", 17) == 0 ? g_stage : "Loading your games";
        const float f = EaseOut(float((t - kSplashMin) / 0.4));
        const int tw = TextWidth(kRegular, text);
        DrawSpinner(cx - tw / 2 - 30, 960 + kStatusFontHeight / 2, t);
        DrawText(kRegular, cx - tw / 2, 960, text, Mix(kNu.ground, kNu.dim, f));
    }
}

// --- error and setup pages -----------------------------------------------------------------------

void NuPageIcon(int cx, int cy, int icon) {
    const uint32_t c = icon == kPageIconSetup ? kNu.bright : kNu.accent;
    Ring(cx, cy, 44, 4, c);
    if (icon == kPageIconError) {
        Line(cx, cy - 22, cx, cy + 8, 7, c);
        Disc(cx, cy + 21, 5, c);
    } else if (icon == kPageIconFrozen) {
        Line(cx, cy, cx, cy - 24, 5, c);
        Line(cx, cy, cx + 17, cy + 10, 5, c);
        Disc(cx, cy, 5, c);
    } else {
        for (int i = 0; i < 3; i++) {
            const int y = cy - 18 + i * 18;
            Disc(cx - 16, y, 4, c);
            Line(cx - 4, y, cx + 20, y, 4, c);
        }
    }
}

// Left-aligned: the mark, the heading (sentence case), the title large, the body; a checklist; the
// logs at the bottom over a hairline. backdrop or not, black (in game too).
void NuDrawPageInto(const PageCopy& pg, bool /*backdrop*/) {
    SetBackdrop(nullptr, true);
    NuFill(0, 0, kWidth, kHeight, kNu.ground);
    constexpr int kX = kM + 40, kTextX = kX + 150, kTextW = 1240;
    NuPageIcon(kX + 44, 222, pg.icon);
    if (pg.heading[0]) {
        char heading[192];
        CopyText(heading, sizeof(heading), pg.heading);
        NuSentenceCase(heading, sizeof(heading));
        DrawText(kBold, kTextX, 140, heading, kNu.dim);
    }
    DrawText(kTitleFont, kTextX, 186, pg.title, kNu.bright, kRightEdge);
    int y = 186 + kTitleFontHeight + 32;
    y = DrawParagraphs(kRegular, kTextX, y, pg.body, kTextW, 4, kNu.text, 22);
    if (pg.items > 0)
        y += 6;
    for (int i = 0; i < pg.items; i++) {
        const int mid = y + kBoldFontHeight / 2;
        if (pg.item_ok[i])
            Disc(kTextX + 12, mid, 8, kNu.bright);
        else
            NuErrorMark(kTextX + 12, mid, 14);
        DrawText(kBold, kTextX + 44, y, pg.item_label[i], pg.item_ok[i] ? kNu.dim : kNu.bright, kRightEdge);
        y += kBoldFontHeight + 2;
        y = DrawWrapped(kRegular, kTextX + 44, y, pg.item_text[i], kTextW - 44, 2, pg.item_ok[i] ? kNu.dim : kNu.text) + 16;
    }
    if (pg.detail[0]) {
        int lines = 1;
        for (const char* c = pg.detail; *c; c++)
            lines += *c == '\n';
        const int dy = std::max(y + 10, kHintY - 30 - lines * (kStatusFontHeight + 6));
        NuFill(kTextX, dy - 20, kTextW, 2, kNu.line);
        int ly = dy;
        for (const char* p = pg.detail; *p;) {
            const char* end = strchr(p, '\n');
            char line[600];
            const size_t len = std::min(end ? size_t(end - p) : strlen(p), sizeof(line) - 1);
            memcpy(line, p, len);
            line[len] = 0;
            DrawText(kRegular, kTextX, ly, line, kNu.dim, kRightEdge);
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

// --- tester review and the save backup / restore messages ----------------------------------------

bool NuDrawTesterReview() {
    Lock();
    const ReviewScreen r = g_review;
    Unlock();
    if (!r.on)
        return false;
    SetBackdrop(nullptr, true);
    bool moving = UpdateBackdrop();
    RepaintBackground(0, kHeight);
    const double now = Elapsed();
    NuBrand();
    g_nu.header_end = 0; // (no tabs here: toasts stay in the top row)
    if (r.page == kReviewMessage) {
        constexpr int kW = 1240;
        DrawText(kTitleFont, kM, 260, r.heading, kNu.bright, kRightEdge);
        DrawParagraphs(kRegular, kM, 260 + kTitleFontHeight + 36, r.text, kW, 9, kNu.text);
        HintItem hints[3];
        int n = 0;
        if (r.arrows[0])
            hints[n++] = {-1, N_("Left / Right"), r.arrows};
        if (r.cross[0])
            hints[n++] = {int(Button::Cross), nullptr, r.cross};
        if (r.circle[0])
            hints[n++] = {int(Button::Circle), nullptr, r.circle};
        if (n == 0) {
            DrawSpinner(kM + 22, kHintY + 20, now);
            Hint(kM + 60, kHintY, N_("Working..."));
            moving = true;
        }
        DrawHints(hints, n);
    } else {
        // Left: the game. Right: the question, the stars (an amber level bar under the lit ones),
        // what they mean, the comment.
        GameEntry game{};
        CopyText(game.title, sizeof(game.title), r.title);
        game.icon = r.icon;
        game.accent = game.icon ? AverageColor(game.icon) : TileColor(game.title);
        constexpr int kCard = 320, kCardY = 280, kRX = kM + kCard + 120, kRW = kRightEdge - kRX;
        DrawCard(static_cast<const GameEntry&>(game), kM, kCardY, kCard, false);
        char title[256];
        CopyText(title, sizeof(title), r.title);
        Ellipsize(kBold, title, sizeof(title), kCard + 60);
        DrawText(kBold, kM, kCardY + kCard + 28, title, kNu.bright, kWidth);
        DrawWrapped(kRegular, kM, kCardY + kCard + 28 + kBoldFontHeight + 2, r.detail, kCard + 40, 2, kNu.dim);
        DrawText(kTitleFont, kRX, kCardY - 10, r.crashed ? N_("The game stopped - how did it run?") : N_("How did it run?"),
                 kNu.bright, kWidth);
        int y = kCardY - 10 + kTitleFontHeight + 8;
        if (r.crashed) {
            NuErrorMark(kRX + 13, y + kStatusFontHeight / 2, 13);
            DrawText(kRegular, kRX + 38, y, N_("This session ended without going back to the launcher. Its log is saved."),
                     kNu.text, kWidth);
        }
        constexpr int kStarR = 46, kStep = 128;
        const int star_y = kCardY + 210;
        for (int i = 0; i < 5; i++)
            DrawStar(kRX + kStarR + i * kStep, star_y, kStarR, i < r.stars ? kNu.bright : kNu.line, 255);
        // The level: under the lit stars (a short stub at none).
        const int lit_w = r.stars > 0 ? (r.stars - 1) * kStep + 2 * kStarR : 24;
        NuFill(kRX, star_y + kStarR + 22, 4 * kStep + 2 * kStarR, 2, kNu.line);
        RoundRect(kRX, star_y + kStarR + 20, lit_w, kNu.bar, kNu.bar / 2, kNu.accent);
        static const char* const kWords[] = {N_("Didn't work"), N_("Unplayable"), N_("Major problems"), N_("Playable with problems"),
                                             N_("Minor problems"), N_("Perfect")};
        char words[320];
        snprintf(words, sizeof(words), "%s  -  %s", (r.stars == 1 ? TrF("{} star", r.stars) : TrF("{} stars", r.stars)).c_str(),
                 Tr(kWords[std::clamp(r.stars, 0, 5)]));
        DrawText(kBold, kRX, star_y + kStarR + 48, words, kNu.bright, kWidth);
        const int box_y = star_y + kStarR + 48 + kBoldFontHeight + 48;
        if (r.page == kReviewConfirm || r.page == kReviewTyping) {
            const int box_h = 170;
            NuPlate(kRX, box_y, kRW, box_h, kNu.ground, 1.0f, Rgb(24, 24, 24));
            DrawText(kBold, kRX + 32, box_y + 18, N_("What went wrong?"), kNu.dim, kRX + kRW - 28);
            char comment[520];
            CopyParagraphs(comment, sizeof(comment), r.comment);
            const char* shown = r.page == kReviewTyping ? N_("Type on the keyboard, then press Done.")
                                : comment[0]         ? comment
                                : r.text[0]          ? r.text
                                                     : N_("No comment.");
            DrawWrapped(kRegular, kRX + 32, box_y + 18 + kBoldFontHeight + 8, shown, kRW - 64, 2,
                        comment[0] && r.page != kReviewTyping ? kNu.text : kNu.dim);
        } else {
            DrawText(kRegular, kRX, box_y,
                     r.stars == 5 ? N_("Perfect: Cross saves the review.") : N_("Cross: tell us what went wrong (PS4 keyboard)."),
                     kNu.dim, kWidth);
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
    NuDrawToast(now);
    moving |= g_toast[0] && now < g_toast_until;
    g_animating = moving;
    return true;
}

} // namespace

extern "C" void ps4_launcher_set_ui(int on) {
    const int m = on ? 1 : 0;
    const int before = g_ui_mode.exchange(m);
    if (before >= 0 && before != m) {
        g_ui_switched = true;
        if (ps4_boot_trace)
            ps4_boot_trace(m ? "interface: switched to New" : "interface: switched to Old");
    }
    if (before != m)
        g_dirty++;
}
