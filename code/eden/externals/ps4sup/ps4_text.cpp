// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.9.0 (agent Y): the launcher's languages and its text beyond ASCII - see ps4_text.h.
//
// tools/ui-preview and tools/menu-test include this file (the PS4 call is weak there).

#include "ps4_text.h"

#include <atomic>
#include <chrono>
#include <thread>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <sys/stat.h>

#include <hb.h>
#include <hb-ot.h>

#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

extern "C" {
#ifdef __OPENORBIS__
int32_t sceSystemServiceParamGetInt(int32_t param_id, int32_t* value); // SceSystemService, a normal import
#else
__attribute__((weak)) int32_t sceSystemServiceParamGetInt(int32_t param_id, int32_t* value); // host tools
#endif
__attribute__((weak)) void ps4_boot_trace(const char* stage);
}

namespace ps4text {

void TxTrace(const std::string& line) {
    if (ps4_boot_trace)
        ps4_boot_trace(("language: " + line).c_str());
}

bool TxExists(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0;
}

bool TxReadAll(const std::string& path, std::vector<uint8_t>& out) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f)
        return false;
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > (64l << 20)) {
        fclose(f);
        return false;
    }
    out.resize(size_t(n));
    const bool ok = fread(out.data(), 1, out.size(), f) == out.size();
    fclose(f);
    return ok;
}

// --- languages ---------------------------------------------------------------------------------

constexpr Ps4Language kTxLanguages[] = {
    {"en", "English", "English", false},
    {"zh", "简体中文", "Chinese (Simplified)", false},
    {"hi", "हिन्दी", "Hindi", false},
    {"es", "Español", "Spanish", false},
    {"ar", "العربية", "Arabic", true},
    {"fr", "Français", "French", false},
    {"it", "Italiano", "Italian", false}, // 0.9.0 (agent Z)
    {"bn", "বাংলা", "Bengali", false},
    {"pt", "Português", "Portuguese", false},
    {"ru", "Русский", "Russian", false},
    {"id", "Bahasa Indonesia", "Indonesian", false},
    {"ur", "اردو", "Urdu", true},
    {"de", "Deutsch", "German", false},
    {"ja", "日本語", "Japanese", false},
    {"tr", "Türkçe", "Turkish", false},
    {"ko", "한국어", "Korean", false},
};
constexpr int kTxLanguageCount = int(sizeof(kTxLanguages) / sizeof(kTxLanguages[0]));
constexpr const char* kTxSavedFile = "/data/switch-emu/language.txt";
constexpr const char* kTxDataDir = "/data/switch-emu/lang/";
constexpr const char* kTxAppLangDir = "/app0/lang/";
constexpr const char* kTxAppFontDir = "/app0/fonts/";

// PS4 system language (SCE_SYSTEM_SERVICE_PARAM_ID_LANG) -> our code.
const char* TxSystemCode(int id) {
    switch (id) {
    case 0: return "ja";
    case 1: case 18: return "en";
    case 2: case 22: return "fr";
    case 3: case 20: return "es";
    case 4: return "de";
    case 5: return "it";
    case 7: case 17: return "pt";
    case 8: return "ru";
    case 9: return "ko";
    case 11: return "zh"; // Simplified (10 is Traditional: not ours)
    case 19: return "tr";
    case 21: return "ar";
    case 29: return "id";
    default: return nullptr;
    }
}

// One loaded language: entries hashed by their English text.
struct TxTable {
    std::vector<std::string> keys, values;
    std::vector<int32_t> slots; // open addressing, -1 empty
    const char* Find(const char* key) const {
        if (slots.empty())
            return nullptr;
        uint32_t h = 2166136261u;
        for (const char* p = key; *p; p++)
            h = (h ^ uint8_t(*p)) * 16777619u;
        const size_t mask = slots.size() - 1;
        for (size_t i = h & mask;; i = (i + 1) & mask) {
            const int32_t s = slots[i];
            if (s < 0)
                return nullptr;
            if (keys[size_t(s)] == key)
                return values[size_t(s)].c_str();
        }
    }
    void Build() {
        size_t n = 16;
        while (n < keys.size() * 2)
            n <<= 1;
        slots.assign(n, -1);
        for (size_t k = 0; k < keys.size(); k++) {
            uint32_t h = 2166136261u;
            for (char c : keys[k])
                h = (h ^ uint8_t(c)) * 16777619u;
            for (size_t i = h & (n - 1);; i = (i + 1) & (n - 1))
                if (slots[i] < 0) {
                    slots[i] = int32_t(k);
                    break;
                }
        }
    }
};

std::atomic<const TxTable*> tx_table{nullptr};
std::atomic<int> tx_current{0};
std::once_flag tx_init_once;
std::string tx_lang_dir;  // where the .txt files are
std::string tx_font_dir;  // where the .ttf files are
std::mutex tx_lang_mutex;

std::string TxUnescape(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            const char n = s[++i];
            out += n == 'n' ? '\n' : n == 't' ? '\t' : n;
        } else {
            out += s[i];
        }
    }
    return out;
}

void TxTrim(std::string& s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\r' || s.back() == '\t'))
        s.pop_back();
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t'))
        a++;
    s.erase(0, a);
}

void TxFindDirs() {
    const bool override_data = TxExists(std::string(kTxDataDir) + "override");
    if (!override_data && TxExists(std::string(kTxAppLangDir) + "en.txt")) {
        tx_lang_dir = kTxAppLangDir;
        tx_font_dir = kTxAppFontDir;
    } else if (TxExists(std::string(kTxDataDir) + "en.txt")) {
        tx_lang_dir = kTxDataDir;
        tx_font_dir = kTxDataDir;
    } else {
        tx_lang_dir = kTxAppLangDir;
        tx_font_dir = kTxAppFontDir;
    }
#ifdef PS4_TEXT_HOST_DIRS // tools/ui-preview: the source tree's assets
    tx_lang_dir = PS4_TEXT_HOST_DIRS "/lang/";
    tx_font_dir = PS4_TEXT_HOST_DIRS "/fonts/";
#endif
}

const TxTable* TxLoad(int index) {
    if (index <= 0 || index >= kTxLanguageCount)
        return nullptr;
    std::vector<uint8_t> data;
    const std::string path = tx_lang_dir + kTxLanguages[index].code + ".txt";
    if (!TxReadAll(path, data)) {
        TxTrace("couldn't read " + path);
        return nullptr;
    }
    auto* t = new TxTable;
    std::string text(data.begin(), data.end());
    size_t pos = 0;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos)
            end = text.size();
        std::string line = text.substr(pos, end - pos);
        pos = end + 1;
        if (line.size() >= 3 && uint8_t(line[0]) == 0xEF && uint8_t(line[1]) == 0xBB && uint8_t(line[2]) == 0xBF)
            line.erase(0, 3);
        if (line.empty() || line[0] == '#')
            continue;
        const size_t eq = line.find(" = ");
        if (eq == std::string::npos)
            continue;
        std::string key = line.substr(0, eq), value = line.substr(eq + 3);
        TxTrim(key);
        TxTrim(value);
        if (key.empty() || value.empty())
            continue;
        t->keys.push_back(TxUnescape(key));
        t->values.push_back(TxUnescape(value));
    }
    t->Build();
    TxTrace(std::string(kTxLanguages[index].code) + ": " + std::to_string(t->keys.size()) + " lines from " + path);
    return t;
}

int TxIndexOf(const char* code) {
    for (int i = 0; i < kTxLanguageCount; i++)
        if (code && strcmp(kTxLanguages[i].code, code) == 0)
            return i;
    return -1;
}

} // namespace ps4text

using namespace ps4text;

int ps4_lang_count() {
    return kTxLanguageCount;
}

const Ps4Language& ps4_lang_info(int index) {
    return kTxLanguages[(index >= 0 && index < kTxLanguageCount) ? index : 0];
}

bool ps4_lang_available(int index) {
    if (index == 0)
        return true;
    if (index < 0 || index >= kTxLanguageCount)
        return false;
    if (tx_lang_dir.empty())
        TxFindDirs();
    return TxExists(tx_lang_dir + kTxLanguages[index].code + ".txt");
}

int ps4_lang_system() {
    int32_t id = -1;
    if (!&sceSystemServiceParamGetInt || sceSystemServiceParamGetInt(1 /* LANG */, &id) != 0)
        return -1;
    const int index = TxIndexOf(TxSystemCode(id));
    return index >= 0 && ps4_lang_available(index) ? index : -1;
}

void ps4_lang_init() {
    std::call_once(tx_init_once, [] {
        TxFindDirs();
        int index = -1;
        std::vector<uint8_t> saved;
        if (TxReadAll(kTxSavedFile, saved)) {
            std::string code(saved.begin(), saved.end());
            code = code.substr(0, code.find('\n'));
            TxTrim(code);
            index = TxIndexOf(code.c_str());
            if (index >= 0 && !ps4_lang_available(index))
                index = -1;
        }
        const char* how = "saved";
        if (index < 0) {
            index = ps4_lang_system();
            how = "PS4 system language";
        }
        if (index < 0) {
            index = 0;
            how = "default";
        }
        TxTrace(std::string(kTxLanguages[index].code) + " (" + how + "), files in " + tx_lang_dir);
        if (const TxTable* t = TxLoad(index)) {
            tx_table.store(t);
            tx_current.store(index);
        } else {
            tx_current.store(0);
        }
    });
}

int ps4_lang_current() {
    return tx_current.load();
}

const char* ps4_lang_dir() {
    return tx_lang_dir.c_str();
}

bool ps4_lang_select(int index, bool save) {
    ps4_lang_init();
    if (index < 0 || index >= kTxLanguageCount || !ps4_lang_available(index))
        return false;
    std::lock_guard lock(tx_lang_mutex);
    const TxTable* t = index == 0 ? nullptr : TxLoad(index);
    if (index != 0 && !t)
        return false;
    tx_table.store(t); // (the old table is kept: another thread may still read it - a few KB)
    tx_current.store(index);
    if (save)
        if (FILE* f = fopen(kTxSavedFile, "w")) {
            fprintf(f, "%s\n", kTxLanguages[index].code);
            fclose(f);
        }
    ps4_text_trim();
    TxTrace(std::string("now ") + kTxLanguages[index].code + (save ? " (saved)" : ""));
    return true;
}

const char* ps4_tr(const char* english) {
    if (!english)
        return "";
    if (const TxTable* t = tx_table.load(std::memory_order_acquire))
        if (const char* v = t->Find(english))
            return v;
    return english;
}

std::string ps4_format(const char* text, const std::vector<std::string>& args) {
    std::string out;
    size_t next = 0;
    for (const char* p = text ? text : ""; *p; p++) {
        if (*p == '{') {
            const char* q = p + 1;
            int n = 0;
            bool digits = false;
            while (*q >= '0' && *q <= '9') {
                n = n * 10 + (*q - '0');
                q++;
                digits = true;
            }
            if (*q == '}') {
                const size_t i = digits ? size_t(n > 0 ? n - 1 : 0) : next++;
                if (i < args.size())
                    out += args[i];
                p = q;
                continue;
            }
        }
        out += *p;
    }
    return out;
}

// --- text --------------------------------------------------------------------------------------

namespace ps4text {

enum TxFontId { kTxLatin, kTxSc, kTxJp, kTxKr, kTxArabic, kTxDeva, kTxBeng, kTxFontCount };
const char* const kTxFontNames[kTxFontCount] = {"latin", "sc", "jp", "kr", "arabic", "deva", "beng"};
constexpr float kTxStylePx[kTextStyles] = {26.0f, 30.0f, 54.0f}; // as the baked fonts (pixels per em)
constexpr bool kTxStyleBold[kTextStyles] = {false, true, true};
// Per font: its size relative to the style's (Noto's CJK and Indic shapes are larger than Nunito's).
constexpr float kTxFontScale[kTxFontCount] = {1.0f, 0.92f, 0.92f, 0.92f, 1.0f, 0.95f, 0.95f};

struct TxFont {
    bool tried = false, ok = false;
    std::vector<uint8_t> data;
    stbtt_fontinfo info{};
    hb_blob_t* blob = nullptr;
    hb_face_t* face = nullptr;
    hb_font_t* font = nullptr;
    int upem = 1000;
};
TxFont tx_fonts[kTxFontCount][2]; // [font][bold]
std::recursive_mutex tx_mutex;
size_t tx_font_bytes = 0;

TxFont* TxGetFont(int id, bool bold) {
    TxFont& f = tx_fonts[id][bold ? 1 : 0];
    if (f.tried)
        return f.ok ? &f : nullptr;
    f.tried = true;
    if (tx_font_dir.empty())
        TxFindDirs();
    const std::string path = tx_font_dir + kTxFontNames[id] + (bold ? "-bold.ttf" : "-regular.ttf");
    if (!TxReadAll(path, f.data)) {
        TxTrace("no font " + path);
        return nullptr;
    }
    if (!stbtt_InitFont(&f.info, f.data.data(), stbtt_GetFontOffsetForIndex(f.data.data(), 0))) {
        TxTrace("bad font " + path);
        f.data.clear();
        f.data.shrink_to_fit();
        return nullptr;
    }
    f.blob = hb_blob_create(reinterpret_cast<const char*>(f.data.data()), unsigned(f.data.size()),
                            HB_MEMORY_MODE_READONLY, nullptr, nullptr);
    f.face = hb_face_create(f.blob, 0);
    f.font = hb_font_create(f.face);
    f.upem = int(hb_face_get_upem(f.face));
    hb_font_set_scale(f.font, f.upem, f.upem);
    hb_ot_font_set_funcs(f.font);
    f.ok = true;
    tx_font_bytes += f.data.size();
    TxTrace("font " + path + " (" + std::to_string(f.data.size() / 1024) + " KiB)");
    return &f;
}

bool TxHas(TxFont* f, uint32_t cp) {
    return f && stbtt_FindGlyphIndex(&f->info, int(cp)) != 0;
}

uint32_t TxDecode(const char*& s) {
    const uint8_t c = uint8_t(*s);
    int n = 0;
    uint32_t cp = 0;
    if (c < 0x80) {
        s++;
        return c;
    } else if ((c & 0xE0) == 0xC0) {
        n = 1;
        cp = c & 0x1F;
    } else if ((c & 0xF0) == 0xE0) {
        n = 2;
        cp = c & 0x0F;
    } else if ((c & 0xF8) == 0xF0) {
        n = 3;
        cp = c & 0x07;
    } else {
        s++;
        return 0xFFFD;
    }
    s++;
    for (int i = 0; i < n; i++) {
        if ((uint8_t(*s) & 0xC0) != 0x80)
            return 0xFFFD;
        cp = (cp << 6) | (uint8_t(*s) & 0x3F);
        s++;
    }
    return cp;
}

bool TxIsArabic(uint32_t c) {
    return (c >= 0x600 && c <= 0x6FF && !(c >= 0x660 && c <= 0x669) && !(c >= 0x6F0 && c <= 0x6F9)) ||
           (c >= 0x750 && c <= 0x77F) || (c >= 0xFB50 && c <= 0xFDFF) || (c >= 0xFE70 && c <= 0xFEFF) ||
           (c >= 0x590 && c <= 0x5FF);
}
bool TxIsHangul(uint32_t c) {
    return (c >= 0x1100 && c <= 0x11FF) || (c >= 0x3130 && c <= 0x318F) || (c >= 0xAC00 && c <= 0xD7AF);
}
bool TxIsCjk(uint32_t c) {
    return (c >= 0x2E80 && c <= 0x9FFF) || (c >= 0xF900 && c <= 0xFAFF) || (c >= 0xFF00 && c <= 0xFFEF) ||
           (c >= 0x20000 && c <= 0x2FFFF);
}
bool TxIsLetterish(uint32_t c) {
    if (c < 0x80)
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
    if (c >= 0x2000 && c <= 0x2BFF) // punctuation, symbols, arrows
        return false;
    if (c >= 0x3000 && c <= 0x303F) // CJK punctuation
        return false;
    if (c == 0xA0 || (c >= 0xA1 && c <= 0xBF) || c == 0xD7 || c == 0xF7)
        return false;
    if (c == 0x60C || c == 0x61B || c == 0x61F || c == 0x6D4 || c == 0x964 || c == 0x965)
        return false; // Arabic comma / semicolon / question mark / full stop, danda: neutral
    return true;
}

// The font a character wants (before checking it has the glyph).
int TxPreferred(uint32_t c, int lang) {
    if (TxIsArabic(c) || (c >= 0x660 && c <= 0x669) || (c >= 0x6F0 && c <= 0x6F9) || c == 0x60C || c == 0x61B ||
        c == 0x61F || c == 0x6D4)
        return kTxArabic;
    if ((c >= 0x900 && c <= 0x97F) || (c >= 0xA8E0 && c <= 0xA8FF))
        return kTxDeva;
    if (c >= 0x980 && c <= 0x9FF)
        return kTxBeng;
    if (TxIsHangul(c))
        return kTxKr;
    if (TxIsCjk(c)) {
        const char* code = kTxLanguages[lang].code;
        return strcmp(code, "ja") == 0 ? kTxJp : strcmp(code, "ko") == 0 ? kTxKr : kTxSc;
    }
    return kTxLatin;
}

struct TxItem { // one shaped glyph of a line
    uint8_t font;
    uint32_t glyph;
    int32_t x;   // pen x in 1/64 px
    int32_t dx, dy; // offset in 1/64 px
    int32_t adv;
};
struct TxLine {
    std::vector<TxItem> items;
    int width = 0;
};
struct TxGlyphBitmap {
    int x0, y0, w, h;
    std::vector<uint8_t> alpha;
};

std::unordered_map<std::string, TxLine> tx_lines[kTextStyles];
std::unordered_map<uint64_t, TxGlyphBitmap> tx_glyphs;
size_t tx_glyph_bytes = 0, tx_line_count = 0;
constexpr size_t kTxGlyphCacheMax = 6u << 20, kTxLineCacheMax = 1500;

float TxPxFor(int style, int font) {
    return kTxStylePx[style] * kTxFontScale[font];
}

// Shapes one run (one font, one direction) and appends it at pen (1/64 px).
void TxShapeRun(const std::vector<uint32_t>& cps, size_t a, size_t b, int font_id, bool bold, bool rtl, int style,
              int lang, int32_t& pen, TxLine& out) {
    TxFont* f = TxGetFont(font_id, bold);
    if (!f)
        return;
    hb_buffer_t* buf = hb_buffer_create();
    hb_buffer_add_codepoints(buf, cps.data(), int(cps.size()), unsigned(a), int(b - a));
    hb_buffer_guess_segment_properties(buf);
    hb_buffer_set_direction(buf, rtl ? HB_DIRECTION_RTL : HB_DIRECTION_LTR);
    hb_buffer_set_language(buf, hb_language_from_string(kTxLanguages[lang].code, -1));
    hb_shape(f->font, buf, nullptr, 0);
    unsigned n = 0;
    const hb_glyph_info_t* info = hb_buffer_get_glyph_infos(buf, &n);
    const hb_glyph_position_t* pos = hb_buffer_get_glyph_positions(buf, &n);
    const float k = TxPxFor(style, font_id) * 64.0f / float(f->upem);
    for (unsigned i = 0; i < n; i++) {
        TxItem it;
        it.font = uint8_t(font_id * 2 + (bold ? 1 : 0));
        it.glyph = info[i].codepoint;
        it.x = pen;
        it.dx = int32_t(lroundf(float(pos[i].x_offset) * k));
        it.dy = int32_t(lroundf(float(pos[i].y_offset) * k));
        it.adv = int32_t(lroundf(float(pos[i].x_advance) * k));
        pen += it.adv;
        out.items.push_back(it);
    }
    hb_buffer_destroy(buf);
}

// Lays out a line: bidi runs (simple: strong letters, digits as left-to-right, neutrals take their
// neighbours' direction or the paragraph's), then font runs, each shaped by HarfBuzz.
TxLine TxLayout(int style, const char* text) {
    TxLine line;
    const int lang = tx_current.load();
    const bool bold = kTxStyleBold[style];
    std::vector<uint32_t> cps;
    for (const char* p = text; *p;) {
        const uint32_t c = TxDecode(p);
        if (c >= 32 && c != 0x7F)
            cps.push_back(c == '\t' ? ' ' : c);
    }
    const size_t n = cps.size();
    if (!n)
        return line;
    // Direction per character: 1 RTL, 0 LTR, -1 neutral.
    std::vector<int> dir(n);
    int paragraph = -1;
    for (size_t i = 0; i < n; i++) {
        const uint32_t c = cps[i];
        dir[i] = TxIsArabic(c) ? 1 : TxIsLetterish(c) ? 0 : -1;
        if (paragraph < 0 && dir[i] >= 0)
            paragraph = dir[i];
    }
    if (kTxLanguages[lang].rtl && paragraph < 0)
        paragraph = 1;
    if (paragraph < 0)
        paragraph = 0;
    // Marks (Arabic harakat, Indic vowel signs) stay with their base.
    for (size_t i = 0; i < n; i++) {
        if (dir[i] >= 0)
            continue;
        size_t j = i;
        while (j < n && dir[j] < 0)
            j++;
        const int before = i > 0 ? dir[i - 1] : paragraph;
        const int after = j < n ? dir[j] : paragraph;
        const int d = before == after ? before : paragraph;
        for (size_t k = i; k < j; k++)
            dir[k] = d;
        i = j - 1;
    }
    // Directional runs in logical order.
    struct Run { size_t a, b; int dir; };
    std::vector<Run> runs;
    for (size_t i = 0; i < n;) {
        size_t j = i;
        while (j < n && dir[j] == dir[i])
            j++;
        runs.push_back({i, j, dir[i]});
        i = j;
    }
    if (paragraph == 1) // right-to-left paragraph: runs from the end
        for (size_t i = 0, j = runs.size(); i < j / 2; i++)
            std::swap(runs[i], runs[j - 1 - i]);
    int32_t pen = 0;
    for (const Run& r : runs) {
        // TxFont runs inside it.
        std::vector<Run> fonts;
        int current = -1;
        for (size_t i = r.a; i < r.b; i++) {
            const uint32_t c = cps[i];
            int want = TxPreferred(c, lang);
            const bool neutral = !TxIsLetterish(c) && want == kTxLatin;
            if (neutral && current >= 0 && TxHas(TxGetFont(current, bold), c))
                want = current;
            else if (!TxHas(TxGetFont(want, bold), c)) {
                want = -1;
                for (int k = 0; k < kTxFontCount && want < 0; k++)
                    if (TxHas(TxGetFont(k, bold), c))
                        want = k;
                if (want < 0)
                    want = current >= 0 ? current : kTxLatin;
            }
            if (fonts.empty() || want != current)
                fonts.push_back({i, i + 1, want});
            else
                fonts.back().b = i + 1;
            current = want;
        }
        if (r.dir == 1)
            for (size_t i = 0, j = fonts.size(); i < j / 2; i++)
                std::swap(fonts[i], fonts[j - 1 - i]);
        for (const Run& f : fonts)
            TxShapeRun(cps, f.a, f.b, f.dir, bold, r.dir == 1, style, lang, pen, line);
    }
    line.width = (pen + 32) >> 6;
    return line;
}

int TxBaseline(int style) {
    // As the baked fonts: Nunito's ascender at the style's size, rounded up.
    static int cached[kTextStyles] = {0, 0, 0};
    if (cached[style])
        return cached[style];
    TxFont* f = TxGetFont(kTxLatin, kTxStyleBold[style]);
    int ascent = 1011, descent = -353, gap = 0;
    float upem = 1000.0f;
    if (f) {
        stbtt_GetFontVMetrics(&f->info, &ascent, &descent, &gap);
        upem = float(f->upem);
    }
    cached[style] = int(ceilf(float(ascent) * kTxStylePx[style] / upem));
    return cached[style];
}

const TxGlyphBitmap* TxGlyph(int style, const TxItem& it) {
    const uint64_t key = (uint64_t(style) << 56) | (uint64_t(it.font) << 40) | it.glyph;
    auto found = tx_glyphs.find(key);
    if (found != tx_glyphs.end())
        return &found->second;
    const int font_id = it.font / 2;
    TxFont* f = TxGetFont(font_id, it.font & 1);
    TxGlyphBitmap g{0, 0, 0, 0, {}};
    if (f) {
        const float scale = TxPxFor(style, font_id) / float(f->upem);
        int x0, y0, x1, y1;
        stbtt_GetGlyphBitmapBox(&f->info, int(it.glyph), scale, scale, &x0, &y0, &x1, &y1);
        if (x1 > x0 && y1 > y0 && (x1 - x0) < 512 && (y1 - y0) < 512) {
            g.x0 = x0;
            g.y0 = y0;
            g.w = x1 - x0;
            g.h = y1 - y0;
            g.alpha.resize(size_t(g.w) * size_t(g.h));
            stbtt_MakeGlyphBitmap(&f->info, g.alpha.data(), g.w, g.h, g.w, scale, scale, int(it.glyph));
        }
    }
    tx_glyph_bytes += g.alpha.size() + 64;
    return &tx_glyphs.emplace(key, std::move(g)).first->second;
}

const TxLine& TxGetLine(int style, const char* text) {
    if (tx_glyph_bytes > kTxGlyphCacheMax) {
        tx_glyphs.clear();
        tx_glyph_bytes = 0;
    }
    if (tx_line_count > kTxLineCacheMax) {
        for (auto& m : tx_lines)
            m.clear();
        tx_line_count = 0;
    }
    auto& map = tx_lines[style];
    auto found = map.find(text);
    if (found != map.end())
        return found->second;
    tx_line_count++;
    return map.emplace(text, TxLayout(style, text)).first->second;
}

} // namespace ps4text

bool ps4_text_needed(const char* s) {
    for (; s && *s; s++)
        if (uint8_t(*s) >= 0x80)
            return true;
    return false;
}

namespace ps4text {
std::atomic<int64_t> tx_last_use{0}; // steady clock seconds of the last text drawn or measured
void TxUsed() {
    tx_last_use = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
} // namespace ps4text

int ps4_text_width(int style, const char* utf8) {
    if (!utf8 || style < 0 || style >= kTextStyles)
        return 0;
    std::lock_guard lock(tx_mutex);
    TxUsed();
    return TxGetLine(style, utf8).width;
}

int ps4_text_draw(int style, const char* utf8, Ps4TextBlit blit, void* ctx) {
    if (!utf8 || style < 0 || style >= kTextStyles)
        return 0;
    std::lock_guard lock(tx_mutex);
    TxUsed();
    const TxLine& line = TxGetLine(style, utf8);
    const int base = TxBaseline(style);
    for (const TxItem& it : line.items) {
        const TxGlyphBitmap* g = TxGlyph(style, it);
        const int pen = (it.x + 32) >> 6;
        const int adv = ((it.x + it.adv + 32) >> 6) - pen; // (ends where the line width says)
        if (g->w > 0)
            blit(ctx, pen, adv, ((it.x + it.dx + 32) >> 6) + g->x0, base - ((it.dy + 32) >> 6) + g->y0, g->w, g->h,
                 g->alpha.data());
        else
            blit(ctx, pen, adv, pen, base, 0, 0, nullptr);
    }
    return line.width;
}

int ps4_utf8_len(const char* s) {
    const uint8_t c = uint8_t(*s);
    const int n = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 1;
    for (int i = 1; i < n; i++)
        if ((uint8_t(s[i]) & 0xC0) != 0x80)
            return 1;
    return n;
}

bool ps4_text_break_before(const char* s) {
    // CJK: a line may break before any ideograph / kana / hangul syllable, except closing punctuation.
    const char* p = s;
    const uint32_t c = TxDecode(p);
    if (c == 0x3001 || c == 0x3002 || c == 0xFF0C || c == 0xFF0E || c == 0xFF09 || c == 0xFF01 || c == 0xFF1F ||
        c == 0xFF1A || c == 0x300D || c == 0x300F || c == 0x30FC)
        return false;
    return TxIsCjk(c);
}

std::u16string ps4_utf16(const char* utf8) {
    std::u16string out;
    for (const char* p = utf8 ? utf8 : ""; *p;) {
        const uint32_t c = ps4text::TxDecode(p);
        out += c > 0xFFFF ? u'?' : char16_t(c);
    }
    return out;
}

void ps4_text_trim() {
    std::lock_guard lock(tx_mutex);
    const size_t before = tx_font_bytes + tx_glyph_bytes + tx_line_count * 256;
    tx_glyphs = {};
    tx_glyph_bytes = 0;
    for (auto& m : tx_lines)
        m = {};
    tx_line_count = 0;
    // The fonts too: loaded again (from the same files) the next time text needs them.
    for (auto& pair : tx_fonts)
        for (TxFont& f : pair) {
            if (f.font)
                hb_font_destroy(f.font);
            if (f.face)
                hb_face_destroy(f.face);
            if (f.blob)
                hb_blob_destroy(f.blob);
            f.font = nullptr, f.face = nullptr, f.blob = nullptr;
            f.data = {};
            f.info = {};
            f.tried = f.ok = false;
        }
    tx_font_bytes = 0;
    if (before)
        TxTrace("text caches and fonts freed (" + std::to_string(before / 1024) + " KiB)");
}

void ps4_text_trim_when_idle(int seconds) {
    static std::atomic<bool> started{false};
    if (started.exchange(true))
        return;
    std::thread([seconds] {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(5));
            const int64_t now =
                std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            std::lock_guard lock(tx_mutex);
            if (tx_font_bytes + tx_glyph_bytes > 0 && now - tx_last_use >= seconds)
                ps4_text_trim();
        }
    }).detach();
}

size_t ps4_text_memory() {
    std::lock_guard lock(tx_mutex);
    return tx_font_bytes + tx_glyph_bytes + tx_line_count * 256;
}
