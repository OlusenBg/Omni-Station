// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// PS4 status screen: while Eden runs without a renderer (bring-up, benchmarks) the TV would only
// show black. This draws its own 1080p frame through VideoOut a few times a second: what Eden is
// doing (the boot-trace lines), for how long, and the contents of a file the guest writes (e.g.
// the benchmark's results), so progress is visible on the console itself.
//
// Independent of Eden's video code: CPU-drawn into an off-screen buffer, copied into one of two
// linear direct-memory framebuffers and flipped. Must be stopped before a real renderer opens
// VideoOut (one handle per output bus).

#include <atomic>
#include <mutex>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <algorithm>
#include <cmath>
#include <vector>

#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ps4_launcher.h"
#include "status_font.h"
#include "status_font_bold.h"
#include "status_font_title.h"
#include "status_logo.h"
#include "status_logo_big.h"
#include "ps4_text.h" // 0.9.0 (agent Y): languages, text beyond ASCII

// The running build's version (ps4_dev.cpp; weak: tools/ui-preview has none).
extern "C" __attribute__((weak)) const char* ps4_dev_version();

// New pipelines built in game (stub.cpp; the loading screen shows them).
extern std::atomic<unsigned long long> ps4_pipelines_built;

extern "C" {
int32_t sceVideoOutOpen(int32_t user, int32_t bus, int32_t index, const void* param);
int32_t sceVideoOutClose(int32_t handle);
int32_t sceVideoOutRegisterBuffers(int32_t handle, int32_t start, void* const* addresses, int32_t count,
                                   const void* attribute);
int32_t sceVideoOutUnregisterBuffers(int32_t handle, int32_t set);
int32_t sceVideoOutSubmitFlip(int32_t handle, int32_t index, uint32_t mode, int64_t arg);
int32_t sceVideoOutSetFlipRate(int32_t handle, int32_t rate);
int32_t sceVideoOutIsFlipPending(int32_t handle);
size_t sceKernelGetDirectMemorySize();
int32_t sceKernelAllocateDirectMemory(off_t start, off_t end, size_t length, size_t alignment, int32_t type,
                                      off_t* phys);
int32_t sceKernelMapDirectMemory(void** addr, size_t length, int32_t prot, int32_t flags, off_t phys,
                                 size_t alignment);
int32_t sceKernelMunmap(void* addr, size_t length);
int32_t sceKernelReleaseDirectMemory(off_t start, size_t length);
}

namespace {

constexpr int kWidth = 1920, kHeight = 1080, kBuffers = 2;
constexpr size_t kFrameBytes = size_t(kWidth) * kHeight * 4;
constexpr size_t kFrameAligned = (kFrameBytes + (2u << 20) - 1) & ~size_t((2u << 20) - 1);
constexpr int32_t kUserIdSystem = 0xFF, kBusMain = 0, kFlipVsync = 1;
constexpr int32_t kWcGarlic = 3, kProtCpuGpuRw = 0x3 | 0x30;

struct BufferAttribute { // OrbisVideoOutBufferAttribute
    int32_t format, tmode, aspect;
    uint32_t width, height, pixel_pitch;
    uint64_t reserved[2];
};

// Colours in the framebuffer's A8B8G8R8 layout (little endian: 0xAABBGGRR).
constexpr uint32_t Rgb(uint8_t r, uint8_t g, uint8_t b) {
    return 0xFF000000u | (uint32_t(b) << 16) | (uint32_t(g) << 8) | r;
}
// Black and white: the chrome is greys on black; only the games' icons (and their blurred glow
// behind everything, see Backdrop) bring colour. kBad is kept for errors only.
constexpr uint32_t kBackground = Rgb(0, 0, 0);
constexpr uint32_t kText = Rgb(232, 232, 232), kDim = Rgb(150, 150, 150), kFaint = Rgb(96, 96, 96),
                   kGood = Rgb(255, 255, 255), kBad = Rgb(255, 105, 105);

// Recent trace lines: fixed storage, no allocation (ps4_boot_trace is called from inside malloc).
constexpr int kLines = 64, kLineLen = 320; // (0.9.0: 160 -> 320, room for translated lines)
char g_lines[kLines][kLineLen];
int g_line_count = 0;
char g_stage[kLineLen] = N_("Starting");
char g_title[64] = "Omni-Station";
char g_watch_path[256] = "";
char g_watch_heading[64] = "";
std::atomic_flag g_lock = ATOMIC_FLAG_INIT;
std::atomic<bool> g_running{false}, g_stop{false}, g_crashed{false}, g_ready{false};
pthread_t g_thread;
timespec g_start;

// Watched-file lines as shown: the text plus, for "end <test>..." lines, the real time since the
// matching "begin <test>" (the guest can't time itself: its clock follows emulated cycles in
// single-core mode). Each new line is also written to boot-trace.log with the real time.
constexpr int kWatchLines = 24;
char g_watch_lines[kWatchLines][kLineLen];
int g_watch_count = 0;
char g_begin_name[kLineLen] = "";
double g_begin_time = 0.0;

// Menu (ps4_menu.cpp): when set, drawn in place of the log. A line starting with "> " is the
// selected one.
constexpr int kMenuLines = 20;
char g_menu[kMenuLines][kLineLen];
int g_menu_count = 0;

void Lock() {
    while (g_lock.test_and_set(std::memory_order_acquire)) {
    }
}
void Unlock() {
    g_lock.clear(std::memory_order_release);
}

// 0.9.0 (agent Y): keeps UTF-8 (translations, game titles), never cut inside a character.
void CopyText(char* dst, size_t size, const char* src) {
    size_t i = 0;
    for (; src && src[i] && src[i] != '\n' && i + 1 < size; i++) {
        const unsigned char c = static_cast<unsigned char>(src[i]);
        dst[i] = (c >= 32 && c != 127) ? src[i] : ' ';
    }
    // A character cut by the size limit: drop its first bytes too.
    size_t start = i;
    while (start > 0 && (static_cast<unsigned char>(dst[start - 1]) & 0xC0) == 0x80)
        start--;
    if (start > 0 && static_cast<unsigned char>(dst[start - 1]) >= 0xC0) {
        const unsigned char lead = static_cast<unsigned char>(dst[start - 1]);
        const size_t len = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : 2;
        if (start - 1 + len > i)
            i = start - 1;
    }
    dst[i] = 0;
}

double Elapsed();
extern "C" __attribute__((weak)) void ps4_boot_trace(const char* stage);

// 0.8.2 (agent J): Settings > Launcher > Interface, New or Old (ui_new.inc, included at the end).
// Old: everything below draws exactly as before; New: the hooks at the top of the screen functions
// hand over to the Nu* versions.
bool UiNew();
bool NuLauncherHook();
void NuDrawLoading();
void NuDrawPause(const Ps4HomeMenu& m);
void NuDrawStatus();
void NuDrawSplash(double t, bool holding);
void NuDrawDialog();
void NuDrawToast(double now);

// Reads the watched file and takes in lines it hasn't seen yet (status thread only).
void PollWatchedFile(const char* path) {
    FILE* f = path[0] ? fopen(path, "r") : nullptr;
    if (!f)
        return;
    char line[kLineLen];
    int index = 0;
    while (fgets(line, sizeof(line), f)) {
        if (!strchr(line, '\n'))
            break; // still being written
        if (index++ < g_watch_count)
            continue;
        char clean[kLineLen];
        CopyText(clean, sizeof(clean), line);
        const double now = Elapsed();
        char shown[kLineLen];
        snprintf(shown, sizeof(shown), "%s", clean);
        if (strncmp(clean, "begin ", 6) == 0) {
            CopyText(g_begin_name, sizeof(g_begin_name), clean + 6);
            g_begin_time = now;
        } else if (strncmp(clean, "end ", 4) == 0 && g_begin_name[0] &&
                   strncmp(clean + 4, g_begin_name, strlen(g_begin_name)) == 0) {
            snprintf(shown, sizeof(shown), "%.90s  -> %.1f s real", clean, now - g_begin_time);
            g_begin_name[0] = 0;
        }
        Lock();
        if (g_watch_count < kWatchLines)
            CopyText(g_watch_lines[g_watch_count], kLineLen, shown);
        g_watch_count++;
        Unlock();
        if (ps4_boot_trace) {
            char traced[kLineLen + 16];
            snprintf(traced, sizeof(traced), "output: %s", shown);
            ps4_boot_trace(traced);
        }
    }
    fclose(f);
}

// --- drawing into the off-screen frame ---------------------------------------------------------

uint32_t* g_frame; // kWidth * kHeight

void FillRect(int x, int y, int w, int h, uint32_t color) {
    for (int row = y; row < y + h && row < kHeight; row++)
        for (int col = x; col < x + w && col < kWidth; col++)
            g_frame[row * kWidth + col] = color;
}

// d toward s by a/256, all channels at once (packed: red+blue, then green).
inline uint32_t Lerp(uint32_t d, uint32_t s, uint32_t a) {
    const uint32_t rb = (((s & 0xFF00FFu) * a + (d & 0xFF00FFu) * (256 - a)) >> 8) & 0xFF00FFu;
    const uint32_t g = (((s & 0x00FF00u) * a + (d & 0x00FF00u) * (256 - a)) >> 8) & 0x00FF00u;
    return 0xFF000000u | rb | g;
}

// src over dst with alpha 0..255.
inline uint32_t Blend(uint32_t dst, uint32_t src, uint32_t alpha) {
    return Lerp(dst, src, alpha + (alpha >> 7)); // 0..255 -> 0..256
}

struct Font {
    int height;
    const StatusGlyph* glyphs;
    const uint8_t* alpha;
};
// 0.9.0 (agent Y): every line drawn is looked up in the language file (Tr: the English text is
// the key; anything else comes back unchanged), and text beyond ASCII goes through ps4_text.cpp.
int TextStyle(const Font& font);
thread_local bool g_text_raw = false; // DrawTextRaw: a name, never looked up
int TextWidthOf(const Font& font, const char* text) {
    if (!g_text_raw)
        text = Tr(text);
    if (ps4_text_needed(text))
        return ps4_text_width(TextStyle(font), text);
    int w = 0;
    for (; *text; text++) {
        const int c = static_cast<unsigned char>(*text);
        if (c >= 32 && c <= 126)
            w += font.glyphs[c - 32].advance;
    }
    return w;
}
constexpr Font kRegular{kStatusFontHeight, kStatusGlyphs, kStatusFontAlpha};
constexpr Font kBold{kBoldFontHeight, kBoldGlyphs, kBoldFontAlpha};
constexpr Font kTitleFont{kTitleFontHeight, kTitleGlyphs, kTitleFontAlpha};
int TextStyle(const Font& font) {
    return font.glyphs == kTitleGlyphs ? kTextTitle : font.glyphs == kBoldGlyphs ? kTextBold : kTextRegular;
}

struct TextBlitCtx {
    int x, y, max_x;
    uint32_t color, opacity;
    bool stopped;
    int end_x;
};
void TextBlit(void* p, int pen_x, int advance, int gx, int gy, int w, int h, const uint8_t* alpha) {
    auto& c = *static_cast<TextBlitCtx*>(p);
    if (c.stopped || c.x + pen_x + advance > c.max_x) {
        c.stopped = true;
        return;
    }
    c.end_x = c.x + pen_x + advance;
    for (int row = 0; row < h; row++) {
        const int py = c.y + gy + row;
        if (py < 0 || py >= kHeight)
            continue;
        for (int col = 0; col < w; col++) {
            const int px = c.x + gx + col;
            const uint32_t a = c.opacity >= 256 ? alpha[row * w + col] : (alpha[row * w + col] * c.opacity) >> 8;
            if (a && px >= 0 && px < kWidth)
                g_frame[py * kWidth + px] = Blend(g_frame[py * kWidth + px], c.color, a);
        }
    }
}

// Draws one line of text; returns the x after it. Stops at max_x.
// opacity (0..256) fades the whole line (help text fading in over a see-through card).
int DrawText(const Font& font, int x, int y, const char* text, uint32_t color, int max_x = kWidth - 40,
             uint32_t opacity = 256) {
    if (!g_text_raw)
        text = Tr(text);
    if (opacity == 0)
        return x + TextWidthOf(font, text);
    if (ps4_text_needed(text)) {
        TextBlitCtx c{x, y, max_x, color, opacity, false, x};
        ps4_text_draw(TextStyle(font), text, TextBlit, &c);
        return c.end_x;
    }
    for (; *text; text++) {
        const int c = static_cast<unsigned char>(*text);
        if (c < 32 || c > 126)
            continue;
        const StatusGlyph& g = font.glyphs[c - 32];
        if (x + g.advance > max_x)
            break;
        const uint8_t* alpha = font.alpha + g.offset;
        for (int row = 0; row < font.height; row++) {
            const int py = y + row;
            if (py < 0 || py >= kHeight)
                continue;
            for (int col = 0; col < g.width; col++) {
                const int px = x + col;
                const uint32_t a = opacity >= 256 ? alpha[row * g.width + col] : (alpha[row * g.width + col] * opacity) >> 8;
                if (a && px >= 0 && px < kWidth)
                    g_frame[py * kWidth + px] = Blend(g_frame[py * kWidth + px], color, a);
            }
        }
        x += g.advance;
    }
    return x;
}

// 0.9.0 (agent Y): a name or title as it is (not looked up in the language file).
int DrawTextRaw(const Font& font, int x, int y, const char* text, uint32_t color, int max_x) {
    g_text_raw = true;
    const int r = DrawText(font, x, y, text, color, max_x);
    g_text_raw = false;
    return r;
}

int DrawText(int x, int y, const char* text, uint32_t color, int max_x = kWidth - 40) {
    return DrawText(kRegular, x, y, text, color, max_x);
}

int TextWidth(const Font& font, const char* text) {
    return TextWidthOf(font, text);
}

double Elapsed() {
    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return double(now.tv_sec - g_start.tv_sec) + double(now.tv_nsec - g_start.tv_nsec) / 1e9;
}

// --- launcher (start screen) ---------------------------------------------------------------------
//
// A games grid and a settings list in black and white over the selected game's blurred icon (the
// backdrop, below). Rounded, anti-aliased cards with soft shadows, hairline outlines; the
// selection ring, scrolling and the backdrop's cross-fade glide (the thread redraws at ~60 Hz
// while something moves, otherwise on changes only).

constexpr int kMaxGames = 128, kMaxSettings = 56; // (29 rows for all games + About)
// Page geometry: content between kM and kRightEdge; every page's button hints on one row at kHintY.
constexpr int kM = 100, kRightEdge = kWidth - 100, kHintY = 978;
// Card sizes (icons are kept scaled per game in two of them: see DrawCardImage).
constexpr int kTile = 208, kTileSel = 224;      // the grid's cards (normal, selected)
constexpr int kShelfTile = 196, kShelfBig = 300; // the shelf's cards (normal, selected)
constexpr int kLoadingCard = 320;                // the loading screen's card
constexpr int kMaxCard = 400;                    // the largest card drawn (the launch zoom)
struct GameEntry {
    char title[128]; // (0.9.0: larger, UTF-8 titles and translated details)
    char detail[128];
    char played[96];
    char last[96];
    const uint32_t* icon;
    uint32_t accent; // the icon's average colour (or the tile colour)
    // The icon scaled to the two sizes in use (a card and the selected card), made on first use.
    uint32_t* small = nullptr;
    uint32_t* big = nullptr;
    int small_size = 0, big_size = 0;
};
GameEntry g_games[kMaxGames];
int g_game_count = 0;
struct SettingEntry {
    char label[128]; // (0.9.0: larger - English keys must arrive whole to be translated)
    char value[160];
    char help[1024];
    char group[64];
    int kind;
    int status;
    bool changed;
};
SettingEntry g_settings[kMaxSettings];
int g_setting_count = 0;
int g_tab = 0, g_game_sel = 0, g_setting_sel = 0, g_install_count = 0;
bool g_settings_rows = false;  // settings: the rows (not the category list) have the focus
char g_scope[kLineLen] = "";   // settings: "" all games, else the selected game's note ("Own settings")
bool g_scope_switchable = false;
int g_layout = kLayoutGrid;
bool g_has_pad = true;
Ps4LauncherPad g_pads[kLauncherMaxPads];
int g_pad_count = 0;
char g_toast[kLineLen] = "";
double g_toast_until = 0;
double g_toast_time = 3.0; // 0.9.0 (agent AC): how long it shows (longer texts: longer)
std::atomic<bool> g_launcher_on{false};
std::atomic<bool> g_saver_on{false};   // the screensaver shows
std::atomic<int> g_dirty{0};           // bumped on every change: the thread redraws at once
std::atomic<bool> g_animating{false};  // something is still moving: keep redrawing
std::atomic<bool> g_slow{false};       // ...at ~30 Hz (the screensaver's slow drift)

constexpr uint32_t kWhite = Rgb(255, 255, 255), kShadow = Rgb(0, 0, 0), kInk = Rgb(0, 0, 0);
// Hairline outlines and separators: white at this alpha.
constexpr uint32_t kLineAlpha = 46;
// The face buttons' symbols: white, like the rest of the chrome.
constexpr uint32_t kCrossBlue = kWhite, kCircleRed = kWhite, kTriangleGreen = kWhite, kSquarePink = kWhite;

uint8_t R(uint32_t c) { return uint8_t(c); }
uint8_t G(uint32_t c) { return uint8_t(c >> 8); }
uint8_t B(uint32_t c) { return uint8_t(c >> 16); }
uint32_t Mix(uint32_t a, uint32_t b, float t) {
    return Rgb(uint8_t(R(a) + (R(b) - R(a)) * t), uint8_t(G(a) + (G(b) - G(a)) * t), uint8_t(B(a) + (B(b) - B(a)) * t));
}

// Animated state (status thread only).
struct Anim {
    float ring_x = -1, ring_y = 0;                // grid: the selection ring
    float grid_scroll = 0;                        // grid: pixels
    float shelf_pos = -1;                         // shelf: the selection (a game index, gliding)
    float tab_x = -1, tab_w = 0;                  // tab underline
    float grow[kMaxGames] = {};                   // each card's growth toward the selected size, 0..1
    float cat_bar = -1;                           // settings: the category highlight (category index)
    float row_bar = -1;                           // settings: the row highlight (row within the category)
    float row_scroll = 0;                         // settings: pixels
    float rows_fade = 1;                          // settings: a category's rows fading in
    int rows_cat = -1;
    float toggle[kMaxSettings];                   // settings: each switch's knob, 0 (off) .. 1 (on)
    bool toggle_known[kMaxSettings] = {};
    float help_fade = 1;                          // settings: the help text fading in
    int help_key = -1;
    float page_fade = 0;                          // cross-fade from the previous page, 1 .. 0
    int last_tab = -1, last_layout = -1;
    char last_scope[96] = "";
    int sel_x = 0, sel_y = 0, sel_size = 0;       // where the selected card was last drawn
    double last = 0;
} g_anim;
uint32_t* g_prev = nullptr;   // the frame before a page change or a game's launch (cross-fades)
double g_launch_t0 = -1;      // a game is starting: the card zooms into the loading screen
bool g_launch_snapped = false;

// Approach for values in 0..1 (and Home menu item positions): snaps only when very close.
bool ApproachUnit(float& v, float target, float k) {
    if (std::fabs(target - v) < 0.004f) {
        v = target;
        return false;
    }
    v += (target - v) * k;
    return true;
}

// Smooth start and end for 0..1.
float Ease(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

// Blends the saved frame over rows y0.. of the current one (a = 256: all the saved frame).
void BlendPrev(int y0, uint32_t a) {
    if (!g_prev || a == 0)
        return;
    for (size_t i = size_t(y0) * kWidth; i < size_t(kWidth) * kHeight; i++)
        g_frame[i] = Lerp(g_frame[i], g_prev[i], a);
}

bool SnapshotFrame() {
    if (!g_prev)
        g_prev = static_cast<uint32_t*>(malloc(kFrameBytes));
    if (g_prev)
        memcpy(g_prev, g_frame, kFrameBytes);
    return g_prev != nullptr;
}

// Moves v toward target; true while it still moves.
bool Approach(float& v, float target, float k) {
    if (std::fabs(target - v) < 0.5f) {
        v = target;
        return false;
    }
    v += (target - v) * k;
    return true;
}

// Background ("backdrop"): the selected game's icon blown up to fill the screen under an extreme
// blur, darkened - a glow of the game's colours behind the black-and-white launcher. Plain black
// without an icon.
//
// Never blurred per frame. When the selection changes, the icon is averaged down to a tiny 16:9
// image (kGlowW x kGlowH, cropped to fill the screen) and box-blurred there (~0.1 ms); that is
// graded (darkened, vignette) and enlarged once, bilinear with an ordered dither against banding,
// into a half-resolution copy (kHalfW x kHalfH, 2 MB). Each frame the background is that copy
// drawn with every pixel doubled: plain stores, about the cost of the solid fill it replaced.
// A change cross-fades for 0.3 s from the previous copy (a second 2 MB buffer): per frame one
// packed blend per half-resolution pixel (a quarter of the page cross-fade's work).
constexpr int kGlowW = 48, kGlowH = 27;
constexpr float kGlowCeiling = 130.0f; // the brightest the glow gets (of 255)
constexpr int kHalfW = kWidth / 2, kHalfH = kHeight / 2;
constexpr size_t kHalfPixels = size_t(kHalfW) * kHalfH;
constexpr double kBackdropFade = 0.3;
// The launcher's glow, or the screensaver's: blurred further and dimmer, fading slowly.
enum BackdropStyle { kGlowNormal = 0, kGlowSaver = 1 };
struct Backdrop {
    const uint32_t* icon = nullptr; // the target's icon (nullptr: black)
    uint32_t check = 0;             // two of its pixels: another icon loaded at the same address
    int style = kGlowNormal;
    double fade_len = kBackdropFade;
    double fade_t0 = -1;            // Elapsed() when the cross-fade began; < 0: none
    uint32_t mix = 256;             // this frame's share of the new copy, 0..256
    bool black = true, from_black = true; // the new / previous copy is plain black (not built)
    uint32_t* half = nullptr;       // the new copy, kHalfW x kHalfH
    uint32_t* from = nullptr;       // the previous one (during a cross-fade)
} g_bd;

// The icon cropped to 16:9 (its middle rows), averaged down to the tiny image and blurred: three
// box passes each way (radius 3 tiny pixels: ~120 screen pixels of Gaussian-like blur).
void BackdropFromIcon(const uint32_t* icon, float (&out)[kGlowH][kGlowW][3], int passes = 3) {
    constexpr int kCropH = kLauncherIconSize * 9 / 16, kCropY = (kLauncherIconSize - kCropH) / 2;
    for (int y = 0; y < kGlowH; y++) {
        const int y0 = kCropY + y * kCropH / kGlowH, y1 = std::max(y0 + 1, kCropY + (y + 1) * kCropH / kGlowH);
        for (int x = 0; x < kGlowW; x++) {
            const int x0 = x * kLauncherIconSize / kGlowW, x1 = std::max(x0 + 1, (x + 1) * kLauncherIconSize / kGlowW);
            uint32_t r = 0, g = 0, b = 0, n = 0;
            for (int sy = y0; sy < y1; sy++)
                for (int sx = x0; sx < x1; sx++) {
                    const uint32_t p = icon[sy * kLauncherIconSize + sx];
                    r += p & 255, g += (p >> 8) & 255, b += (p >> 16) & 255, n++;
                }
            out[y][x][0] = float(r) / float(n), out[y][x][1] = float(g) / float(n), out[y][x][2] = float(b) / float(n);
        }
    }
    constexpr int kR = 3;
    float line[std::max(kGlowW, kGlowH)][3];
    for (int pass = 0; pass < passes; pass++) {
        for (int y = 0; y < kGlowH; y++) { // across (edges clamped)
            for (int x = 0; x < kGlowW; x++)
                for (int c = 0; c < 3; c++) {
                    float sum = 0;
                    for (int d = -kR; d <= kR; d++)
                        sum += out[y][std::clamp(x + d, 0, kGlowW - 1)][c];
                    line[x][c] = sum / (2 * kR + 1);
                }
            memcpy(out[y], line, sizeof(float) * 3 * kGlowW);
        }
        for (int x = 0; x < kGlowW; x++) { // down
            for (int y = 0; y < kGlowH; y++)
                for (int c = 0; c < 3; c++) {
                    float sum = 0;
                    for (int d = -kR; d <= kR; d++)
                        sum += out[std::clamp(y + d, 0, kGlowH - 1)][x][c];
                    line[y][c] = sum / (2 * kR + 1);
                }
            for (int y = 0; y < kGlowH; y++)
                for (int c = 0; c < 3; c++)
                    out[y][x][c] = line[y][c];
        }
    }
}

// The tiny image -> a half-resolution copy: graded (deep colour, darkest at the bottom where the
// button hints are and at the sides), then enlarged bilinearly in 8.8 fixed point with a 4x4
// ordered dither (dark gradients this smooth would show bands in 8 bits). ~0.5 M pixels, once.
void BuildBackdropHalf(const float (&tiny)[kGlowH][kGlowW][3], uint32_t* out_half, float strength = 1.0f) {
    static int32_t graded[kGlowH][kGlowW][3]; // 8.8 fixed point
    for (int y = 0; y < kGlowH; y++) {
        const float v = (float(y) + 0.5f) / kGlowH;
        // Brightest a third of the way down, darker under the header, near black at the bottom.
        const float row = v < 0.35f ? 0.55f + 0.45f * v / 0.35f : 1.0f - 0.85f * (v - 0.35f) / 0.65f;
        for (int x = 0; x < kGlowW; x++) {
            const float u = (float(x) + 0.5f) / kGlowW * 2 - 1;
            const float k = strength * std::max(0.0f, row * (1.0f - 0.35f * u * u));
            const float* c = tiny[y][x];
            const float l = 0.299f * c[0] + 0.587f * c[1] + 0.114f * c[2];
            for (int i = 0; i < 3; i++) {
                // Brightness cut far more than colour (a deep, saturated glow, not a grey-brown
                // wash), then a soft ceiling: bright art stays a glow, never washes out the text.
                const float sat = std::clamp(l * 0.30f + (c[i] - l) * 0.85f, 0.0f, 255.0f) * k;
                graded[y][x][i] = int32_t(kGlowCeiling * (1.0f - std::exp(-sat / kGlowCeiling)) * 256.0f);
            }
        }
    }
    // Source positions per column (pixel centres), 8-bit weights.
    static int sx0[kHalfW], sw[kHalfW];
    static bool tables = false;
    if (!tables) {
        for (int x = 0; x < kHalfW; x++) {
            const float f = std::clamp((float(x) + 0.5f) * kGlowW / kHalfW - 0.5f, 0.0f, float(kGlowW - 1));
            sx0[x] = std::min(int(f), kGlowW - 2);
            sw[x] = int((f - float(sx0[x])) * 256.0f);
        }
        tables = true;
    }
    // Channel planes (straight loops the compiler vectorises): two tiny rows enlarged across, the
    // dither per row phase, one output row's channels.
    static int32_t rows[2][3][kHalfW], dither[4][kHalfW], ch[3][kHalfW];
    static const int kBayer[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};
    for (int p = 0; p < 4; p++)
        for (int x = 0; x < kHalfW; x++)
            dither[p][x] = kBayer[p][x & 3] * 16 + 8;
    int have = -1;
    for (int y = 0; y < kHalfH; y++) {
        const float f = std::clamp((float(y) + 0.5f) * kGlowH / kHalfH - 0.5f, 0.0f, float(kGlowH - 1));
        const int y0 = std::min(int(f), kGlowH - 2);
        const int32_t wy = int32_t((f - float(y0)) * 256.0f), wy0 = 256 - wy;
        if (have != y0) {
            for (int r = 0; r < 2; r++)
                for (int c = 0; c < 3; c++)
                    for (int x = 0; x < kHalfW; x++)
                        rows[r][c][x] = (graded[y0 + r][sx0[x]][c] * (256 - sw[x]) + graded[y0 + r][sx0[x] + 1][c] * sw[x]) >> 8;
            have = y0;
        }
        const int32_t* d = dither[y & 3];
        for (int c = 0; c < 3; c++) {
            const int32_t* a = rows[0][c];
            const int32_t* b = rows[1][c];
            int32_t* o = ch[c];
            for (int x = 0; x < kHalfW; x++)
                o[x] = std::min((((a[x] * wy0 + b[x] * wy) >> 8) + d[x]) >> 8, 255);
        }
        uint32_t* out = out_half + size_t(y) * kHalfW;
        for (int x = 0; x < kHalfW; x++)
            out[x] = 0xFF000000u | (uint32_t(ch[2][x]) << 16) | (uint32_t(ch[1][x]) << 8) | uint32_t(ch[0][x]);
    }
}

// out = from toward to by m/256 (Lerp, spelled out over a run of pixels so it vectorises; out
// may be from).
void LerpRow(const uint32_t* from, const uint32_t* to, uint32_t m, uint32_t* out, size_t n) {
    for (size_t x = 0; x < n; x++)
        out[x] = 0xFF000000u | ((((to[x] & 0xFF00FFu) * m + (from[x] & 0xFF00FFu) * (256 - m)) >> 8) & 0xFF00FFu) |
                 ((((to[x] & 0x00FF00u) * m + (from[x] & 0x00FF00u) * (256 - m)) >> 8) & 0x00FF00u);
}

// Sets what the background shows: icon's glow (nullptr: black). Free when unchanged; a change
// builds the new copy and cross-fades to it from what is shown now (instant: no fade, for screens
// drawn only a few times a second).
void SetBackdrop(const uint32_t* icon, bool instant = false, int style = kGlowNormal, double fade = kBackdropFade) {
    if (UiNew()) // (agent J) New: plain black, no glow
        icon = nullptr;
    const uint32_t check = icon ? icon[0] ^ icon[(kLauncherIconSize / 2) * (kLauncherIconSize + 1)] : 0;
    if (icon == g_bd.icon && check == g_bd.check && style == g_bd.style)
        return;
    g_bd.icon = icon, g_bd.check = check, g_bd.style = style, g_bd.fade_len = fade;
    if (icon && (!g_bd.half || !g_bd.from)) {
        if (!g_bd.half)
            g_bd.half = static_cast<uint32_t*>(malloc(kHalfPixels * 4));
        if (!g_bd.from)
            g_bd.from = static_cast<uint32_t*>(malloc(kHalfPixels * 4));
        if (!g_bd.half || !g_bd.from) { // no memory: stay black
            g_bd.black = g_bd.from_black = true;
            g_bd.fade_t0 = -1;
            return;
        }
    }
    // What is shown now becomes the fade's start: the new copy, or a fade's mix so far.
    const bool fading = g_bd.fade_t0 >= 0 && g_bd.mix < 256;
    if (instant || (g_bd.black && (!fading || g_bd.from_black))) {
        g_bd.from_black = true;
    } else if (fading) {
        if (g_bd.from_black)
            std::fill(g_bd.from, g_bd.from + kHalfPixels, kBackground);
        if (g_bd.black)
            for (int y = 0; y < kHalfH; y++) {
                static const uint32_t kBlack[kHalfW] = {};
                LerpRow(g_bd.from + size_t(y) * kHalfW, kBlack, g_bd.mix, g_bd.from + size_t(y) * kHalfW, kHalfW);
            }
        else
            LerpRow(g_bd.from, g_bd.half, g_bd.mix, g_bd.from, kHalfPixels);
        g_bd.from_black = false;
    } else {
        std::swap(g_bd.from, g_bd.half);
        g_bd.from_black = false;
    }
    g_bd.black = icon == nullptr;
    if (icon) {
        static float tiny[kGlowH][kGlowW][3];
        BackdropFromIcon(icon, tiny, style == kGlowSaver ? 6 : 3);
        BuildBackdropHalf(tiny, g_bd.half, style == kGlowSaver ? 0.8f : 1.0f);
    }
    g_bd.fade_t0 = instant || (g_bd.black && g_bd.from_black) ? -1 : Elapsed();
    g_bd.mix = g_bd.fade_t0 < 0 ? 256 : 0;
}

// Advances the cross-fade; true while it runs.
bool UpdateBackdrop() {
    if (g_bd.fade_t0 < 0)
        return false;
    const float t = float((Elapsed() - g_bd.fade_t0) / g_bd.fade_len);
    if (t >= 1) {
        g_bd.fade_t0 = -1;
        g_bd.mix = 256;
        return false;
    }
    g_bd.mix = uint32_t(256.0f * Ease(t));
    return true;
}

// Draws the background over rows [y0, y1): the half copy (or this frame's cross-fade of the two)
// with each pixel doubled.
void RepaintBackground(int y0, int y1) {
    y0 = std::max(y0, 0), y1 = std::min(y1, kHeight);
    if (y0 >= y1)
        return;
    const bool fading = g_bd.fade_t0 >= 0 && g_bd.mix < 256;
    if (g_bd.black && (!fading || g_bd.from_black)) {
        std::fill(g_frame + size_t(y0) * kWidth, g_frame + size_t(y1) * kWidth, kBackground);
        return;
    }
    const uint32_t m = g_bd.mix;
    static uint32_t mixed[kHalfW]; // a cross-faded row
    static const uint32_t kBlackRow[kHalfW] = {}; // (alpha 0: only the colour bits are blended)
    for (int y = y0; y < y1; y++) {
        uint32_t* dst = g_frame + size_t(y) * kWidth;
        if ((y & 1) && y > y0) { // the same as the row above
            memcpy(dst, dst - kWidth, size_t(kWidth) * 4);
            continue;
        }
        const uint32_t* to = g_bd.black ? kBlackRow : g_bd.half + size_t(y >> 1) * kHalfW;
        if (fading) {
            const uint32_t* from = g_bd.from_black ? kBlackRow : g_bd.from + size_t(y >> 1) * kHalfW;
            LerpRow(from, to, m, mixed, kHalfW);
            to = mixed;
        }
        for (int x = 0; x < kHalfW; x++)
            dst[2 * x] = dst[2 * x + 1] = to[x];
    }
}

void DrawBackground() {
    UpdateBackdrop();
    RepaintBackground(0, kHeight);
}

void FillBlend(int x, int y, int w, int h, uint32_t color, uint32_t alpha) {
    for (int row = y < 0 ? 0 : y; row < y + h && row < kHeight; row++)
        for (int col = x < 0 ? 0 : x; col < x + w && col < kWidth; col++)
            g_frame[row * kWidth + col] = Blend(g_frame[row * kWidth + col], color, alpha);
}

// Coverage (0..255) of pixel (px, py) inside a rounded rectangle; corners anti-aliased.
inline uint32_t RoundCoverage(int px, int py, int x, int y, int w, int h, int r) {
    const int cx = px < x + r ? x + r : (px >= x + w - r ? x + w - r - 1 : px);
    const int cy = py < y + r ? y + r : (py >= y + h - r ? y + h - r - 1 : py);
    if (cx == px || cy == py)
        return 255;
    // Well inside or outside the corner's arc: no square root (large discs are mostly that).
    const int dx2 = (px - cx) * (px - cx) + (py - cy) * (py - cy);
    if (dx2 * 4 <= (2 * r - 1) * (2 * r - 1))
        return 255;
    if (dx2 * 4 >= (2 * r + 3) * (2 * r + 3))
        return 0;
    const float dx = float(px - cx), dy = float(py - cy);
    const float d = std::sqrt(dx * dx + dy * dy);
    const float c = float(r) + 0.5f - d;
    return c >= 1.0f ? 255 : c <= 0.0f ? 0 : uint32_t(c * 255.0f);
}

void RoundRect(int x, int y, int w, int h, int r, uint32_t color, uint32_t alpha = 255) {
    for (int py = std::max(y, 0); py < std::min(y + h, kHeight); py++) {
        uint32_t* row = g_frame + size_t(py) * kWidth;
        const bool corner_row = py < y + r || py >= y + h - r;
        for (int px = std::max(x, 0); px < std::min(x + w, kWidth); px++) {
            uint32_t a = alpha;
            if (corner_row && (px < x + r || px >= x + w - r))
                a = a * RoundCoverage(px, py, x, y, w, h, r) / 255;
            if (a == 255)
                row[px] = color;
            else if (a)
                row[px] = Blend(row[px], color, a);
        }
    }
}

// A rounded rectangle's outline, thick pixels wide, anti-aliased inside and out (the thin lines of
// the black-and-white look: selection rings, key caps, cards). Only the border's pixels are touched.
void RoundOutline(int x, int y, int w, int h, int r, int thick, uint32_t color, uint32_t alpha = 255) {
    const int ix = x + thick, iy = y + thick, iw = w - 2 * thick, ih = h - 2 * thick, ir = std::max(0, r - thick);
    const auto inner = [&](int px, int py) -> uint32_t {
        if (iw <= 0 || ih <= 0 || px < ix || px >= ix + iw || py < iy || py >= iy + ih)
            return 0;
        return RoundCoverage(px, py, ix, iy, iw, ih, ir);
    };
    for (int py = std::max(y, 0); py < std::min(y + h, kHeight); py++) {
        uint32_t* row = g_frame + size_t(py) * kWidth;
        const bool edge_row = py < y + std::max(r, thick) || py >= y + h - std::max(r, thick);
        const auto pixel = [&](int px) {
            if (px < 0 || px >= kWidth)
                return;
            const uint32_t outer = RoundCoverage(px, py, x, y, w, h, r);
            const uint32_t in = inner(px, py);
            const uint32_t a = outer > in ? (outer - in) * alpha / 255 : 0;
            if (a)
                row[px] = a >= 255 ? color : Blend(row[px], color, a);
        };
        if (edge_row) {
            for (int px = x; px < x + w; px++)
                pixel(px);
        } else { // the straight sides only (the corner radius covers the anti-aliasing)
            for (int px = x; px < x + std::max(r, thick) && px < x + w; px++)
                pixel(px);
            for (int px = std::max(x + w - std::max(r, thick), x); px < x + w; px++)
                pixel(px);
        }
    }
}

// A soft drop shadow under a rounded rectangle. The shape's alpha is worked out once per size
// (four expanding rounded layers) and only pixels outside the rectangle itself are blended:
// the card covers the rest - cheap enough to redraw a full grid at 60 Hz on the PS4's CPU.
struct ShadowMask {
    int w = 0, h = 0, r = 0;
    std::vector<uint8_t> alpha; // (w + 2 * kPad) x (h + 2 * kPad + kDrop)
};
constexpr int kShadowPad = 12, kShadowDrop = 8;

const ShadowMask& GetShadowMask(int w, int h, int r) {
    static std::vector<ShadowMask> cache;
    for (const ShadowMask& m : cache)
        if (m.w == w && m.h == h && m.r == r)
            return m;
    ShadowMask m;
    m.w = w, m.h = h, m.r = r;
    const int mw = w + 2 * kShadowPad, mh = h + 2 * kShadowPad + kShadowDrop;
    m.alpha.assign(size_t(mw) * mh, 0);
    for (int i = 4; i >= 1; i--) {
        const int lx = kShadowPad - i * 3, ly = kShadowPad - i * 3 + kShadowDrop, lw = w + i * 6, lh = h + i * 6, lr = r + i * 3;
        for (int py = std::max(ly, 0); py < std::min(ly + lh, mh); py++)
            for (int px = std::max(lx, 0); px < std::min(lx + lw, mw); px++) {
                const uint32_t cover = 22 * RoundCoverage(px, py, lx, ly, lw, lh, lr) / 255;
                uint8_t& a = m.alpha[size_t(py) * mw + px];
                a = uint8_t(a + cover * (255 - a) / 255); // layers stack like blending black
            }
    }
    cache.push_back(std::move(m));
    return cache.back();
}

void Shadow(int x, int y, int w, int h, int r) {
    // A card between its resting sizes (growing, shrinking, the launch zoom): the shadow of the
    // nearest multiple of 20, centred, so a handful of masks serve every size in between.
    if (w == h && w != kTile && w != kTileSel && w != kShelfTile && w != kShelfBig && w != kLoadingCard) {
        const int q = std::max(20, (w + 10) / 20 * 20);
        x += (w - q) / 2, y += (h - q) / 2, w = h = q;
    }
    const ShadowMask& m = GetShadowMask(w, h, r);
    const int mw = w + 2 * kShadowPad, mh = h + 2 * kShadowPad + kShadowDrop;
    const int ox = x - kShadowPad, oy = y - kShadowPad;
    for (int my = 0; my < mh; my++) {
        const int py = oy + my;
        if (py < 0 || py >= kHeight)
            continue;
        const bool beside_only = py >= y + r && py < y + h - r; // rows where the card covers its width
        uint32_t* row = g_frame + size_t(py) * kWidth;
        const uint8_t* a = m.alpha.data() + size_t(my) * mw;
        for (int mx = 0; mx < mw; mx++) {
            const int px = ox + mx;
            if (beside_only && px >= x && px < x + w) {
                mx += w - 1; // skip what the card will cover
                continue;
            }
            if (a[mx] && px >= 0 && px < kWidth)
                row[px] = Blend(row[px], kShadow, a[mx]);
        }
    }
}

// Filled disc / ring and thick lines for the controller button symbols.
void Disc(int cx, int cy, int r, uint32_t color) {
    RoundRect(cx - r, cy - r, 2 * r + 1, 2 * r + 1, r, color);
}
void Ring(int cx, int cy, int r, int thick, uint32_t color) {
    const int outer2 = (r + 1) * (r + 1), inner = std::max(0, r - thick - 1), inner2 = inner * inner;
    for (int y = -r; y <= r; y++)
        for (int x = -r; x <= r; x++) {
            const int d2 = x * x + y * y;
            if (d2 >= outer2 || d2 < inner2) // clearly off the ring
                continue;
            const float d = std::sqrt(float(d2));
            const float c = std::min(float(r) + 0.5f - d, d - float(r - thick) + 0.5f);
            if (c > 0 && cy + y >= 0 && cy + y < kHeight && cx + x >= 0 && cx + x < kWidth) {
                uint32_t& p = g_frame[(cy + y) * kWidth + cx + x];
                p = Blend(p, color, c >= 1 ? 255 : uint32_t(c * 255));
            }
        }
}
void Line(int x0, int y0, int x1, int y1, int thick, uint32_t color) {
    const int steps = std::max(std::abs(x1 - x0), std::abs(y1 - y0));
    for (int i = 0; i <= steps; i++) {
        const int x = x0 + (x1 - x0) * i / (steps ? steps : 1), y = y0 + (y1 - y0) * i / (steps ? steps : 1);
        Disc(x, y, thick / 2, color);
    }
}

enum class Button { Cross, Circle, Triangle, Square };

// A PS4 face button symbol in a dark disc; returns the x after it.
int DrawButton(int x, int y, Button b) {
    // A thin ring with the symbol drawn in fine white lines.
    const int r = 20, cx = x + r, cy = y + r;
    Ring(cx, cy, r, 2, kWhite);
    switch (b) {
    case Button::Cross:
        Line(cx - 7, cy - 7, cx + 7, cy + 7, 3, kCrossBlue);
        Line(cx - 7, cy + 7, cx + 7, cy - 7, 3, kCrossBlue);
        break;
    case Button::Circle:
        Ring(cx, cy, 9, 2, kCircleRed);
        break;
    case Button::Triangle:
        Line(cx, cy - 9, cx - 9, cy + 6, 3, kTriangleGreen);
        Line(cx, cy - 9, cx + 9, cy + 6, 3, kTriangleGreen);
        Line(cx - 9, cy + 6, cx + 9, cy + 6, 3, kTriangleGreen);
        break;
    case Button::Square:
        RoundOutline(cx - 8, cy - 8, 17, 17, 2, 2, kSquarePink);
        break;
    }
    return x + 2 * r + 12;
}

// The app's name as the launcher and the splash show it (0.6.0: renamed from "Switch Emu").
constexpr const char* kAppName = "Omni-Station";
constexpr const char* kAppSubtitle = N_("for PS4");

// A shoulder/menu button label (L1, R1) as a key cap; returns the x after it.

// The logo and the app's name at the top left; returns where they end.
int DrawBrand() {
    constexpr int kLogoX = kM, kLogoY = 34;
    for (int y = 0; y < kLogoSize; y++)
        for (int x = 0; x < kLogoSize; x++) {
            const uint32_t p = kLogoPixels[y * kLogoSize + x];
            uint32_t& dst = g_frame[(kLogoY + y) * kWidth + kLogoX + x];
            dst = Blend(dst, p, p >> 24);
        }
    const int name_x = kLogoX + kLogoSize + 20;
    DrawText(kTitleFont, name_x, 28, kAppName, kWhite);
    const int x = name_x + TextWidth(kTitleFont, kAppName) + 14;
    DrawText(kBold, x, 56, kAppSubtitle, kDim);
    return x + TextWidth(kBold, kAppSubtitle);
}

int DrawPill(int x, int y, const char* label) {
    // A key cap: a hairline outline round the label.
    const int w = TextWidth(kBold, label) + 24;
    RoundOutline(x, y, w, 40, 10, 2, kWhite, 150);
    DrawText(kBold, x + 12, y + (40 - kBoldFontHeight) / 2, label, kText);
    return x + w + 12;
}

int Hint(int x, int y, const char* text) {
    return DrawText(kRegular, x, y + (40 - kStatusFontHeight) / 2, text, kDim) + 40;
}

uint32_t TileColor(const char* title) {
    static const uint32_t kColors[] = {Rgb(231, 76, 60), Rgb(52, 152, 219), Rgb(46, 204, 113), Rgb(155, 89, 182),
                                       Rgb(241, 196, 15), Rgb(230, 126, 34), Rgb(26, 188, 156), Rgb(236, 64, 122)};
    uint32_t h = 2166136261u;
    for (; *title; title++)
        h = (h ^ uint8_t(*title)) * 16777619u;
    return kColors[h % (sizeof(kColors) / sizeof(kColors[0]))];
}

// stb_image_resize (its implementation is in Eden's common library; tools/ui-preview has its own).
extern "C" int stbir_resize_uint8(const unsigned char* input_pixels, int input_w, int input_h, int input_stride_in_bytes,
                                  unsigned char* output_pixels, int output_w, int output_h, int output_stride_in_bytes,
                                  int num_channels);

// Box-filtered downscale (or, enlarging, a Catmull-Rom resize) of a kLauncherIconSize icon to size x size.
uint32_t* ScaleIcon(const uint32_t* icon, int size) {
    auto* out = static_cast<uint32_t*>(malloc(size_t(size) * size * 4));
    if (!out)
        return nullptr;
    if (size > kLauncherIconSize) {
        // Enlarging (the row layout's tiles, the loading screen's card): Catmull-Rom, stb's
        // default for upsampling - sharper than bilinear, without nearest-neighbour's blocks.
        stbir_resize_uint8(reinterpret_cast<const unsigned char*>(icon), kLauncherIconSize, kLauncherIconSize, 0,
                           reinterpret_cast<unsigned char*>(out), size, size, 0, 4);
        return out;
    }
    for (int y = 0; y < size; y++) {
        const int y0 = y * kLauncherIconSize / size, y1 = std::max(y0 + 1, (y + 1) * kLauncherIconSize / size);
        for (int x = 0; x < size; x++) {
            const int x0 = x * kLauncherIconSize / size, x1 = std::max(x0 + 1, (x + 1) * kLauncherIconSize / size);
            uint32_t r = 0, g = 0, b = 0, n = 0;
            for (int sy = y0; sy < y1; sy++)
                for (int sx = x0; sx < x1; sx++) {
                    const uint32_t p = icon[sy * kLauncherIconSize + sx];
                    r += R(p), g += G(p), b += B(p), n++;
                }
            out[y * size + x] = Rgb(uint8_t(r / n), uint8_t(g / n), uint8_t(b / n));
        }
    }
    return out;
}

uint32_t AverageColor(const uint32_t* icon) {
    uint64_t r = 0, g = 0, b = 0;
    for (int i = 0; i < kLauncherIconSize * kLauncherIconSize; i += 7)
        r += R(icon[i]), g += G(icon[i]), b += B(icon[i]);
    const uint64_t n = (kLauncherIconSize * kLauncherIconSize + 6) / 7;
    return Rgb(uint8_t(r / n), uint8_t(g / n), uint8_t(b / n));
}

// Icon (or initials tile) with rounded corners.
void DrawCardImage(GameEntry& g, int x, int y, int size) {
    constexpr int kRadius = 18;
    const uint32_t* pixels = nullptr;
    if (g.icon && size != kTile && size != kTileSel && size != kShelfTile && size != kShelfBig &&
        size != kLoadingCard && g.small_size != size && g.big_size != size) {
        // A size in between (a card growing or shrinking): each pixel straight from the icon,
        // no scaled copy (one a frame would cost far more than the drawing).
        int src_x[kMaxCard];
        for (int col = 0; col < size && col < kMaxCard; col++)
            src_x[col] = col * kLauncherIconSize / size;
        for (int row = 0; row < size; row++) {
            const int py = y + row;
            if (py < 0 || py >= kHeight)
                continue;
            const uint32_t* src = g.icon + (row * kLauncherIconSize / size) * kLauncherIconSize;
            const bool corner_row = row < kRadius || row >= size - kRadius;
            uint32_t* dst = g_frame + size_t(py) * kWidth;
            for (int col = 0; col < size && col < kMaxCard; col++) {
                const int px = x + col;
                if (px < 0 || px >= kWidth)
                    continue;
                const uint32_t c = 0xFF000000u | src[src_x[col]];
                if (corner_row && (col < kRadius || col >= size - kRadius)) {
                    const uint32_t a = RoundCoverage(px, py, x, y, size, size, kRadius);
                    if (a)
                        dst[px] = Blend(dst[px], c, a);
                } else {
                    dst[px] = c;
                }
            }
        }
        return;
    }
    if (g.icon) {
        // Reuse a copy of this size; otherwise replace the smaller-or-equal slot's copy (a layout
        // change or a card becoming selected rescales once).
        if (g.small_size != size && g.big_size != size) {
            const bool use_small = size < g.big_size;
            uint32_t*& slot = use_small ? g.small : g.big;
            free(slot);
            slot = ScaleIcon(g.icon, size);
            (use_small ? g.small_size : g.big_size) = slot ? size : 0;
        }
        pixels = g.small_size == size ? g.small : g.big;
    }
    if (!pixels) {
        RoundRect(x, y, size, size, kRadius, g.accent);
        // A light sheen and the initials of the first two words.
        for (int i = 0; i < size / 2; i++)
            FillBlend(x + kRadius, y + i, size - 2 * kRadius, 1, kWhite, uint32_t(18 * (size / 2 - i) / (size / 2)));
        char initials[3] = {0, 0, 0};
        int n = 0;
        bool word_start = true;
        for (const char* p = g.title; *p && n < 2; p++) {
            const bool alnum = (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9');
            if (alnum && word_start)
                initials[n++] = (*p >= 'a' && *p <= 'z') ? char(*p - 32) : *p;
            word_start = !alnum;
        }
        const Font& f = size >= 280 ? kTitleFont : kBold;
        DrawText(f, x + (size - TextWidth(f, initials)) / 2, y + (size - f.height) / 2, initials, kWhite, x + size);
        return;
    }
    // Rows straight across (clipped to the screen); only the rounded corners blend.
    const int col0 = std::max(0, -x), col1 = std::min(size, kWidth - x);
    if (col0 >= col1)
        return;
    for (int row = 0; row < size; row++) {
        const int py = y + row;
        if (py < 0 || py >= kHeight)
            continue;
        uint32_t* dst = g_frame + size_t(py) * kWidth;
        const uint32_t* src = pixels + size_t(row) * size;
        if (row >= kRadius && row < size - kRadius) {
            memcpy(dst + x + col0, src + col0, size_t(col1 - col0) * 4);
            continue;
        }
        const int mid0 = std::max(col0, kRadius), mid1 = std::min(col1, size - kRadius);
        if (mid0 < mid1)
            memcpy(dst + x + mid0, src + mid0, size_t(mid1 - mid0) * 4);
        for (int col = col0; col < col1; col++) {
            if (col == mid0 && mid0 < mid1)
                col = mid1;
            if (col >= col1)
                break;
            const int px = x + col;
            const uint32_t a = RoundCoverage(px, py, x, y, size, size, kRadius);
            if (a)
                dst[px] = Blend(dst[px], src[col], a);
        }
    }
}

// Kept for the loading screen: a card with a shadow, outlined when selected.
void DrawCard(GameEntry& g, int x, int y, int size, bool selected) {
    Shadow(x, y, size, size, 18);
    if (selected)
        RoundRect(x - 6, y - 6, size + 12, size + 12, 24, kWhite);
    DrawCardImage(g, x, y, size);
}
void DrawCard(const GameEntry& g, int x, int y, int size, bool selected) {
    // The loading screen's and the list's big card (larger than the 256-pixel icon): a smoothly
    // enlarged copy (bilinear, ScaleIcon), kept for the icon and size in use - was nearest-neighbour
    // from the icon, every source pixel a visible block.
    static const uint32_t* s_icon = nullptr;
    static uint32_t s_check = 0;
    static int s_size = 0;
    static uint32_t* s_pixels = nullptr;
    GameEntry copy = g;
    copy.small = copy.big = nullptr; // a temporary: don't cache into it
    copy.small_size = copy.big_size = 0;
    if (copy.icon && size != kTile && size != kTileSel) {
        // An icon freed and another loaded at the same address: tell them apart by two pixels too.
        const uint32_t check = copy.icon[0] ^ copy.icon[(kLauncherIconSize / 2) * (kLauncherIconSize + 1)];
        if (s_icon != copy.icon || s_check != check || s_size != size) {
            free(s_pixels);
            s_pixels = ScaleIcon(copy.icon, size);
            s_icon = copy.icon;
            s_check = check;
            s_size = s_pixels ? size : 0;
        }
        copy.big = s_pixels;
        copy.big_size = s_size;
        DrawCard(copy, x, y, size, selected);
        return;
    }
    DrawCard(copy, x, y, size, selected);
    free(copy.small);
    free(copy.big);
}

// Text shortened with "..." to fit max_w.
// 0.9.0 (agent Y): translated first, then cut by whole characters.
void Ellipsize(const Font& f, char* text, size_t size, int max_w) {
    if (const char* t = Tr(text); t != text && size > 0)
        CopyText(text, size, t);
    if (TextWidth(f, text) <= max_w)
        return;
    size_t n = strlen(text);
    while (n > 0) {
        do
            n--;
        while (n > 0 && (static_cast<unsigned char>(text[n]) & 0xC0) == 0x80);
        text[n] = 0;
        if (TextWidth(f, text) + TextWidth(f, "...") <= max_w)
            break;
    }
    strncat(text, "...", size - strlen(text) - 1);
}

float EaseOut(float x);                                  // (the splash's, below)
void DrawLogoBig(int cx, int cy, float scale, float alpha); // (the splash's, below)

// One scaled copy of an icon, kept while the same icon and size are asked for (the settings
// tab's small picture of the game whose settings show).
const uint32_t* ScaledOnce(const uint32_t* icon, int size) {
    static const uint32_t* s_icon = nullptr;
    static uint32_t s_check = 0;
    static int s_size = 0;
    static uint32_t* s_pixels = nullptr;
    if (!icon)
        return nullptr;
    const uint32_t check = icon[0] ^ icon[(kLauncherIconSize / 2) * (kLauncherIconSize + 1)];
    if (s_icon != icon || s_check != check || s_size != size) {
        free(s_pixels);
        s_pixels = ScaleIcon(icon, size);
        s_icon = icon, s_check = check, s_size = s_pixels ? size : 0;
    }
    return s_pixels;
}

// A switch, right-aligned at x_right; pos slides the knob from off (0) to on (1). On a white
// highlight (inverted) the colours swap: a black track with a white knob.
void Toggle(int x_right, int y, float pos, bool inverted) {
    constexpr int kW = 64, kH = 34;
    const int x = x_right - kW;
    const uint32_t ink = inverted ? kInk : kWhite, paper = inverted ? kWhite : kInk;
    if (pos < 1)
        RoundOutline(x, y, kW, kH, kH / 2, 2, ink, uint32_t((inverted ? 150 : 110) * (1 - pos)));
    if (pos > 0)
        RoundRect(x, y, kW, kH, kH / 2, ink, uint32_t(255 * pos));
    const int knob = x + kH / 2 + int(float(kW - kH) * Ease(pos));
    const uint32_t off_knob = inverted ? Rgb(120, 120, 120) : Rgb(170, 170, 170);
    Disc(knob, y + kH / 2, kH / 2 - 7, Mix(off_knob, paper, pos));
}

// A small chevron pointing left (dir -1) or right (dir 1), centred at (cx, cy).
void Chevron(int cx, int cy, int dir, uint32_t color) {
    Line(cx - 4 * dir, cy - 8, cx + 4 * dir, cy, 2, color);
    Line(cx + 4 * dir, cy, cx - 4 * dir, cy + 8, 2, color);
}

// Toasts: a white pill at the top right, over the clock, for a few seconds.
void DrawToast(double now) {
    if (UiNew()) // (agent J)
        return NuDrawToast(now);
    char text[kLineLen];
    CopyText(text, sizeof(text), g_toast);
    if (!text[0] || now >= g_toast_until)
        return;
    const double left = g_toast_until - now, age = now - (g_toast_until - g_toast_time);
    const float in = EaseOut(float(age / 0.25));
    const uint32_t alpha = left < 0.4 ? uint32_t(left / 0.4 * 240) : 240;
    Ellipsize(kBold, text, sizeof(text), 1600);
    const int w = TextWidth(kBold, text) + 64, h = 60, x = kRightEdge - w, y = 118 - int(24 * (1 - in));
    if (alpha > 200)
        Shadow(x, y, w, h, h / 2);
    RoundRect(x, y, w, h, h / 2, kWhite, alpha);
    DrawText(kBold, x + 32, y + (h - kBoldFontHeight) / 2, text, kInk, kWidth, alpha + 1);
}

// --- button hints: one row, right-aligned at kHintY on every page ------------------------------

struct HintItem {
    int button;        // a Button, or -1: a key cap with `pill`
    const char* pill;  // "L1", "R1", "L2 / R2"
    const char* text;
};

int HintItemWidth(const HintItem& h) {
    const int glyph = h.button >= 0 ? 52 : TextWidth(kBold, h.pill) + 24 + 12;
    return glyph + TextWidth(kRegular, h.text);
}

void DrawHints(const HintItem* items, int n, int right = kRightEdge, int y = kHintY) {
    constexpr int kGap = 40;
    int w = 0;
    for (int i = 0; i < n; i++)
        w += HintItemWidth(items[i]) + (i + 1 < n ? kGap : 0);
    int x = right - w;
    for (int i = 0; i < n; i++) {
        x = items[i].button >= 0 ? DrawButton(x, y, Button(items[i].button)) : DrawPill(x, y, items[i].pill);
        x = DrawText(kRegular, x, y + (40 - kStatusFontHeight) / 2, items[i].text, kDim) + kGap;
    }
}

// Parts of a line separated by small dots ("12 h played  .  Last played yesterday"); returns the
// x after it.
int DrawDotted(const Font& f, int x, int y, const char* const* parts, int n, uint32_t color, int max_x) {
    bool first = true;
    for (int i = 0; i < n; i++) {
        if (!parts[i] || !parts[i][0])
            continue;
        if (!first) {
            Disc(x + 14, y + f.height / 2 + 1, 2, kFaint);
            x += 30;
        }
        x = DrawText(f, x, y, parts[i], color, max_x);
        first = false;
    }
    return x;
}

// --- games tab ----------------------------------------------------------------------------------

// The selected game's title and details, left-aligned at (x, y): bold title, then play time, when
// last played and the file on one dotted line.
void DrawGameInfo(const GameEntry& g, int x, int y, int max_w, bool big) {
    char title[256];
    CopyText(title, sizeof(title), g.title);
    const Font& tf = big ? kTitleFont : kBold;
    Ellipsize(tf, title, sizeof(title), max_w);
    DrawText(tf, x, y, title, kWhite, x + max_w + 10);
    y += tf.height + (big ? 4 : 2);
    const char* played = g.played[0] ? g.played : N_("Not played yet");
    const char* parts[] = {played, g.last, g.detail};
    DrawDotted(kRegular, x, y, parts, 3, big ? kText : kDim, x + max_w);
}

// Grid: 7 columns, three rows at a time; the selected card grows a little inside a ring, its
// details under the grid. Returns true while animating.
bool DrawGamesGrid(int game_sel, int game_count, float k) {
    constexpr int kCols = kLauncherColumns, kRows = 3, kTop = 150;
    constexpr int kGapX = (kRightEdge - kM - kCols * kTile) / (kCols - 1), kPitchX = kTile + kGapX;
    constexpr int kPitchY = kTile + 40, kBottom = kTop + (kRows - 1) * kPitchY + kTile;
    bool moving = false;
    const int rows = (game_count + kCols - 1) / kCols;
    const int sel_row = game_sel / kCols, sel_col = game_sel % kCols;
    const int first_row = rows <= kRows ? 0 : std::clamp(sel_row - 1, 0, rows - kRows);
    moving |= Approach(g_anim.grid_scroll, float(first_row * kPitchY), k);
    const int scroll = int(g_anim.grid_scroll);
    const float ring_x = float(kM + sel_col * kPitchX), ring_y = float(kTop + sel_row * kPitchY);
    if (g_anim.ring_x < 0)
        g_anim.ring_x = ring_x, g_anim.ring_y = ring_y;
    moving |= Approach(g_anim.ring_x, ring_x, k);
    moving |= Approach(g_anim.ring_y, ring_y, k);
    for (int i = 0; i < game_count; i++)
        moving |= ApproachUnit(g_anim.grow[i], i == game_sel ? 1.0f : 0.0f, k);
    Lock();
    for (int i = 0; i < game_count; i++) {
        const int x = kM + (i % kCols) * kPitchX, y = kTop + (i / kCols) * kPitchY - scroll;
        if (i == game_sel || y + kTileSel < kTop - 40 || y > kBottom + 20)
            continue; // the selected one is drawn last, on top
        const int size = kTile + int(float(kTileSel - kTile) * Ease(g_anim.grow[i]));
        const int off = (size - kTile) / 2;
        Shadow(x - off, y - off, size, size, 18);
        DrawCardImage(g_games[i], x - off, y - off, size);
    }
    GameEntry& g = g_games[game_sel];
    const int size = kTile + int(float(kTileSel - kTile) * Ease(g_anim.grow[game_sel]));
    const int off = (size - kTile) / 2;
    const int sx = kM + sel_col * kPitchX - off, sy = kTop + sel_row * kPitchY - scroll - off;
    const int rcx = int(g_anim.ring_x) + kTile / 2, rcy = int(g_anim.ring_y) - scroll + kTile / 2;
    Shadow(sx, sy, size, size, 22);
    RoundOutline(rcx - size / 2 - 10, rcy - size / 2 - 10, size + 20, size + 20, 28, 3, kWhite);
    DrawCardImage(g, sx, sy, size);
    g_anim.sel_x = sx, g_anim.sel_y = sy, g_anim.sel_size = size;
    const GameEntry info = g; // (its scaled copies aren't used below)
    Unlock();
    // What scrolled past the grid's top and bottom.
    RepaintBackground(0, kTop - 19); // (the ring reaches kTop - 18; the row above's shadow, kTop - 20)
    RepaintBackground(kBottom + 26, kHeight);
    // A thin scroll bar at the right edge when there are more rows than fit.
    if (rows > kRows) {
        const int track_x = kWidth - 52, track_h = kBottom - kTop;
        FillBlend(track_x, kTop, 3, track_h, kWhite, 40);
        const int thumb_h = std::max(40, track_h * kRows / rows);
        const int thumb_y = kTop + int(float(track_h - thumb_h) * (g_anim.grid_scroll / float((rows - kRows) * kPitchY)));
        RoundRect(track_x, thumb_y, 3, thumb_h, 1, kWhite, 200);
    }
    // Details on the hints' line (their text and the details' second line share a baseline).
    DrawGameInfo(info, kM, kHintY + 1 - kBoldFontHeight - 2, kRightEdge - kM, false);
    return moving;
}

// Shelf (console style): one row of cards, the selected one first and large; below it the game's
// title and details, and its two actions as buttons.
bool DrawGamesShelf(int game_sel, int game_count, float k) {
    constexpr int kTop = 150, kPitch = kShelfTile + 28, kExtra = kShelfBig - kShelfTile;
    bool moving = false;
    if (g_anim.shelf_pos < 0)
        g_anim.shelf_pos = float(game_sel);
    moving |= ApproachUnit(g_anim.shelf_pos, float(game_sel), k);
    const float s = g_anim.shelf_pos;
    const auto place = [&](int i, int& x, int& size) {
        const float d = float(i) - s;
        x = kM + int(d * float(kPitch) + float(kExtra) * std::clamp(d, 0.0f, 1.0f));
        size = kShelfTile + int(float(kExtra) * std::max(0.0f, 1.0f - std::fabs(d)));
    };
    Lock();
    for (int i = game_count - 1; i >= 0; i--) { // right to left: the big card overlaps none
        int x, size;
        place(i, x, size);
        if (x > kWidth || x + size < kM - kPitch / 2 || float(i) - s <= -0.999f)
            continue;
        Shadow(x, kTop, size, size, 22);
        DrawCardImage(g_games[i], x, kTop, size);
    }
    RoundOutline(kM - 10, kTop - 10, kShelfBig + 20, kShelfBig + 20, 30, 3, kWhite);
    g_anim.sel_x = kM, g_anim.sel_y = kTop, g_anim.sel_size = kShelfBig;
    const GameEntry info = g_games[game_sel];
    Unlock();
    // Title, details, and the actions as buttons.
    int y = kTop + kShelfBig + 56;
    DrawGameInfo(info, kM, y, kRightEdge - kM, true);
    y += kTitleFontHeight + kStatusFontHeight + 48;
    {
        const int w = 52 + TextWidth(kBold, N_("Play")) + 44;
        RoundRect(kM, y, w, 60, 30, kWhite);
        const int r = 14, cx = kM + 24 + r, cy = y + 30;
        Line(cx - 6, cy - 6, cx + 6, cy + 6, 3, kInk);
        Line(cx - 6, cy + 6, cx + 6, cy - 6, 3, kInk);
        Ring(cx, cy, r, 2, kInk);
        DrawText(kBold, cx + r + 14, y + (60 - kBoldFontHeight) / 2, N_("Play"), kInk);
        const int x2 = kM + w + 20, w2 = 52 + TextWidth(kBold, N_("Game settings")) + 44;
        RoundOutline(x2, y, w2, 60, 30, 2, kWhite, 120);
        const int cx2 = x2 + 24 + r;
        RoundOutline(cx2 - 7, cy - 7, 15, 15, 2, 2, kWhite);
        Ring(cx2, cy, r, 2, kWhite);
        DrawText(kBold, cx2 + r + 14, y + (60 - kBoldFontHeight) / 2, N_("Game settings"), kText);
    }
    return moving;
}

// --- settings tab -------------------------------------------------------------------------------

// A line of each category's purpose, shown while the category list has the focus.
const char* CategoryBlurb(const char* name) {
    static const struct {
        const char* name;
        const char* text;
    } kBlurbs[] = {
        {"Graphics", N_("How games are drawn: the renderer, console mode, resolution and GPU accuracy.")},
        {"Performance", N_("How the Switch's CPU is emulated. The defaults suit most games.")},
        {"Controls", N_("How the DualShock 4's buttons map to a Switch controller.")},
        {"Overlay & debug", N_("The frame rate overlay, the profiler and detailed logs, for finding problems.")},
        {"Launcher", N_("This screen: how your games are shown and the screensaver.")},
        {"Tools", N_("Install updates and DLC, back up your saves, run the benchmarks, rendering tests.")},
        {"System", N_("Keys and firmware from your own Switch, and version information for bug reports.")},
        {"About", N_("Omni-Station by Olusen_Bg - github.com/OlusenBg/Omni-Station. Based on PS4 Switch Emu, a port "
                  "of the Eden emulator. Free software under the GNU GPL v3 or later.")},
        {"This game", N_("Changes apply to this game only. A dot marks a value that differs from the settings for all games.")},
    };
    for (const auto& b : kBlurbs)
        if (strcmp(b.name, name) == 0)
            return b.text;
    return "";
}

// 0.9.0 (agent Y): the length in bytes of the next wrapped line of p (at spaces or between CJK
// characters, never inside a UTF-8 character; at least one character).
int NextWrap(const Font& f, const char* p, int max_w) {
    char line[640];
    int len = 0, last_space = -1;
    while (p[len] && len < int(sizeof(line)) - 8) {
        const int cl = ps4_utf8_len(p + len);
        if (len > 0 && ps4_text_break_before(p + len))
            last_space = len - 1;
        memcpy(line + len, p + len, size_t(cl));
        line[len + cl] = 0;
        if (TextWidth(f, line) > max_w)
            break;
        if (p[len] == ' ')
            last_space = len;
        len += cl;
    }
    if (p[len] && last_space > 0)
        len = last_space + 1;
    if (len == 0 && p[0]) // not even one character fits: take it anyway
        len = ps4_utf8_len(p);
    return len;
}

// Lines p takes wrapped in max_w (at most max_lines, at least 1).
int WrappedLines(const Font& f, const char* p, int max_w, int max_lines) {
    p = Tr(p);
    int n = 0;
    for (; *p && n < max_lines; n++) {
        p += NextWrap(f, p, max_w);
        while (*p == ' ')
            p++;
    }
    return std::max(n, 1);
}

// Wrapped text (at spaces) in max_w, at most max_lines lines; returns the y after it.
int DrawWrapped(const Font& f, int x, int y, const char* p, int max_w, int max_lines, uint32_t color,
                uint32_t opacity = 256) {
    p = Tr(p); // 0.9.0 (agent Y): translated as a whole first
    char line[640];
    for (int n = 0; *p && n < max_lines; n++) {
        const int len = NextWrap(f, p, max_w);
        memcpy(line, p, size_t(len));
        line[len] = 0;
        if (n == max_lines - 1 && p[len]) // the last line that fits: shortened
            Ellipsize(f, line, sizeof(line), max_w - 10);
        DrawText(f, x, y, line, color, x + max_w + 10, opacity);
        y += f.height + 2;
        p += len;
        while (*p == ' ')
            p++;
    }
    return y;
}

// Left: whose settings (all games or the selected game) and the categories; right: the selected
// category's rows, the value of each on the right; under them the focused row's help.
bool DrawSettingsPage(int setting_sel, int setting_count, bool rows_focus, const char* scope, float k, int& sel_kind,
                      int& sel_status) {
    constexpr int kCatX = kM, kCatW = 400, kListTop = 262, kCatH = 64;
    constexpr int kPaneX = 620, kPaneW = kRightEdge - kPaneX, kRowH = 70, kRowsBottom = 836;
    constexpr int kHelpY = 868;
    bool moving = false;
    static SettingEntry rows[kMaxSettings];
    Lock();
    const int n = std::min(setting_count, kMaxSettings);
    memcpy(rows, g_settings, sizeof(SettingEntry) * size_t(n));
    GameEntry game{};
    constexpr int kIcon = 72; // the scope's picture
    if (scope[0] && g_game_count > 0) {
        game = g_games[std::clamp(g_game_sel, 0, g_game_count - 1)];
        // Scaled here, under the lock (the menu may free the icon once a new list is handed
        // over); drawn below from the copy, which only this thread frees.
        game.small = const_cast<uint32_t*>(ScaledOnce(game.icon, kIcon));
        game.small_size = game.small ? kIcon : 0;
        game.big = nullptr, game.big_size = 0;
        if (!game.small)
            game.icon = nullptr; // (no memory: the initials tile, nothing read from the icon later)
    }
    Unlock();
    const int sel = std::clamp(setting_sel, 0, std::max(0, n - 1));
    sel_kind = n > 0 ? rows[sel].kind : kSettingText;
    sel_status = n > 0 ? rows[sel].status : 0;

    // Categories: runs of rows with the same group.
    int cat_first[kMaxSettings], cat_count = 0, sel_cat = 0;
    for (int i = 0; i < n; i++) {
        if (i == 0 || strcmp(rows[i].group, rows[i - 1].group) != 0)
            cat_first[cat_count++] = i;
        if (i == sel)
            sel_cat = cat_count - 1;
    }
    if (n == 0)
        return false;
    const int first = cat_first[sel_cat];
    const int last = sel_cat + 1 < cat_count ? cat_first[sel_cat + 1] : n;
    const int sel_in_cat = sel - first;

    // The category list; its highlight glides.
    if (g_anim.cat_bar < 0)
        g_anim.cat_bar = float(sel_cat);
    moving |= ApproachUnit(g_anim.cat_bar, float(sel_cat), k * 1.3f);
    const int bar_y = kListTop + int(g_anim.cat_bar * float(kCatH));
    if (!rows_focus)
        RoundRect(kCatX - 20, bar_y, kCatW, kCatH - 8, 18, kWhite);
    else
        RoundRect(kCatX - 20, bar_y + 14, 4, kCatH - 36, 2, kWhite);
    for (int c = 0; c < cat_count; c++) {
        const int y = kListTop + c * kCatH;
        const float cover = rows_focus ? 0.0f : std::clamp(1.0f - std::fabs(g_anim.cat_bar - float(c)), 0.0f, 1.0f);
        const bool on = c == sel_cat;
        const Font& f = on ? kBold : kRegular;
        const uint32_t color = Mix(on ? kWhite : kDim, kInk, cover);
        DrawText(f, kCatX, y + (kCatH - 8 - f.height) / 2, rows[cat_first[c]].group, color, kCatX + kCatW - 30);
    }

    // The category's rows (scrolling only if they don't fit).
    if (g_anim.rows_cat != sel_cat) {
        if (g_anim.rows_cat >= 0)
            g_anim.rows_fade = 0, g_anim.row_bar = float(sel_in_cat), g_anim.row_scroll = 0;
        g_anim.rows_cat = sel_cat;
    }
    moving |= ApproachUnit(g_anim.rows_fade, 1.0f, k * 1.2f);
    const uint32_t op = uint32_t(256 * Ease(g_anim.rows_fade));
    const int count = last - first, view = kRowsBottom - kListTop;
    const int target = std::clamp(sel_in_cat * kRowH - view / 2 + kRowH, 0, std::max(0, count * kRowH - view));
    moving |= Approach(g_anim.row_scroll, float(target), k);
    const int scroll = int(g_anim.row_scroll);
    if (g_anim.row_bar < 0)
        g_anim.row_bar = float(sel_in_cat);
    moving |= ApproachUnit(g_anim.row_bar, float(sel_in_cat), k * 1.4f);
    if (rows_focus)
        RoundRect(kPaneX - 20, kListTop + int(g_anim.row_bar * float(kRowH)) - scroll, kPaneW + 40, kRowH - 8, 18,
                  kWhite);
    const int vr = kPaneX + kPaneW - 8;
    for (int j = 0; j < count; j++) {
        const int i = first + j;
        const SettingEntry& e = rows[i];
        const int y = kListTop + j * kRowH - scroll, mid = y + (kRowH - 8) / 2;
        if (y < kListTop - kRowH / 2 || y + kRowH > kRowsBottom + kRowH / 2)
            continue;
        const float cover = rows_focus ? std::clamp(1.0f - std::fabs(g_anim.row_bar - float(j)), 0.0f, 1.0f) : 0.0f;
        const bool hl = cover > 0.5f;
        if (e.changed)
            Disc(kPaneX - 6, mid, 4, Mix(kWhite, kInk, cover));
        DrawText(kRegular, kPaneX + 10, mid - kStatusFontHeight / 2, e.label, Mix(kText, kInk, cover), vr - 200, op);
        if (e.kind == kSettingToggle) {
            const float on = strcmp(e.value, "On") == 0 ? 1.0f : 0.0f;
            if (!g_anim.toggle_known[i])
                g_anim.toggle[i] = on, g_anim.toggle_known[i] = true;
            moving |= ApproachUnit(g_anim.toggle[i], on, k * 1.4f);
            Toggle(vr, mid - 17, g_anim.toggle[i], hl);
            continue;
        }
        const uint32_t vc = Mix(e.kind == kSettingAction ? kDim : kWhite, kInk, cover);
        int right = vr;
        if (e.kind == kSettingChoice && hl) { // < value > on the focused row
            Chevron(right - 6, mid, 1, kInk);
            right -= 30;
        } else if (e.kind == kSettingAction) {
            Chevron(right - 6, mid, 1, Mix(kFaint, kInk, cover));
            right -= 30;
        }
        const int vw = TextWidth(kBold, e.value);
        DrawText(kBold, right - vw, mid - kBoldFontHeight / 2, e.value, vc, kWidth, op);
        if (e.kind == kSettingChoice && hl)
            Chevron(right - vw - 24, mid, -1, kInk);
        if (e.status != 0)
            Disc(right - vw - 22, mid, 6, e.status > 0 ? Mix(kWhite, kInk, cover) : kBad);
    }
    // What scrolled past the rows' ends; then what sits there.
    RepaintBackground(0, kListTop - 24);
    RepaintBackground(kRowsBottom + 4, kHeight);
    DrawText(kTitleFont, kPaneX, 126, rows[first].group, kWhite);
    // Whose settings these are.
    if (scope[0]) {
        Shadow(kCatX, 142, kIcon, kIcon, 14);
        DrawCardImage(game, kCatX, 142, kIcon);
        char title[256];
        CopyText(title, sizeof(title), game.title);
        Ellipsize(kBold, title, sizeof(title), kCatW - kIcon - 20);
        DrawText(kBold, kCatX + kIcon + 20, 142, title, kWhite);
        DrawText(kRegular, kCatX + kIcon + 20, 142 + kBoldFontHeight, scope, kDim);
    } else {
        DrawText(kBold, kCatX, 142, N_("All games"), kWhite);
        DrawText(kRegular, kCatX, 142 + kBoldFontHeight, N_("Every game uses these"), kDim);
    }

    // Help: the focused row's, or the category's purpose.
    const int key = rows_focus ? sel : -1 - sel_cat;
    if (key != g_anim.help_key)
        g_anim.help_key = key, g_anim.help_fade = 0;
    moving |= ApproachUnit(g_anim.help_fade, 1.0f, k);
    const char* help = rows_focus ? rows[sel].help : CategoryBlurb(rows[first].group);
    FillBlend(kPaneX - 20, kHelpY - 22, kPaneW + 40, 1, kWhite, kLineAlpha);
    DrawWrapped(kRegular, kPaneX, kHelpY, help, kPaneW, 2, kDim, uint32_t(256 * Ease(g_anim.help_fade)));
    return moving;
}

// --- controllers tab ----------------------------------------------------------------------------

// A DualShock 4 seen from the front, scale s, centred at (cx, cy): every input lights up white.
void DrawPad(const Ps4LauncherPad& p, int cx, int cy, float s) {
    const auto S = [s](float v) { return int(std::lround(v * s)); };
    const uint32_t body = Rgb(26, 26, 26), part = Rgb(64, 64, 64), mark = Rgb(150, 150, 150);
    const uint32_t b = p.buttons;
    const auto down = [b](uint32_t bit) { return (b & bit) != 0; };
    // Triggers (L2/R2: filled as far as pressed) and shoulders above the body.
    for (const int side : {-1, 1}) {
        const int x = cx + side * S(118) - S(42);
        const int value = side < 0 ? p.l2 : p.r2;
        RoundRect(x, cy - S(128), S(84), S(24), S(10), part);
        if (value > 4) {
            const int w = std::max(S(20), S(84) * value / 255);
            RoundRect(side < 0 ? x : x + S(84) - w, cy - S(128), w, S(24), S(10), kWhite);
        }
        RoundRect(x, cy - S(98), S(84), S(14), S(7), down(side < 0 ? 0x0400 : 0x0800) ? kWhite : part);
    }
    // The body and its grips (one colour: the union reads as one shape).
    Disc(cx - S(126), cy + S(58), S(60), body);
    Disc(cx + S(126), cy + S(58), S(60), body);
    RoundRect(cx - S(180), cy - S(78), S(360), S(150), S(62), body);
    // The light bar along the top, in the pad's colour.
    const uint32_t light = Rgb(uint8_t(p.light >> 16), uint8_t(p.light >> 8), uint8_t(p.light));
    RoundRect(cx - S(64), cy - S(78), S(128), S(5), S(2), p.connected ? light : part);
    // Touchpad, with the fingers on it; clicked: lit.
    const int tx = cx - S(66), ty = cy - S(66), tw = S(132), th = S(70);
    RoundRect(tx, ty, tw, th, S(12), down(0x100000) ? Rgb(200, 200, 200) : Rgb(40, 40, 40));
    for (int f = 0; f < std::min(p.touches, 2); f++)
        Disc(tx + int(int64_t(tw) * std::min<int>(p.tx[f], 1919) / 1920),
             ty + int(int64_t(th) * std::min<int>(p.ty[f], 942) / 943), S(7), down(0x100000) ? kInk : kWhite);
    // Share and Options.
    RoundRect(cx - S(92), cy - S(62), S(10), S(24), S(5), part);
    RoundRect(cx + S(82), cy - S(62), S(10), S(24), S(5), down(0x0008) ? kWhite : part);
    // D-pad.
    {
        const int dx = cx - S(118), dy = cy - S(16), a = S(22), g = S(24);
        const struct { int ox, oy; uint32_t bit; } arms[] = {{0, -1, 0x0010}, {1, 0, 0x0020}, {0, 1, 0x0040}, {-1, 0, 0x0080}};
        for (const auto& arm : arms)
            RoundRect(dx + arm.ox * g - a / 2, dy + arm.oy * g - a / 2, a, a, S(5), down(arm.bit) ? kWhite : part);
    }
    // Face buttons: a ring with its symbol; pressed, a white disc with a black symbol.
    {
        const int fx = cx + S(118), fy = cy - S(16), g = S(27), r = S(14);
        const struct { int ox, oy; uint32_t bit; Button which; } faces[] = {
            {0, -1, 0x1000, Button::Triangle}, {1, 0, 0x2000, Button::Circle},
            {0, 1, 0x4000, Button::Cross}, {-1, 0, 0x8000, Button::Square}};
        for (const auto& f : faces) {
            const int bx = fx + f.ox * g, by = fy + f.oy * g;
            const bool on = down(f.bit);
            if (on)
                Disc(bx, by, r, kWhite);
            else
                Ring(bx, by, r, 2, part);
            const uint32_t c = on ? kInk : mark;
            const int q = std::max(4, r / 2);
            switch (f.which) {
            case Button::Cross:
                Line(bx - q, by - q, bx + q, by + q, 2, c);
                Line(bx - q, by + q, bx + q, by - q, 2, c);
                break;
            case Button::Circle:
                Ring(bx, by, q + 1, 2, c);
                break;
            case Button::Triangle:
                Line(bx, by - q - 1, bx - q - 1, by + q - 1, 2, c);
                Line(bx, by - q - 1, bx + q + 1, by + q - 1, 2, c);
                Line(bx - q - 1, by + q - 1, bx + q + 1, by + q - 1, 2, c);
                break;
            case Button::Square:
                RoundOutline(bx - q, by - q, 2 * q + 1, 2 * q + 1, 1, 2, c);
                break;
            }
        }
    }
    // Sticks: the well, and the thumb where the stick points; clicked (L3/R3): white.
    for (const int side : {-1, 1}) {
        const int wx = cx + side * S(62), wy = cy + S(46), well = S(30);
        const int sx = side < 0 ? p.lx : p.rx, sy = side < 0 ? p.ly : p.ry;
        Disc(wx, wy, well, Rgb(14, 14, 14));
        Ring(wx, wy, well, 2, part);
        const int ox = (sx - 128) * S(14) / 128, oy = (sy - 128) * S(14) / 128;
        const bool click = down(side < 0 ? 0x0002 : 0x0004);
        const int moved = std::max(std::abs(sx - 128), std::abs(sy - 128));
        Disc(wx + ox, wy + oy, S(18), click ? kWhite : Mix(Rgb(80, 80, 80), Rgb(170, 170, 170), float(moved) / 128.0f));
    }
    // The PS button (the system's: never reaches the app).
    Disc(cx, cy + S(40), S(8), part);
}

bool DrawControllersPage(double now) {
    Ps4LauncherPad pads[kLauncherMaxPads];
    Lock();
    const int n = std::min(g_pad_count, kLauncherMaxPads);
    memcpy(pads, g_pads, sizeof(Ps4LauncherPad) * size_t(n));
    Unlock();
    (void)now;
    if (n == 0) {
        const char* a = N_("No controller");
        const char* b = N_("Turn on a DualShock 4 and sign in with it: each signed-in user's controller is a player.");
        DrawText(kTitleFont, (kWidth - TextWidth(kTitleFont, a)) / 2, 420, a, kWhite);
        DrawText(kRegular, (kWidth - TextWidth(kRegular, b)) / 2, 420 + kTitleFontHeight + 10, b, kDim);
        return false;
    }
    constexpr int kTop = 150, kH = 660, kGap = 36;
    const int w = std::min(560, (kRightEdge - kM - (n - 1) * kGap) / n);
    const int x0 = (kWidth - (n * w + (n - 1) * kGap)) / 2;
    const float s = std::min(1.25f, float(w - 30) / 400.0f);
    for (int i = 0; i < n; i++) {
        const Ps4LauncherPad& p = pads[i];
        const int x = x0 + i * (w + kGap);
        RoundOutline(x, kTop, w, kH, 28, 1, kWhite, kLineAlpha); // (outlined only: a filled panel per pad costs a blend per pixel)
        const uint32_t light = Rgb(uint8_t(p.light >> 16), uint8_t(p.light >> 8), uint8_t(p.light));
        // Player number with the light bar's colour, the user's name.
        char player[96];
        snprintf(player, sizeof(player), "%s", TrF("Player {}", p.player).c_str());
        Disc(x + 44, kTop + 52, 9, p.connected ? light : kFaint);
        DrawText(kBold, x + 66, kTop + 52 - kBoldFontHeight / 2, player, kWhite);
        char name[32];
        CopyText(name, sizeof(name), p.name);
        Ellipsize(kRegular, name, sizeof(name), w - 70);
        DrawText(kRegular, x + 34, kTop + 84, name, kDim);
        DrawPad(p, x + w / 2, kTop + 360, s);
        // Status: what's live now.
        const char* status = !p.connected               ? N_("Controller off")
                             : (p.rumble_big | p.rumble_small) ? N_("Rumbling")
                             : p.buttons || p.touches   ? N_("Input")
                                                        : N_("Connected");
        const int sw = TextWidth(kRegular, status);
        DrawText(kRegular, x + (w - sw) / 2, kTop + kH - 72, status, p.connected ? kText : kBad);
    }
    const char* note = N_("Players follow sign-in order. Press L2 or R2 to test a controller's rumble.");
    DrawText(kRegular, (kWidth - TextWidth(kRegular, note)) / 2, kTop + kH + 30, note, kDim);
    return false;
}

// --- screensaver --------------------------------------------------------------------------------
//
// After a few idle minutes (Settings > Launcher): the games' pictures one after another, each
// slowly panning and zooming (Ken Burns) in a large card over its own glow, cross-fading into the
// next. Cheap: each picture is enlarged once (kArt pixels square, Catmull-Rom) when its slide
// begins; a frame draws the card's kView square from it with a bilinear pan/zoom (packed 8.8
// fixed point, no per-frame filtering beyond that) plus the half-resolution glow, at ~30 Hz.

constexpr int kArt = 600, kView = 520;
constexpr double kSlideTime = 9.0, kSlideFade = 1.6;
struct Saver {
    bool running = false;
    double t0 = 0;             // when it began
    int order[kMaxGames];      // games with a picture, shuffled
    int count = 0;
    int slide = -1;            // the slide shown (index into order)
    uint32_t* art[2] = {};     // enlarged pictures: [0] this slide, [1] the previous one
    char title[2][96] = {};
    uint32_t* prev_frame = nullptr; // the launcher at the moment it began (fades out)
} g_saver;

// Draws kView x kView of the slide's art at (x, y): the window panning/zooming with p (0..1),
// direction by the slide number; alpha 256 opaque, less blends over what's there.
void DrawKenBurns(const uint32_t* art, int x, int y, double p, int slide, uint32_t alpha) {
    constexpr int kR = 24; // corner radius
    const float zoom = 1.0f + 0.12f * float(slide & 1 ? 1.0 - p : p); // in and out by turns
    const float win = float(kArt) / zoom; // the source window's size
    static const float kDirs[4][2] = {{-1, -1}, {1, -0.5f}, {-0.6f, 1}, {1, 1}};
    const float* d = kDirs[slide & 3];
    const float travel = (float(kArt) - win) * 0.5f;
    const float pan = float(p) * 2 - 1; // -1 .. 1
    const float cx = float(kArt) / 2 + d[0] * travel * pan, cy = float(kArt) / 2 + d[1] * travel * pan;
    const float x0 = cx - win / 2, y0 = cy - win / 2, step = win / float(kView);
    // Per column: the source pixel and the weight of the next one (8 bits).
    static int sx[kView];
    static uint32_t wx[kView];
    for (int c = 0; c < kView; c++) {
        const float f = std::clamp(x0 + (float(c) + 0.5f) * step - 0.5f, 0.0f, float(kArt - 2));
        sx[c] = int(f);
        wx[c] = uint32_t((f - float(sx[c])) * 256.0f);
    }
    for (int r = 0; r < kView; r++) {
        const int py = y + r;
        if (py < 0 || py >= kHeight)
            continue;
        const float f = std::clamp(y0 + (float(r) + 0.5f) * step - 0.5f, 0.0f, float(kArt - 2));
        const int sy = int(f);
        const uint32_t wy = uint32_t((f - float(sy)) * 256.0f);
        const uint32_t* row0 = art + size_t(sy) * kArt;
        const uint32_t* row1 = row0 + kArt;
        uint32_t* dst = g_frame + size_t(py) * kWidth + x;
        const bool corner_row = r < kR || r >= kView - kR;
        for (int c = 0; c < kView; c++) {
            const int s0 = sx[c];
            const uint32_t top = Lerp(row0[s0], row0[s0 + 1], wx[c]), bottom = Lerp(row1[s0], row1[s0 + 1], wx[c]);
            uint32_t px = Lerp(top, bottom, wy);
            uint32_t a = alpha;
            if (corner_row && (c < kR || c >= kView - kR))
                a = a * RoundCoverage(x + c, py, x, y, kView, kView, kR) / 255;
            dst[c] = a >= 256 ? px : Lerp(dst[c], px, a);
        }
    }
}

void StartSaver() {
    Lock();
    g_saver.count = 0;
    for (int i = 0; i < g_game_count; i++)
        if (g_games[i].icon)
            g_saver.order[g_saver.count++] = i;
    // A shuffle, the same each time from where the selection is (no clock-seeded surprises).
    uint32_t h = 2166136261u ^ uint32_t(g_game_sel);
    for (int i = g_saver.count - 1; i > 0; i--) {
        h = h * 1664525u + 1013904223u;
        std::swap(g_saver.order[i], g_saver.order[int(h % uint32_t(i + 1))]);
    }
    Unlock();
    g_saver.running = true;
    g_saver.t0 = Elapsed();
    g_saver.slide = -1;
    if (!g_saver.prev_frame)
        g_saver.prev_frame = static_cast<uint32_t*>(malloc(kFrameBytes));
    if (g_saver.prev_frame)
        memcpy(g_saver.prev_frame, g_frame, kFrameBytes);
}

void StopSaver() {
    g_saver.running = false;
    for (int i = 0; i < 2; i++) {
        free(g_saver.art[i]);
        g_saver.art[i] = nullptr;
    }
    free(g_saver.prev_frame);
    g_saver.prev_frame = nullptr;
}

void DrawScreensaver() {
    const double now = Elapsed(), t = now - g_saver.t0;
    const int slide = int(t / kSlideTime);
    const double in_slide = t - double(slide) * kSlideTime;
    if (g_saver.count > 0 && slide != g_saver.slide) {
        // The next picture: enlarge it once; the previous one stays for the cross-fade.
        std::swap(g_saver.art[0], g_saver.art[1]);
        memcpy(g_saver.title[1], g_saver.title[0], sizeof(g_saver.title[0]));
        free(g_saver.art[0]);
        g_saver.art[0] = nullptr;
        Lock();
        const int game = g_saver.order[slide % g_saver.count];
        const uint32_t* icon = game < g_game_count ? g_games[game].icon : nullptr;
        CopyText(g_saver.title[0], sizeof(g_saver.title[0]), game < g_game_count ? g_games[game].title : "");
        g_saver.art[0] = icon ? ScaleIcon(icon, kArt) : nullptr;
        SetBackdrop(icon, false, kGlowSaver, kSlideFade); // (reads the icon: under the lock)
        Unlock();
        if (g_saver.slide < 0 || g_saver.count == 1) { // the first slide: nothing to fade from
            free(g_saver.art[1]);
            g_saver.art[1] = nullptr;
        }
        g_saver.slide = slide;
    }
    UpdateBackdrop();
    RepaintBackground(0, kHeight);
    constexpr int kX = (kWidth - kView) / 2, kY = (kHeight - kView - 44 - kStatusFontHeight) / 2;
    if (g_saver.count == 0) { // no pictures: the logo, drifting slowly
        const float a = float(t * 0.13), b = float(t * 0.09);
        DrawLogoBig(kWidth / 2 + int(180 * std::sin(a)), kHeight / 2 + int(110 * std::sin(b * 1.7f)), 1.0f, 0.55f);
    } else {
        const double p = std::min(1.0, in_slide / (kSlideTime + kSlideFade));
        const float fade = Ease(float(in_slide / kSlideFade));
        if (g_saver.art[1] && fade < 1) { // the previous slide, still moving, under the new one
            const double pp = std::min(1.0, (in_slide + kSlideTime) / (kSlideTime + kSlideFade));
            Shadow(kX, kY, kView, kView, 24);
            DrawKenBurns(g_saver.art[1], kX, kY, pp, slide - 1, 256);
        } else {
            Shadow(kX, kY, kView, kView, 24);
        }
        if (g_saver.art[0])
            DrawKenBurns(g_saver.art[0], kX, kY, p, slide, g_saver.art[1] ? uint32_t(256 * fade) : 256);
        // The game's name, small, fading with its picture.
        const char* name = g_saver.title[0];
        const int nw = TextWidth(kRegular, name);
        DrawText(kRegular, (kWidth - nw) / 2, kY + kView + 44, name, kDim, kWidth,
                 uint32_t(256 * Ease(float(std::min(in_slide, kSlideTime - in_slide) / 0.8))));
    }
    // The launcher fading out as it begins.
    if (g_saver.prev_frame && t < 1.2) {
        const float f = 1.0f - EaseOut(float(t / 1.2));
        for (size_t i = 0; i < size_t(kWidth) * kHeight; i++)
            g_frame[i] = Lerp(g_frame[i], g_saver.prev_frame[i], uint32_t(256 * f));
    } else if (g_saver.prev_frame) {
        free(g_saver.prev_frame);
        g_saver.prev_frame = nullptr;
    }
}

// --- the launcher -------------------------------------------------------------------------------

// The loading screen's card: centred above the title (DrawLaunch zooms the chosen card into it).
constexpr int kLoadX = (kWidth - kLoadingCard) / 2, kLoadY = 196;

// A game was chosen: its card moves and grows into its place on the loading screen (DrawLoading)
// while the launcher fades out behind it. Returns true until done.
bool DrawLaunch(double now) {
    if (!g_launch_snapped)
        g_launch_snapped = SnapshotFrame();
    const float t = Ease(float((now - g_launch_t0) / 0.32));
    Lock();
    const int sel = std::clamp(g_game_sel, 0, std::max(0, g_game_count - 1));
    if (g_game_count > 0)
        SetBackdrop(g_games[sel].icon);
    char title[256] = "";
    if (g_game_count > 0)
        CopyText(title, sizeof(title), g_games[sel].title);
    Unlock();
    DrawBackground();
    DrawBrand();
    BlendPrev(0, uint32_t((1.0f - t) * 256.0f));
    const float from_x = float(g_anim.sel_x), from_y = float(g_anim.sel_y), from_size = float(std::max(g_anim.sel_size, 1));
    const int size = int(from_size + (float(kLoadingCard) - from_size) * t);
    const int x = int(from_x + (float(kLoadX) - from_x) * t), y = int(from_y + (float(kLoadY) - from_y) * t);
    Shadow(x, y, size, size, 24);
    if (g_game_count > 0) {
        Lock();
        DrawCardImage(g_games[sel], x, y, size);
        Unlock();
    }
    Ellipsize(kTitleFont, title, sizeof(title), kRightEdge - kM);
    DrawText(kTitleFont, (kWidth - TextWidth(kTitleFont, title)) / 2, kLoadY + kLoadingCard + 52, title, kWhite,
             kWidth, uint32_t(256 * t));
    return t < 1.0f;
}

// 0.7.0 (agent B): a message box over the launcher (ps4_launcher_dialog: the updater's questions).
struct DialogText {
    bool on = false;
    char title[kLineLen] = "", body[3072] = "", confirm[96] = "", cancel[96] = ""; // (0.9.0: room for translations)
} g_dialog;

void DrawDialog() {
    if (UiNew()) // (agent J)
        return NuDrawDialog();
    Lock();
    const DialogText d = g_dialog;
    Unlock();
    if (!d.on)
        return;
    FillBlend(0, 0, kWidth, kHeight, kInk, 170); // the launcher dims behind it
    constexpr int kW = 1000, kPad = 56;
    // Height: the title, the body's lines (each '\n' starts one; long ones wrap, at most 12 in all), the hints.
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
    // Lines each takes once wrapped (as DrawWrapped breaks them, at most 3).
    const auto wrapped = [](const char* p, int max_w) { return WrappedLines(kRegular, p, max_w, 3); };
    int body_lines = 0;
    for (int i = 0; i < count; i++)
        body_lines += lines[i][0] ? wrapped(lines[i], kW - 2 * kPad) : 1;
    body_lines = std::min(body_lines, 14);
    const bool hints = d.confirm[0] || d.cancel[0];
    const int h = kPad + kBoldFontHeight + 28 + body_lines * (kStatusFontHeight + 2) + (hints ? 40 + 48 : 0) + kPad;
    const int x = (kWidth - kW) / 2, y = (kHeight - h) / 2;
    Shadow(x, y, kW, h, 28);
    RoundRect(x, y, kW, h, 28, Rgb(24, 24, 24));
    RoundOutline(x, y, kW, h, 28, 1, kWhite, kLineAlpha);
    DrawText(kBold, x + kPad, y + kPad, d.title, kWhite, x + kW - kPad);
    int ty = y + kPad + kBoldFontHeight + 28, used = 0;
    for (int i = 0; i < count && used < body_lines; i++) {
        if (!lines[i][0]) {
            ty += kStatusFontHeight + 2, used++;
            continue;
        }
        const int max_lines = std::min(3, body_lines - used);
        const int after = DrawWrapped(kRegular, x + kPad, ty, lines[i], kW - 2 * kPad, max_lines, kText);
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
        DrawHints(items, n, x + kW - kPad, y + h - kPad - 40);
    }
}

void DrawLauncher() {
    if (NuLauncherHook()) // (agent J) New, or a switch between New and Old
        return;
    const double now = Elapsed();
    const float dt = g_anim.last > 0 ? float(std::min(now - g_anim.last, 0.1)) : 1.0f;
    g_anim.last = now;
    const float k = 1.0f - std::exp(-dt * 16.0f); // easing toward targets
    bool moving = false;
    if (g_launch_t0 >= 0) {
        g_animating = DrawLaunch(now);
        return;
    }
    if (g_saver_on) {
        if (!g_saver.running)
            StartSaver();
        DrawScreensaver();
        g_animating = true;
        g_slow = true;
        return;
    }
    if (g_saver.running) { // back from the screensaver: the launcher fades in from it
        StopSaver();
        if (SnapshotFrame())
            g_anim.page_fade = 1;
    }
    g_slow = false;

    Lock();
    const int tab = g_tab, game_sel = g_game_sel, setting_sel = g_setting_sel, game_count = g_game_count,
              setting_count = g_setting_count, install_count = g_install_count;
    const bool has_pad = g_has_pad, scope_switchable = g_scope_switchable, rows_focus = g_settings_rows;
    const int layout = g_layout;
    char scope[kLineLen];
    CopyText(scope, sizeof(scope), g_scope);
    // The backdrop glows with the selected game (on every tab: it stays put).
    SetBackdrop(game_count > 0 ? g_games[std::clamp(game_sel, 0, game_count - 1)].icon : nullptr);
    Unlock();

    // A new page (tab, layout, or the settings' scope) cross-fades from the last frame shown.
    if (g_anim.last_tab >= 0 && (tab != g_anim.last_tab || layout != g_anim.last_layout ||
                                 (tab == kLauncherSettings && strcmp(scope, g_anim.last_scope) != 0))) {
        if (SnapshotFrame())
            g_anim.page_fade = 1;
        g_anim.rows_cat = -1, g_anim.cat_bar = -1, g_anim.row_bar = -1; // settings: no glide across pages
    }
    g_anim.last_tab = tab, g_anim.last_layout = layout;
    CopyText(g_anim.last_scope, sizeof(g_anim.last_scope), scope);

    moving |= UpdateBackdrop();
    RepaintBackground(0, kHeight);

    const auto draw_header = [&] {
        const int brand_end = DrawBrand();
        // Text tabs between their shoulder buttons; a thin white line glides under the current one.
        const char* tabs[kLauncherTabCount] = {N_("Games"), N_("Controllers"), N_("Settings")};
        int tx = std::max(470, brand_end + 64);
        tx = DrawPill(tx, 48, "L1") + 18;
        int xs[kLauncherTabCount], ws[kLauncherTabCount];
        const int seg_y = 44, seg_h = 48;
        for (int i = 0; i < kLauncherTabCount; i++) {
            ws[i] = TextWidth(kBold, tabs[i]);
            xs[i] = tx;
            tx += ws[i] + 44;
        }
        const int t = std::clamp(tab, 0, kLauncherTabCount - 1);
        if (g_anim.tab_x < 0)
            g_anim.tab_x = float(xs[t]), g_anim.tab_w = float(ws[t]);
        moving |= Approach(g_anim.tab_x, float(xs[t]), k);
        moving |= Approach(g_anim.tab_w, float(ws[t]), k);
        FillRect(int(g_anim.tab_x), seg_y + seg_h + 2, int(g_anim.tab_w), 3, kWhite);
        for (int i = 0; i < kLauncherTabCount; i++)
            DrawText(kBold, xs[i], seg_y + (seg_h - kBoldFontHeight) / 2, tabs[i], i == t ? kWhite : kDim);
        DrawPill(tx - 44 + 18, 48, "R1");
        const time_t clock_now = time(nullptr);
        if (const tm* local = localtime(&clock_now)) {
            char clock_text[16];
            snprintf(clock_text, sizeof(clock_text), "%d:%02d", local->tm_hour, local->tm_min);
            DrawText(kRegular, kRightEdge - TextWidth(kRegular, clock_text), 56, clock_text, kDim);
        }
    };
    char install_text[48];
    snprintf(install_text, sizeof(install_text), "%s", TrF("Install ({})", install_count).c_str());
    if (tab == kLauncherGames) {
        if (game_count == 0) {
            DrawText(kTitleFont, kM, 300, N_("No games yet"), kWhite);
            DrawText(kM, 300 + kTitleFontHeight + 16, N_("Copy games (.nsp, .xci) or homebrew (.nro) to /data/switch-emu/games"), kText);
            DrawText(kM, 300 + kTitleFontHeight + 58, N_("over FTP, then restart the app. Keys and firmware: Settings > System."), kText);
            const HintItem hints[] = {{-1, "R1", N_("Settings")}};
            DrawHints(hints, 1);
        } else {
            moving |= layout == kLayoutShelf ? DrawGamesShelf(game_sel, game_count, k)
                                             : DrawGamesGrid(game_sel, game_count, k);
            HintItem hints[3];
            int n = 0;
            if (layout != kLayoutShelf) { // (the shelf shows them as buttons)
                hints[n++] = {int(Button::Cross), nullptr, N_("Play")};
                hints[n++] = {int(Button::Square), nullptr, N_("Game settings")};
            }
            if (install_count > 0)
                hints[n++] = {int(Button::Triangle), nullptr, install_text};
            DrawHints(hints, n);
        }
    } else if (tab == kLauncherControllers) {
        moving |= DrawControllersPage(now);
        const HintItem hints[] = {{-1, "L2 / R2", N_("Rumble")}};
        DrawHints(hints, 1);
    } else {
        int kind = kSettingText, status = 0;
        moving |= DrawSettingsPage(setting_sel, setting_count, rows_focus, scope, k, kind, status);
        HintItem hints[3];
        int n = 0;
        const char* cross = !rows_focus                 ? N_("Open")
                            : kind == kSettingAction    ? N_("Select")
                            : kind == kSettingText      ? (status ? N_("Check again") : nullptr)
                                                        : N_("Change");
        if (cross)
            hints[n++] = {int(Button::Cross), nullptr, cross};
        hints[n++] = {int(Button::Circle), nullptr, N_("Back")};
        if (scope_switchable)
            hints[n++] = {int(Button::Square), nullptr, scope[0] ? N_("All games") : N_("This game")};
        DrawHints(hints, n);
    }

    draw_header();
    DrawToast(now);
    moving |= g_toast[0] && now < g_toast_until;

    if (!has_pad)
        DrawText(kM, kHintY + (40 - kStatusFontHeight) / 2, N_("Connect a controller"), kBad);
    if (g_anim.page_fade > 0) { // below the header, which stays put
        BlendPrev(104, uint32_t(Ease(g_anim.page_fade) * 256.0f));
        g_anim.page_fade = std::max(0.0f, g_anim.page_fade - dt / 0.22f);
        moving = true;
    }
    DrawDialog(); // (agent B) over everything
    g_animating = moving;
}

// --- loading screen (drawn into the Vulkan swap chain's first image until the game's first frame)

char g_loading_title[96] = "";
const uint32_t* g_loading_icon = nullptr;

// Loading screen state (ps4_loading_*): what is really happening between the launcher and the
// game's first frame, so nothing pretends to know how long the unknown part takes.
struct LoadingState {
    std::atomic<int> stage{0};          // 0 starting the graphics, 1 shaders from the cache, 2 starting the game
    std::atomic<unsigned> cache_done{0}, cache_total{0};
    std::atomic<unsigned long long> shaders_at_start{0};
    double shown = NAN, stage_time = NAN; // Elapsed() when first drawn / when the stage began (NaN: not yet)
    std::atomic<bool> failed{false};      // the game stopped responding (ps4_loading_failed)
    char failed_detail[600] = ""; // (0.9.0: room for a translation)
} g_load;

void DrawSpinner(int cx, int cy, double t); // below

const char* const kLoadingTips[] = {
    N_("Hold L3 + R3 (press both sticks) for a second in a game to open the Home menu."),
    N_("Square on a game gives it its own settings: resolution, console mode and more."),
    N_("Shaders built now are saved: the next start of this game loads them from the cache."),
    N_("Async shaders (Settings > Performance) keeps games moving while new shaders build."),
    N_("Updates and DLC go in /data/switch-emu/install - Triangle in the launcher installs them."),
    N_("The Controllers tab shows which player each signed-in controller is."),
};

// A light running round a rounded rectangle's outline (the loading animation): a bright head at
// `phase` (0..1 of a turn, clockwise from the top) with a tail fading behind it, over a faint ring.
// Only the outline's pixels are touched (a few thousand: cheap at the loading screen's 15 Hz).
void DrawOrbit(int x, int y, int w, int h, int r, int thick, double phase, uint32_t color, bool still) {
    const float cx = float(x) + float(w) / 2, cy = float(y) + float(h) / 2;
    const int ix = x + thick, iy = y + thick, iw = w - 2 * thick, ih = h - 2 * thick, ir = std::max(0, r - thick);
    for (int py = std::max(y, 0); py < std::min(y + h, kHeight); py++) {
        uint32_t* row = g_frame + size_t(py) * kWidth;
        const bool edge_row = py < y + std::max(r, thick) || py >= y + h - std::max(r, thick);
        const auto pixel = [&](int px) {
            const uint32_t outer = RoundCoverage(px, py, x, y, w, h, r);
            const uint32_t in = (px >= ix && px < ix + iw && py >= iy && py < iy + ih)
                                    ? RoundCoverage(px, py, ix, iy, iw, ih, ir)
                                    : 0;
            if (outer <= in)
                return;
            float level = 0.22f;
            if (!still) {
                // Angle clockwise from the top, 0..1; how far behind the head.
                const float a = std::atan2(float(px) - cx, cy - float(py)) / 6.2831853f;
                float behind = float(phase) - (a < 0 ? a + 1 : a);
                behind -= std::floor(behind);
                level = std::max(level, behind < 0.45f ? 1.0f - behind / 0.45f : 0.0f);
                level = std::max(level, behind > 0.985f ? (behind - 0.985f) / 0.015f : 0.0f); // soft head
            }
            const uint32_t a8 = uint32_t(float(outer - in) * level);
            if (a8)
                row[px] = Blend(row[px], color, std::min(a8, 255u));
        };
        if (edge_row) {
            for (int px = std::max(x, 0); px < std::min(x + w, kWidth); px++)
                pixel(px);
        } else {
            for (int px = x; px < x + std::max(r, thick); px++)
                pixel(px);
            for (int px = x + w - std::max(r, thick); px < x + w; px++)
                pixel(px);
        }
    }
}

void DrawLoading(const char* /*progress*/) {
    if (UiNew()) // (agent J)
        return NuDrawLoading();
    const double now = Elapsed();
    if (std::isnan(g_load.shown))
        g_load.shown = now;
    if (std::isnan(g_load.stage_time))
        g_load.stage_time = now;
    GameEntry g{};
    CopyText(g.title, sizeof(g.title), g_loading_title[0] ? g_loading_title : N_("Starting"));
    g.icon = g_loading_icon;
    g.accent = g.icon ? AverageColor(g.icon) : TileColor(g.title);
    SetBackdrop(g.icon);
    DrawBackground();
    DrawBrand();
    const bool failed = g_load.failed;

    // The card, and a light running round it while the game loads (red and still if it failed).
    DrawCard(static_cast<const GameEntry&>(g), kLoadX, kLoadY, kLoadingCard, false);
    DrawOrbit(kLoadX - 16, kLoadY - 16, kLoadingCard + 32, kLoadingCard + 32, 36, 3, now / 2.2,
              failed ? kBad : kWhite, failed);

    char title[256];
    CopyText(title, sizeof(title), g.title);
    Ellipsize(kTitleFont, title, sizeof(title), kRightEdge - kM);
    int y = kLoadY + kLoadingCard + 52;
    DrawText(kTitleFont, (kWidth - TextWidth(kTitleFont, title)) / 2, y, title, kWhite);
    y += kTitleFontHeight + 18;

    const int stage = g_load.stage.load();
    const unsigned done = g_load.cache_done.load(), total = g_load.cache_total.load();
    const unsigned long long built = ps4_pipelines_built.load() - g_load.shaders_at_start.load();
    const auto centred = [&](const Font& f, const char* text, uint32_t color) {
        DrawText(f, (kWidth - TextWidth(f, text)) / 2, y, text, color);
        y += f.height + 4;
    };
    char line[480], second[480] = "";
    if (failed) {
        centred(kBold, N_("The game stopped responding"), kBad);
        for (const char* p = g_load.failed_detail; p && *p;) { // the detail, a line per '\n'
            const char* end = std::strchr(p, '\n');
            char text[600];
            CopyText(text, std::min(sizeof(text), size_t((end ? end : p + std::strlen(p)) - p) + 1), p);
            centred(kRegular, text, kText);
            p = end ? end + 1 : nullptr;
        }
        const HintItem hints[] = {{int(Button::Circle), nullptr, N_("Back to the launcher")}};
        DrawHints(hints, 1);
        return;
    }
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
    centred(kBold, line, kText);

    // Progress: a real fill while the cache loads; otherwise a short light sweeping to and fro
    // (how long a game takes to boot isn't known).
    constexpr int kBarW = 520;
    const int bx = (kWidth - kBarW) / 2, by = y + 14;
    RoundRect(bx, by, kBarW, 4, 2, kWhite, 46);
    if (stage == 1 && total > 0) {
        const int fill = std::max(4, int(int64_t(kBarW) * std::min(done, total) / total));
        RoundRect(bx, by, fill, 4, 2, kWhite);
    } else {
        const double ph = std::fmod(now / 1.5, 2.0);
        const float u = Ease(float(ph < 1 ? ph : 2 - ph));
        constexpr int kSeg = 140;
        RoundRect(bx + int(u * float(kBarW - kSeg)), by, kSeg, 4, 2, kWhite);
    }
    y = by + 34;
    if (second[0])
        centred(kRegular, second, kDim);

    // A tip at the bottom, changing every 7 seconds, fading between them.
    const double tip_time = (now - g_load.shown) / 7.0;
    const int tip = int(tip_time) % int(sizeof(kLoadingTips) / sizeof(kLoadingTips[0]));
    const double phase = tip_time - std::floor(tip_time);
    const float fade = float(std::min({1.0, tip_time < 1 ? 1.0 : phase * 14.0, (1.0 - phase) * 14.0}));
    const char* text = kLoadingTips[tip];
    DrawText(kRegular, (kWidth - TextWidth(kRegular, text)) / 2, kHintY, text, kDim, kWidth, uint32_t(256 * fade));
}

// In-game Home menu (yuzu_cmd): a panel over a darkened copy of the game's last frame.
uint32_t* g_pause_bg = nullptr;

// Home menu animation: the panel rises in when opened, the highlight glides between items.
struct PauseAnim {
    double opened = -1, last = 0;
    float highlight = -1, target = 0;
} g_pause_anim;

bool PauseAnimating() {
    const double now = Elapsed();
    return now - g_pause_anim.opened < 0.25 || g_pause_anim.highlight < 0 ||
           std::fabs(g_pause_anim.highlight - g_pause_anim.target) > 0.01f;
}

// A filled triangle (scanlines; for icons).
void FillTriangle(int x0, int y0, int x1, int y1, int x2, int y2, uint32_t color) {
    const int top = std::min({y0, y1, y2}), bottom = std::max({y0, y1, y2});
    for (int y = top; y <= bottom; y++) {
        float lo = 1e9f, hi = -1e9f;
        const int px[3] = {x0, x1, x2}, py[3] = {y0, y1, y2};
        for (int i = 0; i < 3; i++) {
            const int a = i, b = (i + 1) % 3;
            if ((py[a] <= y && py[b] >= y) || (py[b] <= y && py[a] >= y)) {
                const float t = py[a] == py[b] ? 0.0f : float(y - py[a]) / float(py[b] - py[a]);
                const float x = float(px[a]) + t * float(px[b] - px[a]);
                lo = std::min(lo, x), hi = std::max(hi, x);
            }
        }
        if (hi >= lo)
            FillRect(int(lo), y, int(hi - lo) + 1, 1, color);
    }
}

// The Home menu's item icons, by the item's first word; bg is the row's colour (for cut-outs).
void DrawItemIcon(const char* item, int cx, int cy, uint32_t c, uint32_t bg) {
    if (strncmp(item, "Resume", 6) == 0) {
        FillTriangle(cx - 8, cy - 12, cx - 8, cy + 12, cx + 12, cy, c);
    } else if (strncmp(item, "Restart", 7) == 0) {
        // A circular arrow: a ring open at the top right, with an arrowhead on its end.
        for (int y = -14; y <= 14; y++)
            for (int x = -14; x <= 14; x++) {
                const int d2 = x * x + y * y;
                if (d2 > 13 * 13 || d2 < 9 * 9 || (x > 0 && y < 0 && x < -y * 2) || cx + x < 0 ||
                    cx + x >= kWidth || cy + y < 0 || cy + y >= kHeight) // (the panel slides in from off screen)
                    continue;
                g_frame[size_t(cy + y) * kWidth + size_t(cx + x)] = c;
            }
        FillTriangle(cx - 2, cy - 17, cx - 2, cy - 5, cx + 8, cy - 11, c);
    } else if (strncmp(item, "Quit", 4) == 0) {
        FillTriangle(cx - 14, cy - 1, cx + 14, cy - 1, cx, cy - 14, c); // a house
        FillRect(cx - 10, cy - 1, 20, 14, c);
        FillRect(cx - 3, cy + 5, 6, 8, bg);
    } else {
        FillRect(cx - 12, cy + 2, 6, 10, c); // bars: the performance overlay
        FillRect(cx - 3, cy - 6, 6, 18, c);
        FillRect(cx + 6, cy - 12, 6, 24, c);
    }
}

void DrawPause(const Ps4HomeMenu& m) {
    if (UiNew()) // (agent J)
        return NuDrawPause(m);
    if (g_pause_bg)
        memcpy(g_frame, g_pause_bg, kFrameBytes);
    else
        DrawBackground();
    const double now = Elapsed();
    const float dt = float(std::min(now - g_pause_anim.last, 0.1));
    g_pause_anim.last = now;
    const float open = Ease(float((now - g_pause_anim.opened) / 0.25));
    if (g_pause_anim.highlight < 0)
        g_pause_anim.highlight = float(m.selected);
    g_pause_anim.target = float(m.selected);
    ApproachUnit(g_pause_anim.highlight, float(m.selected), 1.0f - std::exp(-dt * 18.0f));

    // A panel sliding in from the left over the game's (darkened) picture.
    // (Drawn in place, then shifted left while it opens: the drawing helpers needn't clip at x < 0.)
    constexpr int kW = 720, kEdge = 24;
    constexpr uint32_t kPanel = Rgb(8, 8, 8);
    constexpr int x = 0;
    FillRect(0, 0, kW, kHeight, kPanel);
    for (int i = 0; i < kEdge; i++) // a soft edge on its right
        FillBlend(kW + i, 0, 1, kHeight, kPanel, uint32_t(120 * (1 - i / float(kEdge))));
    const int px = x + 70;

    // The game: its card, title, how it runs and for how long.
    GameEntry g{};
    CopyText(g.title, sizeof(g.title), m.title ? m.title : N_("Paused"));
    g.icon = g_loading_icon;
    g.accent = g.icon ? AverageColor(g.icon) : TileColor(g.title);
    DrawText(kBold, px, 70, "HOME", kFaint);
    DrawCard(static_cast<const GameEntry&>(g), px, 134, 170, false);
    DrawText(kTitleFont, px, 134 + 170 + 26, g.title, kWhite, x + kW - 40);
    int sy = 134 + 170 + 26 + kTitleFontHeight + 6;
    if (m.stats && m.stats[0]) {
        DrawText(px, sy, m.stats, kText, x + kW - 40);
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
        DrawText(px, sy, line, kDim, x + kW - 40);
    }

    // The items, with icons; the highlight glides between them.
    const int list_y = 560, row_h = 76;
    const float hl = g_pause_anim.highlight;
    const int hy = list_y + int(hl * float(row_h));
    RoundRect(px - 16, hy - 2, kW - 108, row_h - 8 + 4, 18, kWhite);
    for (int i = 0; i < m.count; i++) {
        const int ry = list_y + i * row_h;
        const float cover = std::clamp(1.0f - std::fabs(hl - float(i)), 0.0f, 1.0f);
        const uint32_t c = Mix(kText, kInk, cover);
        DrawItemIcon(m.items[i], px + 16, ry + (row_h - 8) / 2, Mix(kDim, kInk, cover), Mix(kPanel, kWhite, cover));
        DrawText(kBold, px + 56, ry + (row_h - 8 - kBoldFontHeight) / 2, m.items[i], c, x + kW - 40);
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
            for (int col = kW + kEdge - shift; col < kW + kEdge; col++) // the game, uncovered
                line[col] = g_pause_bg ? g_pause_bg[size_t(row) * kWidth + col] : kPanel;
        }
}

// Everything shown while no game picture is: benchmark runs and their results, installing
// updates and DLC, reading game info, programs run without graphics, errors. What it is comes from
// the current stage text (ps4_status_set_stage); the right card shows a watched file (benchmark
// results, test.nro's output) when there is one, the activity card the latest trace lines.
struct StatusView {
    char title[256] = "";
    char detail[kLineLen] = "";
    float progress = -1;  // 0..1, or -1: none
    bool error = false, finished = false;
};

// "a/b" or "a of b" in the text as a fraction (the first one found); -1 if none.
float ParseFraction(const char* text, int* a_out = nullptr, int* b_out = nullptr) {
    for (const char* p = text; *p; p++) {
        if (*p < '0' || *p > '9' || (p > text && p[-1] >= '0' && p[-1] <= '9'))
            continue;
        char* end = nullptr;
        const long a = strtol(p, &end, 10);
        const char* q = end;
        if (*q == '/')
            q++;
        else if (strncmp(q, " of ", 4) == 0)
            q += 4;
        else
            continue;
        if (*q < '0' || *q > '9')
            continue;
        const long b = strtol(q, nullptr, 10);
        if (b <= 0 || a < 0 || a > b)
            continue;
        if (a_out)
            *a_out = int(a);
        if (b_out)
            *b_out = int(b);
        return float(a) / float(b);
    }
    return -1;
}

StatusView ReadStatus(const char* stage) {
    StatusView v;
    const auto starts = [&](const char* prefix) { return strncmp(stage, prefix, strlen(prefix)) == 0; };
    const auto after = [&](const char* marker) {
        const char* p = strstr(stage, marker);
        return p ? p + strlen(marker) : stage;
    };
    if (g_crashed) {
        CopyText(v.title, sizeof(v.title), N_("Something went wrong"));
        CopyText(v.detail, sizeof(v.detail),
                 N_("The emulator crashed - crash.log is in /data/switch-emu/logs. Back to the launcher in a few seconds..."));
        v.error = true;
    } else if (starts("Benchmark suite finished")) {
        CopyText(v.title, sizeof(v.title), N_("Benchmarks finished"));
        CopyText(v.detail, sizeof(v.detail), N_("Real seconds per test - lower is faster."));
        v.progress = 1, v.finished = true;
    } else if (starts("Benchmark suite")) {
        CopyText(v.title, sizeof(v.title), N_("Running benchmarks"));
        int run = 0, runs = 0;
        if (ParseFraction(stage, &run, &runs) >= 0) {
            v.progress = float(run - 1) / float(runs);
            snprintf(v.detail, sizeof(v.detail), "%s%s%s", TrF("Run {} of {}", run, runs).c_str(),
                     strchr(stage, ':') ? ":" : "", strchr(stage, ':') ? after(":") : "");
            if (strstr(stage, "press any button"))
                snprintf(v.detail, sizeof(v.detail), "%s", TrF("Run {} of {} next - press any button to stop the benchmarks", run, runs).c_str());
        } else {
            const char* rest = after("suite");
            while (*rest == ':' || *rest == ' ')
                rest++;
            CopyText(v.detail, sizeof(v.detail), rest);
        }
    } else if (starts("Installing")) {
        CopyText(v.title, sizeof(v.title), N_("Installing updates and DLC"));
        int file = 0, files = 0;
        const char* percent = strrchr(stage, ':');
        if (ParseFraction(stage, &file, &files) >= 0) {
            const float done = percent ? float(atoi(percent + 1)) / 100.0f : 0.0f;
            v.progress = (float(file - 1) + done) / float(files);
            char name[kLineLen];
            CopyText(name, sizeof(name), stage + strlen("Installing "));
            if (char* paren = strstr(name, " (")) // "<file> (i/n): p%"
                *paren = 0;
            snprintf(v.detail, sizeof(v.detail), "%s%s%s", TrF("{} - file {} of {}", name, file, files).c_str(),
                     percent ? "," : "", percent ? percent + 1 : "");
        } else {
            CopyText(v.detail, sizeof(v.detail), N_("Getting ready..."));
        }
    } else if (starts("Installed") || strstr(stage, "back to the menu")) {
        CopyText(v.title, sizeof(v.title), strstr(stage, "fail") || strstr(stage, "Could not") ? "Couldn't finish" : "Done");
        CopyText(v.detail, sizeof(v.detail), stage);
        v.finished = true;
        v.error = strstr(stage, "fail") || strstr(stage, "Could not");
    } else if (starts("Reading game info")) {
        CopyText(v.title, sizeof(v.title), N_("Reading your games"));
        int game = 0, games = 0;
        v.progress = ParseFraction(stage, &game, &games);
        snprintf(v.detail, sizeof(v.detail), "%s", TrF("Names and icons: game {} of {}", game, games).c_str());
    } else if (starts("Running")) {
        CopyText(v.title, sizeof(v.title), N_("Running without graphics"));
        CopyText(v.detail, sizeof(v.detail), stage + strlen("Running "));
        if (char* paren = strstr(v.detail, " (null renderer"))
            *paren = 0;
    } else if (starts("Loading failed") || starts("Could not load")) {
        CopyText(v.title, sizeof(v.title), N_("Couldn't start the game"));
        CopyText(v.detail, sizeof(v.detail), stage);
        v.error = true;
    } else if (starts("Finished")) {
        CopyText(v.title, sizeof(v.title), N_("Finished"));
        CopyText(v.detail, sizeof(v.detail), N_("The program exited."));
        v.finished = true;
    } else {
        CopyText(v.title, sizeof(v.title), stage[0] ? stage : N_("Starting"));
    }
    return v;
}

// Eight dots around a circle, one bright, turning.
void DrawSpinner(int cx, int cy, double t) {
    const int lead = int(t * 8) % 8;
    for (int i = 0; i < 8; i++) {
        const float a = float(i) * 3.14159265f / 4;
        const int age = (lead - i + 8) % 8;
        Disc(cx + int(std::cos(a) * 14), cy + int(std::sin(a) * 14), 4, Mix(kWhite, Rgb(40, 40, 40), float(age) / 7));
    }
}

void DrawStatus(int tick) {
    if (UiNew()) // (agent J)
        return NuDrawStatus();
    (void)tick;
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
    DrawBrand();
    {
        const time_t clock_now = time(nullptr);
        if (const tm* local = localtime(&clock_now)) {
            char clock_text[16];
            snprintf(clock_text, sizeof(clock_text), "%d:%02d", local->tm_hour, local->tm_min);
            DrawText(kRegular, kWidth - 80 - TextWidth(kRegular, clock_text), 56, clock_text, kDim);
        }
    }

    PollWatchedFile(path);
    const bool side = g_watch_count > 0 || heading[0];
    const int left_w = side ? 960 : kWidth - 200;

    // Title, detail, progress.
    constexpr int kX = 100, kTitleY = 170;
    int tx = kX;
    if (!v.finished && !v.error) {
        DrawSpinner(kX + 22, kTitleY + kTitleFontHeight / 2, now);
        tx += 64;
    }
    char title[256];
    CopyText(title, sizeof(title), v.title);
    Ellipsize(kTitleFont, title, sizeof(title), kX + left_w - tx);
    DrawText(kTitleFont, tx, kTitleY, title, v.error ? kBad : kWhite);
    int y = kTitleY + kTitleFontHeight + 16;
    if (v.detail[0]) {
        char detail[kLineLen];
        CopyText(detail, sizeof(detail), v.detail);
        Ellipsize(kBold, detail, sizeof(detail), left_w);
        DrawText(kBold, kX, y, detail, kText);
        y += kBoldFontHeight + 22;
    }
    if (v.progress >= 0) {
        FillRect(kX, y + 4, left_w, 4, Rgb(48, 48, 48));
        const int fill = std::max(4, int(float(left_w) * std::clamp(v.progress, 0.0f, 1.0f)));
        FillRect(kX, y + 4, fill, 4, v.error ? kBad : kWhite);
        y += 12 + 34;
    } else {
        y += 10;
    }

    // Activity: the latest trace lines.
    const int card_y = std::max(y, 400), card_h = 900 - card_y;
    RoundOutline(kX, card_y, left_w, card_h, 24, 1, kWhite, kLineAlpha);
    DrawText(kRegular, kX + 30, card_y + 22, N_("Activity"), kFaint);
    {
        const int line_h = kStatusFontHeight + 4;
        const int top = card_y + 22 + line_h + 8, bottom = card_y + card_h - 20;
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
            DrawText(kRegular, kX + 30, top + i * line_h, lines[i], newest ? kText : kDim, kX + left_w - 30);
        }
    }

    // Results / output on the right.
    if (side) {
        const int px = kX + left_w + 60, pw = kWidth - px - 100, py = kTitleY, ph = 900 - kTitleY;
        RoundOutline(px, py, pw, ph, 24, 1, kWhite, kLineAlpha);
        DrawText(kBold, px + 30, py + 26, heading[0] ? heading : N_("Output"), kWhite, px + pw - 30);
        const int line_h = kStatusFontHeight + 6;
        int ly = py + 26 + kBoldFontHeight + 18;
        if (g_watch_count == 0)
            DrawText(kRegular, px + 30, ly, N_("Nothing yet"), kDim);
        for (int i = 0; i < g_watch_count && i < kWatchLines && ly < py + ph - line_h; i++) {
            const char* text = g_watch_lines[i];
            const bool done = strncmp(text, "done", 4) == 0, total = strncmp(text, "end ", 4) == 0;
            const bool first_line = i == 0 && strstr(text, "lower is faster");
            if (first_line)
                continue; // the detail line says it
            char shown[kLineLen];
            CopyText(shown, sizeof(shown), text);
            // "name: values" too wide for one line: the name, then the values under it.
            char* split = strstr(shown, ": ");
            if (split && TextWidth(kRegular, shown) > pw - 60) {
                *split = 0;
                Ellipsize(kBold, shown, sizeof(shown), pw - 60);
                DrawText(kBold, px + 30, ly, shown, kWhite, px + pw - 30);
                ly += kBoldFontHeight + 2;
                char values[kLineLen];
                CopyText(values, sizeof(values), split + 2);
                Ellipsize(kRegular, values, sizeof(values), pw - 60);
                DrawText(kRegular, px + 30, ly, values, done ? kGood : kText, px + pw - 30);
                ly += line_h + 8;
                continue;
            }
            Ellipsize(kRegular, shown, sizeof(shown), pw - 60);
            DrawText(kRegular, px + 30, ly, shown, done ? kGood : total ? kWhite : kText, px + pw - 30);
            ly += line_h;
        }
    }

    // Hints.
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
    DrawText(kRegular, kWidth - 100 - TextWidth(kRegular, logs), hy + 8, logs, kDim);
}

// --- splash screen ---------------------------------------------------------------------------
//
// On a fresh start: the logo scales in over the app's background with a light-bar sweep under it
// (the DualShock 4's light bar), the name rises in, then it cross-fades into the launcher. It
// holds (pulsing, "Loading your games") while the library is still being read, and is skipped
// when the app restarts into a game or back from one.

double g_splash_t0 = NAN;   // Elapsed() when it started; NaN: no splash this run
double g_splash_end = NAN;  // when the cross-fade out began
constexpr double kSplashMin = 1.9, kSplashFade = 0.45;
char g_version[32] = "";

float EaseOut(float x) {
    x = std::clamp(x, 0.0f, 1.0f);
    return 1 - (1 - x) * (1 - x) * (1 - x);
}

float EaseOutBack(float x) {
    x = std::clamp(x, 0.0f, 1.0f);
    const float c1 = 1.4f, c3 = c1 + 1;
    return 1 + c3 * (x - 1) * (x - 1) * (x - 1) + c1 * (x - 1) * (x - 1);
}

// The 256x256 logo at (cx, cy), scaled (bilinear) and faded.
void DrawLogoBig(int cx, int cy, float scale, float alpha) {
    const int size = int(kLogoBigSize * scale);
    if (size < 2 || alpha <= 0)
        return;
    const int x0 = cx - size / 2, y0 = cy - size / 2;
    const float step = float(kLogoBigSize - 1) / float(size - 1);
    for (int y = 0; y < size; y++) {
        const int fy = y0 + y;
        if (fy < 0 || fy >= kHeight)
            continue;
        const float sy = y * step;
        const int iy = std::min(int(sy), kLogoBigSize - 2);
        const float wy = sy - iy;
        for (int x = 0; x < size; x++) {
            const int fx = x0 + x;
            if (fx < 0 || fx >= kWidth)
                continue;
            const float sx = x * step;
            const int ix = std::min(int(sx), kLogoBigSize - 2);
            const float wx = sx - ix;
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
            dst = Blend(dst, px, a);
        }
    }
}

// A horizontal band of light: brightest at x_center, fading out over half_width and in height.
void LightBand(int y, int x_center, int half_width, int height, uint32_t color, float strength) {
    for (int dy = -height; dy <= height; dy++) {
        const int fy = y + dy;
        if (fy < 0 || fy >= kHeight)
            continue;
        const float vy = 1.0f - float(std::abs(dy)) / float(height + 1);
        const int x0 = std::max(0, x_center - half_width), x1 = std::min(kWidth, x_center + half_width);
        for (int fx = x0; fx < x1; fx++) {
            const float vx = 1.0f - float(std::abs(fx - x_center)) / float(half_width);
            const uint32_t a = uint32_t(255 * strength * vx * vx * vy * vy);
            if (a)
                g_frame[size_t(fy) * kWidth + size_t(fx)] = Blend(g_frame[size_t(fy) * kWidth + size_t(fx)], color, a);
        }
    }
}

// A soft radial glow (one pass over its box): alpha falls off with the square of the distance.
void Glow(int cx, int cy, int radius, uint32_t color, float strength) {
    if (strength <= 0 || radius < 2)
        return;
    const float inv = 1.0f / float(radius);
    for (int y = std::max(0, cy - radius); y < std::min(kHeight, cy + radius); y++) {
        const float dy = float(y - cy) * inv;
        for (int x = std::max(0, cx - radius); x < std::min(kWidth, cx + radius); x++) {
            const float dx = float(x - cx) * inv, d2 = dx * dx + dy * dy;
            if (d2 >= 1)
                continue;
            const float k = (1 - d2);
            const uint32_t a = uint32_t(255 * strength * k * k);
            if (a)
                g_frame[size_t(y) * kWidth + size_t(x)] = Blend(g_frame[size_t(y) * kWidth + size_t(x)], color, a);
        }
    }
}

void DrawSplash(double t, bool holding) {
    if (UiNew()) // (agent J)
        return NuDrawSplash(t, holding);
    SetBackdrop(nullptr, true); // black; the launcher's glow then fades in after it
    DrawBackground();
    // Out of black.
    const float bg = EaseOut(float(t / 0.5));
    if (bg < 1)
        FillBlend(0, 0, kWidth, kHeight, Rgb(0, 0, 0), uint32_t(255 * (1 - bg)));

    constexpr int cx = kWidth / 2, cy = 410, strip_y = 640;
    const float in = float((t - 0.1) / 0.65);
    const float pulse = holding ? 0.025f * float(std::sin(t * 3.0)) : 0.0f;

    // A soft blue glow behind the logo, and a ring going out once as it lands.
    Glow(cx, cy, 330, kWhite, 0.10f * EaseOut(in) + (holding ? 0.02f * float(std::sin(t * 3.0)) : 0.0f));
    if (t > 0.55 && t < 1.45) {
        const float k = float((t - 0.55) / 0.9);
        Ring(cx, cy, int(170 + 230 * EaseOut(k)), 2, Mix(kBackground, kWhite, 0.5f * (1 - k)));
    }

    // The light bar under the logo: a glow, a bright core, and a highlight sweeping across once.
    const float strip = EaseOut(float((t - 0.25) / 0.6));
    LightBand(strip_y, cx, int(620 * strip), 14, kWhite, 0.14f * strip);
    LightBand(strip_y, cx, int(380 * strip), 1, kWhite, 0.9f * strip);
    if (t > 0.35 && t < 1.35) {
        const float sweep = float((t - 0.35) / 1.0);
        LightBand(strip_y, int(cx - 640 + 1280 * sweep), 160, 8, kWhite, 0.9f * std::sin(sweep * 3.14159265f));
    }

    // The logo, scaling in with a slight overshoot.
    DrawLogoBig(cx, cy, (0.75f + 0.5f * EaseOutBack(in)) * (1 + pulse), EaseOut(in * 1.6f));

    // The name, rising in.
    const float name = EaseOut(float((t - 0.6) / 0.5));
    if (name > 0) {
        const int rise = int(24 * (1 - name));
        const int w = TextWidth(kTitleFont, kAppName) + 16 + TextWidth(kBold, kAppSubtitle);
        const int nx = cx - w / 2, ny = 690 + rise;
        DrawText(kTitleFont, nx, ny, kAppName, Mix(kBackground, kWhite, name));
        DrawText(kBold, nx + TextWidth(kTitleFont, kAppName) + 16, ny + 28, kAppSubtitle, Mix(kBackground, kDim, name));
        if (g_version[0]) {
            const int vw = TextWidth(kRegular, g_version);
            DrawText(kRegular, cx - vw / 2, ny + kTitleFontHeight + 20, g_version, Mix(kBackground, kDim, name));
        }
    }
    if (holding && t > kSplashMin) {
        // The library scan's own progress when it has some ("Reading game info (3 of 12)").
        const char* text = strncmp(g_stage, "Reading game info", 17) == 0 ? g_stage : "Loading your games";
        const float f = EaseOut(float((t - kSplashMin) / 0.4));
        const int tw = TextWidth(kRegular, text);
        DrawSpinner(cx - tw / 2 - 30, 960 + kStatusFontHeight / 2, t);
        DrawText(kRegular, cx - tw / 2, 960, text, Mix(kBackground, kDim, f));
    }
}

// Whether the splash (or its fade out) is drawn this frame: draws it, or blends it over the
// next screen already in g_frame. Returns true when the frame is fully the splash.
bool SplashFrame() {
    if (std::isnan(g_splash_t0))
        return false;
    const double t = Elapsed() - g_splash_t0;
    // Something else needs the screen: a game restarting, a benchmark suite, the status screen.
    const bool other = g_loading_title[0] != 0 || g_crashed || strncmp(g_stage, "Benchmark", 9) == 0 ||
                       strncmp(g_stage, "Install", 7) == 0;
    if (other) {
        g_splash_t0 = NAN;
        return false;
    }
    if (std::isnan(g_splash_end)) {
        if (t < kSplashMin || !g_launcher_on) {
            DrawSplash(t, t >= kSplashMin);
            g_animating = true;
            return true;
        }
        // Launcher ready: snapshot the splash and fade it out over the launcher.
        DrawSplash(t, false);
        SnapshotFrame();
        g_splash_end = Elapsed();
    }
    return false;
}

bool DrawPage(); // 0.7.0 (agent C): error / setup pages (error_page.inc, at the end)
bool DrawTesterReview(); // 0.7.0 (agent A): tester review / save backup screens (tester_screen.inc, at the end)
bool DrawFirstBoot(); // 0.9.0 (agent Y): the first-boot setup (firstboot.inc, at the end)

void DrawFrame(int tick) {
    g_animating = false; // whatever draws below says if it moves
    if (SplashFrame())
        return;
    if (g_launcher_on) {
        if (!DrawPage() && !DrawTesterReview() && !DrawFirstBoot())
            DrawLauncher();
        if (!std::isnan(g_splash_end)) {
            // The splash fading out over the launcher.
            const double f = (Elapsed() - g_splash_end) / kSplashFade;
            if (f >= 1) {
                g_splash_t0 = g_splash_end = NAN;
            } else {
                BlendPrev(0, uint32_t(255 * (1 - EaseOut(float(f)))));
                g_animating = true;
            }
        }
        return;
    }
    // A game is starting with graphics on: the loading screen right away (the launch zoom ends on
    // it), until the Vulkan swap chain takes over the screen.
    struct stat st;
    if (g_loading_title[0] && !g_crashed && stat("/data/switch-emu/null-renderer", &st) != 0) {
        DrawLoading("Starting...");
        return;
    }
    DrawStatus(tick);
}

// Remote testing's launcher screenshots (ps4_remote.cpp): a request waits here until the drawing
// thread has finished a frame, which it then copies scaled down (one load per frame otherwise).
std::mutex g_capture_mutex;
std::atomic<uint8_t*> g_capture_dst{nullptr}; // w x h RGB, or nullptr: no request
int g_capture_w = 0, g_capture_h = 0;
std::atomic<bool> g_capture_done{false};

void ServeCapture() {
    if (!g_capture_dst.load(std::memory_order_relaxed))
        return;
    std::lock_guard lock{g_capture_mutex};
    uint8_t* const dst = g_capture_dst.load();
    if (!dst || !g_frame)
        return;
    for (int y = 0; y < g_capture_h; y++) {
        const uint32_t* src = g_frame + size_t(y * kHeight / g_capture_h) * kWidth;
        uint8_t* out = dst + size_t(y) * g_capture_w * 3;
        for (int x = 0; x < g_capture_w; x++) {
            const uint32_t p = src[x * kWidth / g_capture_w]; // 0xAABBGGRR
            out[x * 3] = uint8_t(p), out[x * 3 + 1] = uint8_t(p >> 8), out[x * 3 + 2] = uint8_t(p >> 16);
        }
    }
    g_capture_dst = nullptr;
    g_capture_done = true;
}

// --- VideoOut ----------------------------------------------------------------------------------

void* ThreadMain(void*) {
    ps4_lang_init(); // 0.9.0 (agent Y): the language before the first text is drawn
    const int32_t handle = sceVideoOutOpen(kUserIdSystem, kBusMain, 0, nullptr);
    if (handle < 0) {
        fprintf(stderr, "[status] sceVideoOutOpen failed: %#x\n", unsigned(handle));
        g_running = false;
        g_ready = true;
        return nullptr;
    }
    off_t phys = 0;
    void* mapped = nullptr;
    const size_t size = kFrameAligned * kBuffers;
    if (sceKernelAllocateDirectMemory(0, off_t(sceKernelGetDirectMemorySize()), size, 2u << 20, kWcGarlic, &phys) != 0 ||
        sceKernelMapDirectMemory(&mapped, size, kProtCpuGpuRw, 0, phys, 2u << 20) != 0) {
        fprintf(stderr, "[status] framebuffer allocation failed\n");
        sceVideoOutClose(handle);
        g_running = false;
        g_ready = true;
        return nullptr;
    }
    void* buffers[kBuffers];
    for (int i = 0; i < kBuffers; i++)
        buffers[i] = static_cast<char*>(mapped) + kFrameAligned * i;
    BufferAttribute attr{};
    attr.format = int32_t(0x80002200); // A8B8G8R8_SRGB
    attr.tmode = 1;                    // linear
    attr.aspect = 0;                   // 16:9
    attr.width = kWidth;
    attr.height = kHeight;
    attr.pixel_pitch = kWidth;
    const int32_t set = sceVideoOutRegisterBuffers(handle, 0, buffers, kBuffers, &attr);
    sceVideoOutSetFlipRate(handle, 0);
    g_ready = true;

    g_frame = static_cast<uint32_t*>(malloc(kFrameBytes));
    int current = 0;
    for (int tick = 0; !g_stop && g_frame; tick++) {
        DrawFrame(tick);
        ServeCapture();
        while (sceVideoOutIsFlipPending(handle) > 0)
            usleep(1000);
        memcpy(buffers[current], g_frame, kFrameBytes);
        sceVideoOutSubmitFlip(handle, current, kFlipVsync, tick);
        current = (current + 1) % kBuffers;
        // A few frames a second, or at once when the launcher changed (button presses).
        if (g_animating) {
            usleep(g_slow ? 33 * 1000 : 16 * 1000); // something moves: ~60 Hz (the screensaver ~30)
            continue;
        }
        const int seen = g_dirty.load();
        for (int waited = 0; waited < 250 && g_dirty.load() == seen && !g_stop; waited += 8)
            usleep(8 * 1000);
    }

    while (sceVideoOutIsFlipPending(handle) > 0)
        usleep(1000);
    if (set >= 0)
        sceVideoOutUnregisterBuffers(handle, set);
    sceVideoOutClose(handle);
    sceKernelMunmap(mapped, size);
    sceKernelReleaseDirectMemory(phys, size);
    free(g_frame);
    g_frame = nullptr;
    return nullptr;
}

// In-game notice: the text, set from any thread (a mutex: the present thread reads it per frame,
// not the status thread's spin lock), and when it first showed (NaN: not yet - a notice posted
// while the game loads waits for its first frame).
std::mutex g_notice_mutex;
char g_notice[kLineLen] = "";
unsigned g_notice_version = 0;
double g_notice_shown = NAN;
constexpr double kNoticeTime = 3.2, kNoticeSlide = 0.25;

} // namespace

extern "C" {

void ps4_status_push(const char* line) {
    Lock();
    CopyText(g_lines[g_line_count % kLines], kLineLen, line);
    g_line_count++;
    Unlock();
}

void ps4_status_set_stage(const char* stage) {
    Lock();
    CopyText(g_stage, sizeof(g_stage), stage);
    Unlock();
}

// Shows the given file's lines on the right (re-read as it grows). Switching files starts over.
void ps4_status_watch_file(const char* path, const char* heading) {
    Lock();
    CopyText(g_watch_path, sizeof(g_watch_path), path);
    CopyText(g_watch_heading, sizeof(g_watch_heading), heading);
    g_watch_count = 0;
    g_begin_name[0] = 0;
    Unlock();
}

// Shows (count > 0) or hides (count == 0) the menu.
void ps4_status_set_menu(const char* const* lines, int count) {
    Lock();
    g_menu_count = count < kMenuLines ? count : kMenuLines;
    for (int i = 0; i < g_menu_count; i++)
        CopyText(g_menu[i], kLineLen, lines[i]);
    Unlock();
}

// Copies the watched file's lines as shown (with real-time annotations), newline separated.
int ps4_status_copy_watch(char* out, int size) {
    int used = 0;
    Lock();
    for (int i = 0; i < g_watch_count && i < kWatchLines && used + kLineLen + 2 < size; i++)
        used += snprintf(out + used, size - used, "%s\n", g_watch_lines[i]);
    Unlock();
    if (size > 0)
        out[used < size ? used : size - 1] = 0;
    return used;
}

void ps4_launcher_set_games(const Ps4LauncherGame* games, int count) {
    Lock();
    for (int i = 0; i < g_game_count; i++) { // scaled icons of the previous list
        free(g_games[i].small);
        free(g_games[i].big);
        g_games[i].small = g_games[i].big = nullptr;
        g_games[i].small_size = g_games[i].big_size = 0;
    }
    g_game_count = count < kMaxGames ? count : kMaxGames;
    for (int i = 0; i < g_game_count; i++) {
        CopyText(g_games[i].title, sizeof(g_games[i].title), games[i].title);
        CopyText(g_games[i].detail, sizeof(g_games[i].detail), games[i].detail);
        CopyText(g_games[i].played, sizeof(g_games[i].played), games[i].played);
        CopyText(g_games[i].last, sizeof(g_games[i].last), games[i].last);
        g_games[i].icon = games[i].icon;
        g_games[i].accent = games[i].icon ? AverageColor(games[i].icon) : TileColor(g_games[i].title);
    }
    Unlock();
    g_dirty++;
}

void ps4_launcher_set_settings(const Ps4LauncherSetting* settings, int count) {
    static SettingEntry fresh[kMaxSettings]; // (0.9.0: static - ~75 KB with the larger texts; the menu's thread only)
    memset(fresh, 0, sizeof(fresh));
    const int n = count < kMaxSettings ? count : kMaxSettings;
    for (int i = 0; i < n; i++) {
        CopyText(fresh[i].label, sizeof(fresh[i].label), settings[i].label);
        CopyText(fresh[i].value, sizeof(fresh[i].value), settings[i].value);
        CopyText(fresh[i].help, sizeof(fresh[i].help), settings[i].help);
        CopyText(fresh[i].group, sizeof(fresh[i].group), settings[i].group);
        fresh[i].kind = settings[i].kind;
        fresh[i].status = settings[i].status;
        fresh[i].changed = settings[i].changed;
    }
    Lock();
    // The menu sends these on every poll: only a change needs a redraw.
    const bool changed = n != g_setting_count || memcmp(fresh, g_settings, sizeof(SettingEntry) * size_t(n)) != 0;
    if (changed) {
        g_setting_count = n;
        memcpy(g_settings, fresh, sizeof(SettingEntry) * size_t(n));
    }
    Unlock();
    if (changed)
        g_dirty++;
}

void ps4_launcher_set_layout(int layout) {
    Lock();
    const bool changed = layout != g_layout;
    g_layout = layout;
    Unlock();
    if (changed)
        g_dirty++;
}

void ps4_launcher_set_settings_focus(bool rows) {
    Lock();
    const bool changed = rows != g_settings_rows;
    g_settings_rows = rows;
    Unlock();
    if (changed)
        g_dirty++;
}

void ps4_launcher_set_pads(const Ps4LauncherPad* pads, int count) {
    Ps4LauncherPad fresh[kLauncherMaxPads]{};
    const int n = std::clamp(count, 0, kLauncherMaxPads);
    for (int i = 0; i < n; i++) { // field by field: no stray padding bytes for the compare below
        const Ps4LauncherPad& p = pads[i];
        Ps4LauncherPad& f = fresh[i];
        f.player = p.player, f.connected = p.connected, f.buttons = p.buttons;
        CopyText(f.name, sizeof(f.name), p.name);
        f.lx = p.lx, f.ly = p.ly, f.rx = p.rx, f.ry = p.ry, f.l2 = p.l2, f.r2 = p.r2;
        f.touches = std::clamp(p.touches, 0, 2);
        for (int t = 0; t < 2; t++)
            f.tx[t] = t < f.touches ? p.tx[t] : 0, f.ty[t] = t < f.touches ? p.ty[t] : 0;
        f.light = p.light, f.rumble_big = p.rumble_big, f.rumble_small = p.rumble_small;
        // Sticks rest a few steps off centre and jitter: only a real move redraws.
        for (uint8_t* v : {&fresh[i].lx, &fresh[i].ly, &fresh[i].rx, &fresh[i].ry})
            if (*v > 120 && *v < 136)
                *v = 128;
        fresh[i].l2 = fresh[i].l2 < 6 ? 0 : fresh[i].l2 & ~3;
        fresh[i].r2 = fresh[i].r2 < 6 ? 0 : fresh[i].r2 & ~3;
        fresh[i].tx[0] &= ~7, fresh[i].ty[0] &= ~7, fresh[i].tx[1] &= ~7, fresh[i].ty[1] &= ~7;
    }
    Lock();
    const bool changed = n != g_pad_count || memcmp(fresh, g_pads, sizeof(Ps4LauncherPad) * size_t(n)) != 0;
    if (changed) {
        g_pad_count = n;
        memcpy(g_pads, fresh, sizeof(Ps4LauncherPad) * size_t(n));
    }
    const bool shown = g_tab == kLauncherControllers;
    Unlock();
    if (changed && shown)
        g_dirty++;
}

void ps4_launcher_screensaver(bool on) {
    if (g_saver_on.exchange(on) != on)
        g_dirty++;
}

void ps4_launcher_set_state(int tab, int game, int setting) {
    Lock();
    const bool changed = tab != g_tab || game != g_game_sel || setting != g_setting_sel;
    g_tab = tab;
    g_game_sel = game;
    g_setting_sel = setting;
    Unlock();
    if (changed)
        g_dirty++;
}

void ps4_launcher_set_info(int install_count, bool has_pad) {
    Lock();
    const bool changed = install_count != g_install_count || has_pad != g_has_pad;
    g_install_count = install_count;
    g_has_pad = has_pad;
    Unlock();
    if (changed)
        g_dirty++;
}

void ps4_launcher_set_scope(const char* game_note, bool switchable) {
    char fresh[kLineLen];
    CopyText(fresh, sizeof(fresh), game_note ? game_note : "");
    Lock();
    const bool changed = strcmp(fresh, g_scope) != 0 || switchable != g_scope_switchable;
    memcpy(g_scope, fresh, sizeof(g_scope));
    g_scope_switchable = switchable;
    Unlock();
    if (changed)
        g_dirty++;
}

void ps4_launcher_toast(const char* text) {
    Lock();
    CopyText(g_toast, sizeof(g_toast), text);
    // 0.9.0 (agent AC): a long text (the Boost Mode hint) gets 5 s instead of 3, and up to 1600 px.
    g_toast_time = strlen(Tr(g_toast)) > 50 ? 5.0 : 3.0;
    g_toast_until = Elapsed() + g_toast_time;
    Unlock();
    g_dirty++;
}

void ps4_launcher_dialog(const char* title, const char* body, const char* confirm, const char* cancel) {
    Lock();
    g_dialog.on = title != nullptr;
    CopyText(g_dialog.title, sizeof(g_dialog.title), title ? Tr(title) : "");
    body = body ? Tr(body) : nullptr; // 0.9.0 (agent Y): translated whole (its lines are drawn one by one)
    size_t n = 0; // (CopyText stops at a line break: the body keeps them)
    for (; body && body[n] && n + 1 < sizeof(g_dialog.body); n++)
        g_dialog.body[n] = body[n] == '\n' || static_cast<unsigned char>(body[n]) >= 32 ? body[n] : ' ';
    while (n > 0 && body && body[n] && (static_cast<unsigned char>(body[n]) & 0xC0) == 0x80)
        n--; // (not inside a character)
    g_dialog.body[n] = 0;
    CopyText(g_dialog.confirm, sizeof(g_dialog.confirm), confirm ? confirm : "");
    CopyText(g_dialog.cancel, sizeof(g_dialog.cancel), cancel ? cancel : "");
    Unlock();
    g_dirty++;
}

void ps4_launcher_show(bool on) {
    g_launcher_on = on;
    g_launch_t0 = -1;
    g_dirty++;
}

void ps4_launcher_launch() {
    g_launch_snapped = false;
    g_launch_t0 = Elapsed();
    g_dirty++;
    usleep(340 * 1000); // the zoom (DrawLaunch) takes 0.32 s
}

const char* ps4_launcher_loading_title() {
    return g_loading_title;
}

void ps4_launcher_set_loading(const char* title, const uint32_t* icon) {
    CopyText(g_loading_title, sizeof(g_loading_title), title);
    g_loading_icon = icon;
    g_load.stage = 0;
    g_load.cache_done = g_load.cache_total = 0;
    g_load.shown = g_load.stage_time = NAN;
}

void ps4_loading_cache(unsigned done, unsigned total) {
    if (g_load.stage.exchange(1) != 1)
        g_load.stage_time = Elapsed();
    g_load.cache_done = done;
    g_load.cache_total = total;
}

// The game stopped making progress before its first frame (yuzu_cmd): the loading screen says so
// and offers the way back to the launcher.
void ps4_loading_failed(const char* detail) {
    std::snprintf(g_load.failed_detail, sizeof(g_load.failed_detail), "%s", detail ? Tr(detail) : ""); // keeps '\n's (0.9.0: translated)
    g_load.failed = true;
}

void ps4_loading_starting_game() {
    g_load.shaders_at_start = ps4_pipelines_built.load();
    g_load.stage_time = Elapsed();
    g_load.stage = 2;
}

// Draws the loading screen into dst (1920x1080, pitch in pixels). Called from the Vulkan swap
// chain's thread while the status thread is stopped.
void ps4_status_render_loading(uint32_t* dst, int pitch, const char* progress) {
    static uint32_t* frame = nullptr;
    if (!frame)
        frame = static_cast<uint32_t*>(malloc(kFrameBytes));
    if (!frame || !dst)
        return;
    uint32_t* const saved = g_frame;
    g_frame = frame;
    DrawLoading(progress ? progress : "");
    g_frame = saved;
    for (int y = 0; y < kHeight; y++)
        memcpy(dst + size_t(y) * size_t(pitch), frame + size_t(y) * kWidth, size_t(kWidth) * 4);
}

// Home menu: keeps a darkened copy of src (the game's frame; read once - GPU memory is slow to
// read from the CPU) when capture is set, then draws the menu into dst.
void ps4_status_draw_home(uint32_t* dst, const uint32_t* src, int pitch, const Ps4HomeMenu* menu, bool capture) {
    static uint32_t* frame = nullptr;
    if (!frame)
        frame = static_cast<uint32_t*>(malloc(kFrameBytes));
    if (!g_pause_bg)
        g_pause_bg = static_cast<uint32_t*>(malloc(kFrameBytes));
    if (!frame || !dst || !menu)
        return;
    if (capture) { // the menu was just opened
        g_pause_anim.opened = Elapsed();
        g_pause_anim.last = g_pause_anim.opened;
        g_pause_anim.highlight = -1;
    }
    if (capture && src && g_pause_bg) {
        for (int y = 0; y < kHeight; y++) {
            const uint32_t* row = src + size_t(y) * size_t(pitch);
            uint32_t* out = g_pause_bg + size_t(y) * kWidth;
            memcpy(out, row, size_t(kWidth) * 4);
            for (int x = 0; x < kWidth; x++) // darken to ~62% (the game stays visible beside the panel)
                out[x] = 0xFF000000u | ((out[x] >> 1) & 0x007F7F7Fu) | ((out[x] >> 3) & 0x001F1F1Fu);
        }
    }
    uint32_t* const saved = g_frame;
    g_frame = frame;
    DrawPause(*menu);
    g_frame = saved;
    for (int y = 0; y < kHeight; y++)
        memcpy(dst + size_t(y) * size_t(pitch), frame + size_t(y) * kWidth, size_t(kWidth) * 4);
}

// True while the Home menu is still animating (the caller keeps redrawing it).
bool ps4_status_home_animating() {
    return PauseAnimating();
}

void ps4_status_notice(const char* text) {
    std::scoped_lock lk{g_notice_mutex};
    if (g_notice[0]) // one shows: a repeat (or another) waits for it to go
        return;
    CopyText(g_notice, sizeof(g_notice), text);
    g_notice_version++;
    g_notice_shown = NAN;
}

bool ps4_status_notice_active(unsigned* version, float* slide) {
    std::scoped_lock lk{g_notice_mutex};
    if (!g_notice[0])
        return false;
    const double now = Elapsed();
    if (std::isnan(g_notice_shown))
        g_notice_shown = now;
    const double age = now - g_notice_shown;
    if (age >= kNoticeTime) {
        g_notice[0] = 0;
        return false;
    }
    if (version)
        *version = g_notice_version;
    if (slide)
        *slide = EaseOut(float(std::min(age, kNoticeTime - age) / kNoticeSlide));
    return true;
}

// The notice panel: black with a hairline edge, an "i" in a ring and the text (present thread).
void ps4_status_render_notice(uint32_t* dst, int w, int h) {
    static uint32_t* frame = nullptr;
    if (!frame)
        frame = static_cast<uint32_t*>(malloc(kFrameBytes));
    if (!frame || !dst || w > kWidth || h > kHeight)
        return;
    char text[kLineLen];
    {
        std::scoped_lock lk{g_notice_mutex};
        CopyText(text, sizeof(text), g_notice);
    }
    uint32_t* const saved = g_frame;
    g_frame = frame;
    FillRect(0, 0, w, h, Rgb(10, 10, 10));
    FillBlend(0, 0, w, 1, kWhite, 70);
    FillBlend(0, h - 1, w, 1, kWhite, 70);
    FillBlend(0, 0, 1, h, kWhite, 70);
    FillBlend(w - 1, 0, 1, h, kWhite, 70);
    const int cx = 30 + 15, cy = h / 2;
    Ring(cx, cy, 15, 2, kWhite);
    FillRect(cx - 1, cy - 3, 3, 10, kWhite);
    FillRect(cx - 1, cy - 8, 3, 3, kWhite);
    Ellipsize(kBold, text, sizeof(text), w - 110);
    DrawText(kBold, cx + 32, (h - kBoldFontHeight) / 2, text, kWhite, w - 20);
    g_frame = saved;
    for (int y = 0; y < h; y++)
        memcpy(dst + size_t(y) * size_t(w), frame + size_t(y) * kWidth, size_t(w) * 4);
}

// Performance overlay: rendered into a w x h panel (top-left of a scratch frame, then copied out).
void ps4_status_render_overlay(uint32_t* dst, int w, int h, const Ps4OverlayStats* st) {
    static uint32_t* frame = nullptr;
    if (!frame)
        frame = static_cast<uint32_t*>(malloc(kFrameBytes));
    if (!frame || !dst || !st || w > kWidth || h > kHeight)
        return;
    uint32_t* const saved = g_frame;
    g_frame = frame;
    FillRect(0, 0, w, h, Rgb(10, 10, 10));
    const uint32_t fps_color = st->fps >= 55 ? Rgb(110, 220, 140) : st->fps >= 30 ? Rgb(250, 205, 90) : kBad;
    FillRect(0, 0, 6, h, fps_color);
    char line[96];
    snprintf(line, sizeof(line), "%.0f", st->fps);
    if (st->mode == kOverlayFps) {
        const int x = 22;
        const int after = DrawText(kTitleFont, x, (h - kTitleFontHeight) / 2, line, fps_color);
        DrawText(kBold, after + 10, (h - kBoldFontHeight) / 2 + 6, "FPS", kDim);
    } else {
        int y = 8;
        const int after = DrawText(kTitleFont, 22, y, line, fps_color);
        DrawText(kBold, after + 10, y + 24, "FPS", kDim);
        y += kTitleFontHeight + 2;
        const auto row = [&](const char* label, const char* value, uint32_t color) {
            DrawText(kRegular, 22, y, label, kDim);
            DrawText(kBold, w - 20 - TextWidth(kBold, value), y - 2, value, color);
            y += kStatusFontHeight + 3;
        };
        snprintf(line, sizeof(line), "%.1f ms", st->frame_ms);
        row(N_("Frame time"), line, kText);
        snprintf(line, sizeof(line), "%.1f ms", st->worst_ms);
        row(N_("Worst frame"), line, st->worst_ms > 50 ? kBad : kText);
        snprintf(line, sizeof(line), "%.0f%%", st->gpu_wait * 100);
        row(N_("Waiting for GPU"), line, st->gpu_wait > 0.3f ? Rgb(250, 205, 90) : kText);
        snprintf(line, sizeof(line), "%d", st->new_shaders);
        row(N_("New shaders"), line, kText);
        snprintf(line, sizeof(line), "%d MB", st->gpu_free_mb);
        row(N_("GPU memory free"), line, st->gpu_free_mb < 128 ? kBad : kText);
        // Frame-time graph: a bar per frame (0..50 ms), lines at 60 and 30 fps; spikes are stutters.
        const int gx = 22, gw = w - 42, gy = y + 6, gh = h - 10 - gy;
        if (gh > 20) {
            FillRect(gx, gy, gw, gh, Rgb(22, 22, 22));
            const auto ms_y = [&](float ms) { return gy + gh - int(std::min(ms, 50.0f) / 50.0f * float(gh)); };
            const int count = std::clamp(st->history_count, 0, int(std::size(st->history)));
            const int slots = int(std::size(st->history));
            for (int i = 0; i < count; i++) {
                const float ms = st->history[i];
                const int x0 = gx + (slots - count + i) * gw / slots, x1 = gx + (slots - count + i + 1) * gw / slots;
                const uint32_t c = ms <= 20 ? Rgb(110, 220, 140) : ms <= 40 ? Rgb(250, 205, 90) : kBad;
                const int top = ms_y(ms);
                FillRect(x0, top, std::max(1, x1 - x0), gy + gh - top, c);
            }
            for (const float ms : {1000.0f / 60.0f, 1000.0f / 30.0f})
                FillBlend(gx, ms_y(ms), gw, 1, kWhite, 90);
        }
    }
    g_frame = saved;
    for (int y = 0; y < h; y++)
        memcpy(dst + size_t(y) * size_t(w), frame + size_t(y) * kWidth, size_t(w) * 4);
}

void ps4_status_crashed() {
    g_crashed = true;
}

void ps4_status_start(const char* title) {
    if (g_running.exchange(true))
        return;
    Lock();
    CopyText(g_title, sizeof(g_title), title);
    Unlock();
    clock_gettime(CLOCK_MONOTONIC, &g_start);
    g_stop = false;
    // The splash on a fresh start only (not after "Quit to launcher" or a crash: those leave
    // back-to-menu behind; not on "Restart game": autostart).
    struct stat st;
    if (stat("/data/switch-emu/back-to-menu", &st) != 0 && stat("/data/switch-emu/autostart", &st) != 0) {
        g_splash_t0 = 0;
        ps4_sound_open(); // the launcher keeps it; closed before a game opens its audio
        ps4_sound_play(kSoundStartup);
    }
    // 0.7.0 (agent C): the running build's version (a dev build's own, not the installed package's).
    if (ps4_dev_version) {
        CopyText(g_version, sizeof(g_version), ps4_dev_version());
    } else if (FILE* f = fopen("/app0/version.txt", "r")) {
        char v[24] = "";
        if (fgets(v, sizeof(v), f)) {
            v[strcspn(v, "\r\n")] = 0;
            std::snprintf(g_version, sizeof(g_version), "v%s", v);
        }
        fclose(f);
    }
    UiNew(); // (agent J) which interface: read once, before the drawing thread starts
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 512 * 1024);
    g_ready = false;
    if (pthread_create(&g_thread, &attr, ThreadMain, nullptr) != 0) {
        g_running = false;
        g_ready = true;
    }
    pthread_attr_destroy(&attr);
    // Hold VideoOut before anything else (SDL) can open it.
    for (int i = 0; i < 2000 && !g_ready; i++)
        usleep(1000);
}

bool ps4_status_capture(uint8_t* rgb, int w, int h, int timeout_ms) {
    if (!g_running || !rgb || w <= 0 || h <= 0)
        return false;
    {
        std::lock_guard lock{g_capture_mutex};
        g_capture_w = w, g_capture_h = h;
        g_capture_done = false;
        g_capture_dst = rgb;
    }
    g_dirty++; // a frame now, not at the next quarter second
    for (int waited = 0; waited < timeout_ms && !g_capture_done; waited += 5)
        usleep(5000);
    std::lock_guard lock{g_capture_mutex}; // the drawing thread is done with rgb after this
    g_capture_dst = nullptr;
    return g_capture_done;
}

// Closes VideoOut so a renderer can open it.
void ps4_status_stop() {
    if (!g_running)
        return;
    g_stop = true;
    pthread_join(g_thread, nullptr);
    g_running = false;
    ps4_text_trim_when_idle(20); // 0.9.0 (agent Y): the launcher's fonts aren't needed while the game runs
}

} // extern "C"

// 0.7.0 (agent C): error screens and the setup guide (error_screen.h).
#include "error_page.inc"

// 0.7.0 (agent A): tester mode's review and the save backup/restore screens (tester_mode.h).
#include "tester_screen.inc"
#include "firstboot.inc" // 0.9.0 (agent Y)

// 0.8.2 (agent J): the New interface (Settings > Launcher > Interface).
#include "ui_new.inc"
