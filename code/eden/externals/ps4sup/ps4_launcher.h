// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The start screen ("launcher"): Games, Controllers and Settings tabs, drawn by status_screen.cpp
// and driven by ps4_menu.cpp. The menu owns the data it passes in (icons stay valid while shown).

#pragma once

#include <cstdint>

constexpr int kLauncherIconSize = 256; // icons: kLauncherIconSize^2 pixels, framebuffer byte order (RGBA)
constexpr int kLauncherColumns = 7;     // games grid: Up/Down move by a row

struct Ps4LauncherGame {
    const char* title;
    const char* detail;   // the file: kind, format, size ("NSP  -  203 MB")
    const uint32_t* icon; // nullptr: a coloured tile with the title's initials
    const char* played = nullptr; // play time ("12 h 31 min"), or nullptr / "": not played yet
    const char* last = nullptr;   // when last played ("Yesterday"), or nullptr / ""
};

// How a settings row's value is shown.
enum Ps4SettingKind { kSettingText = 0, kSettingToggle = 1, kSettingChoice = 2, kSettingAction = 3 };

// Settings rows come grouped: `group` is the category (left column); rows of one category are
// consecutive. The right pane shows the selected category's rows.
struct Ps4LauncherSetting {
    const char* label;
    const char* value;
    const char* help;            // shown under the rows for the selected row
    const char* group = nullptr; // its category
    int kind = kSettingText;     // toggle: value "On"/"Off"; choice: Left/Right cycle it
    bool changed = false;        // a game's own settings: differs from the all-games value
    int status = 0;              // text rows: 1 good (a white dot), -1 missing (a red dot)
};

struct Ps4HomeMenu {
    const char* title;  // the game's
    const char* stats;  // e.g. the frame rate
    const char* const* items;
    int count;
    int selected;
    int play_seconds;  // this session, for "Playing for 12:34"
    int total_seconds; // every session (titles/<file>.play), 0: unknown
};

// In-game performance overlay (vk_present_manager.cpp copies it into each frame).
enum Ps4OverlayMode { kOverlayOff = 0, kOverlayFps = 1, kOverlayDetailed = 2 };
enum Ps4OverlayCorner { kOverlayTopLeft = 0, kOverlayTopRight = 1, kOverlayBottomLeft = 2, kOverlayBottomRight = 3 };
struct Ps4OverlayStats {
    int mode;
    float fps;         // presented frames per second (last half second)
    float frame_ms;    // average time between frames
    float worst_ms;    // longest gap in the window
    float gpu_wait;    // share of time waiting for the GPU, 0..1
    int new_shaders;   // pipelines built in game so far
    int gpu_free_mb;   // largest free block of direct memory
    float history[120]; // the latest gaps between frames (ms), oldest first: the frame-time graph
    int history_count;
};
constexpr int kOverlayFpsW = 190, kOverlayFpsH = 70, kOverlayDetailW = 430, kOverlayDetailH = 372;
constexpr int kNoticeW = 720, kNoticeH = 76; // the in-game notice panel

enum Ps4LauncherTab { kLauncherGames = 0, kLauncherControllers = 1, kLauncherSettings = 2, kLauncherTabCount = 3 };

// Games tab: a grid, or a shelf (one row, the selected game large with its details below).
enum Ps4LauncherLayout { kLayoutGrid = 0, kLayoutShelf = 1, kLayoutCount = 2 };

// Controllers tab: one entry per signed-in user's DualShock 4, in the order the emulator gives
// them players (pad k = Player k + 1, see yuzu.cpp's local multiplayer).
constexpr int kLauncherMaxPads = 4;
struct Ps4LauncherPad {
    int player;              // 1..4
    char name[32];           // the PS4 user's name
    bool connected;          // the pad answers (else: signed in, controller off)
    uint32_t buttons;        // OrbisPadButton bits
    uint8_t lx, ly, rx, ry;  // sticks, 0..255 (128: centre; up is 0)
    uint8_t l2, r2;          // triggers, 0..255
    int touches;             // fingers on the touchpad, 0..2
    uint16_t tx[2], ty[2];   // their positions (0..1919, 0..942)
    uint32_t light;          // the light bar colour as 0xRRGGBB
    uint8_t rumble_big, rumble_small; // the motors' strength now
};

extern "C" {
void ps4_launcher_set_games(const Ps4LauncherGame* games, int count);
void ps4_launcher_set_settings(const Ps4LauncherSetting* settings, int count);
// The tab, the selected game and settings row, and on the settings tab whether the rows (true)
// or the category list (false) have the focus.
void ps4_launcher_set_state(int tab, int game, int setting);
void ps4_launcher_set_settings_focus(bool rows);
// The games tab's layout (Ps4LauncherLayout).
void ps4_launcher_set_layout(int layout);
// 0.8.2 (agent J): the interface, New (1) or Old (0) - Settings > Launcher > Interface. Applies at
// once. Before the first call the drawing reads launcher.txt's "ui" itself (the splash, a game's
// loading screen and Home menu); /data/switch-emu/new-ui-off forces Old.
void ps4_launcher_set_ui(int on);
// The button hints' install count, and whether a controller is connected (else a warning).
void ps4_launcher_set_info(int install_count, bool has_pad);
// The Controllers tab: the pads as read now (only a change redraws).
void ps4_launcher_set_pads(const Ps4LauncherPad* pads, int count);
// The screensaver: a slow slideshow of the games' pictures (on until set off).
void ps4_launcher_screensaver(bool on);
void ps4_launcher_show(bool on);
// The chosen game's card zooms into the loading screen (blocks for the animation, ~1/3 s).
void ps4_launcher_launch();
// A short message shown at the top for a few seconds (e.g. "Backup complete").
void ps4_launcher_toast(const char* text);
// A message box over the launcher (agent B, 0.7.0: the updater's questions), until called again
// with title nullptr. body: '\n' starts a new line; confirm / cancel: the Cross / Circle hints
// (nullptr: not shown). The caller reads the buttons; this only draws.
void ps4_launcher_dialog(const char* title, const char* body, const char* confirm, const char* cancel);
// Settings scope: the selected game's title when its own settings are shown (nullptr: all
// games), and whether Square switches (there are games).
void ps4_launcher_set_scope(const char* game_title, bool switchable);
// The game being started, for the loading screen (icon may be nullptr; must stay valid).
void ps4_launcher_set_loading(const char* title, const uint32_t* icon);
// Loading screen stages: shaders loaded from the cache so far, then the game starting (until its
// first frame - the swap chain redraws the screen meanwhile, see vk_swapchain.cpp).
void ps4_loading_cache(unsigned done, unsigned total);
void ps4_loading_starting_game();
// The game stopped responding before its first frame: the loading screen shows it (detail: why).
void ps4_loading_failed(const char* detail);
// In-game notice ("This feature isn't available on PS4"): a small panel at the top of the game's
// picture for ~3 s from its first frame on screen. Any thread; repeats while one shows are ignored.
void ps4_status_notice(const char* text);
// The swap chain's present thread: whether a notice shows (version: changes with its text;
// slide: 0..1, how far it has come down), and drawing it into a kNoticeW x kNoticeH panel.
bool ps4_status_notice_active(unsigned* version, float* slide);
void ps4_status_render_notice(uint32_t* dst, int w, int h);
// In-game Home menu into a swap image (see vk_swapchain.cpp's overlay); capture: take src as the
// new background.
void ps4_status_draw_home(uint32_t* dst, const uint32_t* src, int pitch, const Ps4HomeMenu* menu, bool capture);
// True while the Home menu animates (opening, the highlight moving): keep redrawing it.
bool ps4_status_home_animating();
// Draws the overlay panel (kOverlayFpsW x kOverlayFpsH or the detailed size) into dst.
void ps4_status_render_overlay(uint32_t* dst, int w, int h, const Ps4OverlayStats* stats);
// The title of the game being played (for the Home menu).
const char* ps4_launcher_loading_title();

// The app's sounds (ps4_sounds.cpp). Open the port while menus show; close it (waits for the
// sounds playing to end) before a game starts its own audio.
enum Ps4Sound {
    kSoundMove = 1, kSoundConfirm, kSoundBack, kSoundToggle, kSoundStartup, kSoundLaunch,
    kSoundMenuOpen, kSoundMenuClose, kSoundError,
};
void ps4_sound_open();
void ps4_sound_play(int sound);
void ps4_sound_close();
}
