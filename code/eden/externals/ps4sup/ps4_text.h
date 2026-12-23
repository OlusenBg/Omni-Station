// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.9.0 (agent Y): the launcher's languages and its text beyond ASCII.
//
// Languages: every user-visible launcher string is looked up by its English text (Tr) in one text
// file per language, lang/<code>.txt:
//     # header lines ('#')
//     English text = Translation
// '\n' in either side is a line break. Missing lines (or a missing file) show the English text.
// Placeholders: {} takes the next argument, {1} {2}... a numbered one (TrF). tools/lang/check-lang.py
// checks that every file has the same keys as en.txt and the same placeholders.
// The files (and the fonts) are read from /app0/lang and /app0/fonts (the package); when the
// package has no lang/en.txt (a dev eboot started from an older package) or the folder
// /data/switch-emu/lang/override exists, from /data/switch-emu/lang/ (both, .txt and .ttf, in one folder).
// The choice is saved in /data/switch-emu/language.txt (the code); without it the PS4's system
// language is used when it is one of ours, else English.
//
// Text: plain ASCII keeps the baked fonts (status_font*.h). Anything else is shaped with HarfBuzz
// (Arabic joining, Indic conjuncts, right-to-left runs) and drawn from TrueType fonts (fonts/*.ttf,
// subsets of Nunito and Noto, OFL) with stb_truetype; glyphs are cached.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct Ps4Language {
    const char* code;    // file name: lang/<code>.txt
    const char* native;  // the name in its own language (the picker shows this)
    const char* english; // the name in English
    bool rtl;            // written right to left
};

// All languages the launcher knows (index 0 is English); only those with a file are offered.
int ps4_lang_count();
const Ps4Language& ps4_lang_info(int index);
bool ps4_lang_available(int index); // its file exists (English: always)
// Reads the saved choice or the PS4's language and loads that file. Call once, early (before
// threads draw); later calls do nothing.
void ps4_lang_init();
int ps4_lang_current();
// Loads another language (the old table stays valid for threads still using it); save: remember it.
bool ps4_lang_select(int index, bool save);
// The language the PS4 is set to, if it is one of ours (else -1).
int ps4_lang_system();
// The translation of an English string, or the string itself. Never null; stays valid.
const char* ps4_tr(const char* english);
// Where the language files were found ("/app0/lang/" or "/data/switch-emu/lang/"), for the log.
const char* ps4_lang_dir();

// {} / {1} {2}... replaced by args (after translating the template).
std::string ps4_format(const char* text, const std::vector<std::string>& args);

inline const char* Tr(const char* english) {
    return ps4_tr(english);
}
namespace ps4_text_detail {
inline std::string Arg(const char* s) { return s ? s : ""; }
inline std::string Arg(const std::string& s) { return s; }
inline std::string Arg(int v) { return std::to_string(v); }
inline std::string Arg(unsigned v) { return std::to_string(v); }
inline std::string Arg(long v) { return std::to_string(v); }
inline std::string Arg(unsigned long v) { return std::to_string(v); }
inline std::string Arg(long long v) { return std::to_string(v); }
inline std::string Arg(unsigned long long v) { return std::to_string(v); }
} // namespace ps4_text_detail
// Translated and formatted: TrF("{} games", n).
template <class... A>
std::string TrF(const char* english, const A&... args) {
    return ps4_format(ps4_tr(english), {ps4_text_detail::Arg(args)...});
}

// --- drawing (status_screen.cpp) ---------------------------------------------------------------
// Styles match the baked fonts: 0 regular (Nunito 26 px), 1 bold (Nunito ExtraBold 30 px),
// 2 title (ExtraBold 54 px). Positions are relative to the line's top-left (the baked fonts' cell).
enum Ps4TextStyle { kTextRegular = 0, kTextBold = 1, kTextTitle = 2, kTextStyles = 3 };
bool ps4_text_needed(const char* utf8); // any byte above ASCII
// The drawn width of a line in pixels.
int ps4_text_width(int style, const char* utf8);
// Draws a line: blit is called for each glyph, left to right, with its pen x (where the glyph's
// advance starts, for clipping), the bitmap's top-left and an 8-bit coverage bitmap (w*h). Returns
// the width. Thread-safe (one lock; the bitmaps stay valid during the call).
typedef void (*Ps4TextBlit)(void* ctx, int pen_x, int advance, int x, int y, int w, int h, const uint8_t* alpha);
int ps4_text_draw(int style, const char* utf8, Ps4TextBlit blit, void* ctx);
// UTF-8 helpers for wrapping and trimming: the length of the character at s (1 for bad bytes),
// and whether a line may break before the character at s (after a space, or around CJK).
int ps4_utf8_len(const char* s);
bool ps4_text_break_before(const char* s);
// UTF-8 -> UTF-16 (for the PS4 keyboard's texts; characters outside the BMP become '?').
std::u16string ps4_utf16(const char* utf8);
// Frees the fonts and the glyph and line caches (loaded again when text is next drawn).
void ps4_text_trim();
// Once a game runs: a helper thread frees the fonts and caches when no text was drawn for this many
// seconds (the loading screen and the Home menu load them again when they need them).
void ps4_text_trim_when_idle(int seconds);
// Memory in use (fonts + caches), for the log.
size_t ps4_text_memory();

// Marks an English string for tools/lang/extract-keys.py without translating it here: the drawing
// code translates every line it draws (status_screen.cpp's DrawText / DrawWrapped / Ellipsize), so
// labels, values and help passed to the launcher only need marking.
#define N_(s) s
