// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Tester mode and save backups to USB (0.7.0, see tester_mode.h).
//
// tools/menu-test includes this file: only fopen/opendir/stat/mkdir/remove/rename touch files, and
// the PS4 keyboard (sceImeDialog) is PS4-only.

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ps4_dev.h"
#include "ps4_launcher.h"
#include "tester_mode.h"
#include "ps4_text.h" // 0.9.0 (agent Y): languages
#include "usb_drive.h" // 0.8.0 (agent H): finding the USB drive
#include "edition.h" // 0.8.0 (agent F): Dev mode, edition and tester ID

extern "C" {
void ps4_boot_trace(const char* stage);
int32_t sceUserServiceGetInitialUser(int32_t* user);
#ifdef __OPENORBIS__
int32_t sceSysmoduleLoadModule(uint16_t id);
uint32_t sceSysmoduleLoadModuleInternal(uint32_t id);
int32_t sceCommonDialogInitialize();
#endif
}

namespace tester {

constexpr const char* kTesterDir = "/data/switch-emu/tester";
constexpr const char* kMarker = "/data/switch-emu/tester/session.txt";
constexpr const char* kOffFile = "/data/switch-emu/tester-mode-off";
constexpr const char* kKeyboardOffFile = "/data/switch-emu/tester-keyboard-off";
constexpr const char* kLogs = "/data/switch-emu/logs/";
constexpr const char* kUserSaves = "/data/switch-emu/nand/user/save";
constexpr const char* kProfiles = "/data/switch-emu/nand/system/save/8000000000000010";
constexpr const char* kProfilesFile = "/data/switch-emu/nand/system/save/8000000000000010/su/avators/profiles.dat";
constexpr const char* kBeforeRestore = "/data/switch-emu/save-backup-before-restore";
constexpr long kLogCap = 8L << 20; // per log file and part: the last 8 MiB at most

void TesterTrace(const std::string& line) {
    ps4_boot_trace(line.c_str());
}

bool Exists(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0;
}

bool IsDir(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

long FileSize(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0 ? long(st.st_size) : 0;
}

long FileTime(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0 ? long(st.st_mtime) : 0;
}

// --- the on/off switches ------------------------------------------------------------------------

int g_enabled = -1; // cached: -1 not looked at yet

bool Enabled() {
    if (!ps4_dev_mode()) // 0.8.0 (agent F): Dev mode off = tester mode off (its own switch is kept)
        return false;
    if (g_enabled < 0) {
        g_enabled = Exists(kOffFile) ? 0 : 1;
        TesterTrace(g_enabled ? "tester: 0.7.0 tester mode on (default; off: tester-mode-off)"
                        : "tester: 0.7.0 tester mode off (tester-mode-off)");
    }
    return g_enabled == 1;
}

// --- names and times ----------------------------------------------------------------------------

// "Super Smash Bros. Ultimate" -> "Super-Smash-Bros.-Ultimate": spaces become '-', anything not
// safe in a file name (on the PS4 and on a FAT/exFAT USB drive) is left out.
std::string SafeName(const std::string& title) {
    std::string out;
    for (const char c : title) {
        if (c == ' ' || c == '-' || c == '_') {
            if (!out.empty() && out.back() != '-')
                out += '-';
        } else if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
                   c == '+' || c == '!' || c == '&' || c == '\'' || c == ',') {
            out += c;
        }
    }
    while (!out.empty() && (out.back() == '-' || out.back() == '.'))
        out.pop_back();
    while (!out.empty() && (out.front() == '-' || out.front() == '.'))
        out.erase(out.begin());
    if (out.size() > 60)
        out.resize(60);
    return out.empty() ? "Game" : out;
}

tm Local(long when) {
    const time_t t = time_t(when);
    tm out{};
    if (const tm* local = localtime(&t))
        out = *local;
    return out;
}

// "2026-12-13 1-20pm" (file names: no ':').
std::string FileStamp(long when) {
    const tm t = Local(when);
    char text[48];
    snprintf(text, sizeof(text), "%04d-%02d-%02d %d-%02d%s", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
             t.tm_hour % 12 == 0 ? 12 : t.tm_hour % 12, t.tm_min, t.tm_hour < 12 ? "am" : "pm");
    return text;
}

// "2026-12-13 1:20 pm"
std::string ShowTime(long when) {
    const tm t = Local(when);
    char text[48];
    snprintf(text, sizeof(text), "%04d-%02d-%02d %d:%02d %s", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
             t.tm_hour % 12 == 0 ? 12 : t.tm_hour % 12, t.tm_min, t.tm_hour < 12 ? "am" : "pm");
    return text;
}

// "2026-12-13 13-20-05" (backup folders: sorted by name = by time).
std::string FolderStamp(long when) {
    const tm t = Local(when);
    char text[48];
    snprintf(text, sizeof(text), "%04d-%02d-%02d %02d-%02d-%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
             t.tm_hour, t.tm_min, t.tm_sec);
    return text;
}

std::string Duration(long seconds) {
    char text[48];
    if (seconds < 0)
        seconds = 0;
    (void)text;
    if (seconds >= 3600)
        return TrF("{} h {} min", seconds / 3600, seconds / 60 % 60);
    if (seconds >= 60)
        return TrF("{} min {} s", seconds / 60, seconds % 60);
    return TrF("{} s", seconds);
}

// --- the session marker -------------------------------------------------------------------------

struct Session {
    std::string file, title, folder, name;
    long start = 0;
    long end = 0;          // 0: no clean end (yet)
    std::string how;       // how it ended ("quit", "exited", ...)
    long crash_off = 0, hang_off = 0, watchdog_off = 0; // sizes of the append-only logs at the part's start
    int parts = 0;         // log parts collected so far
    bool collected = false; // this part's logs are in the session log already
    long last_seen = 0;    // a crashed session: when its last log line was written (about)
    bool trace_missing = false; // a part's boot trace was not the session's (replaced by a restart)
    std::string error;     // agent C's error page for it: "oom", "crash", "freeze", "freeze-gpu" (error_screen.h)

    bool Crashed() const { return end == 0 || !error.empty(); }

    std::string Dir() const { return std::string(kTesterDir) + "/" + folder; }
    std::string LogPath() const { return Dir() + "/" + name + ".log"; }
    std::string ReviewPath() const { return Dir() + "/" + name + ".review.txt"; }
};

void WriteMarker(const Session& s) {
    mkdir(kTesterDir, 0777);
    if (FILE* f = fopen(kMarker, "w")) {
        fprintf(f, "file=%s\ntitle=%s\nfolder=%s\nname=%s\nstart=%ld\ncrash_off=%ld\nhang_off=%ld\n"
                   "watchdog_off=%ld\nparts=%d\ncollected=%d\nlast_seen=%ld\ntrace_missing=%d\n",
                s.file.c_str(), s.title.c_str(), s.folder.c_str(), s.name.c_str(), s.start, s.crash_off, s.hang_off,
                s.watchdog_off, s.parts, s.collected ? 1 : 0, s.last_seen, s.trace_missing ? 1 : 0);
        if (!s.error.empty())
            fprintf(f, "error=%s\n", s.error.c_str());
        if (s.end)
            fprintf(f, "end=%ld %s\n", s.end, s.how.c_str());
        fclose(f);
    }
}

bool ReadMarker(Session& s) {
    FILE* f = fopen(kMarker, "r");
    if (!f)
        return false;
    char line[600];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        char* eq = strchr(line, '=');
        if (!eq)
            continue;
        *eq = 0;
        const std::string key = line, value = eq + 1;
        if (key == "file") s.file = value;
        else if (key == "title") s.title = value;
        else if (key == "folder") s.folder = value;
        else if (key == "name") s.name = value;
        else if (key == "start") s.start = atol(value.c_str());
        else if (key == "crash_off") s.crash_off = atol(value.c_str());
        else if (key == "hang_off") s.hang_off = atol(value.c_str());
        else if (key == "watchdog_off") s.watchdog_off = atol(value.c_str());
        else if (key == "parts") s.parts = atoi(value.c_str());
        else if (key == "collected") s.collected = value == "1";
        else if (key == "last_seen") s.last_seen = atol(value.c_str());
        else if (key == "trace_missing") s.trace_missing = value == "1";
        else if (key == "error") s.error = value;
        else if (key == "end") {
            s.end = atol(value.c_str());
            const size_t space = value.find(' ');
            s.how = space == std::string::npos ? "" : value.substr(space + 1);
        }
    }
    fclose(f);
    if (s.folder.empty() || s.name.empty()) // not ours / broken: nothing to review
        return false;
    return true;
}

// --- collecting a part's logs -------------------------------------------------------------------

// Appends path's bytes from `from` on (at most the last kLogCap) to out under a heading. Returns
// whether `needle` was seen (nullptr: not looked for).
bool AppendLog(FILE* out, const char* heading, const std::string& path, long from, const char* needle = nullptr) {
    const long size = FileSize(path);
    FILE* in = fopen(path.c_str(), "rb");
    if (!in || size <= from) {
        fprintf(out, "\n----- %s: %s -----\n", heading, in ? "nothing new" : "not found");
        if (in)
            fclose(in);
        return false;
    }
    long start = from;
    fprintf(out, "\n----- %s -----\n", heading);
    if (size - start > kLogCap) {
        fprintf(out, "(the first %ld KiB are left out)\n", (size - kLogCap - start) / 1024);
        start = size - kLogCap;
    }
    fseek(in, start, SEEK_SET);
    bool seen = false;
    static char line[4096];
    while (fgets(line, sizeof(line), in)) {
        if (needle && !seen && strstr(line, needle))
            seen = true;
        fputs(line, out);
    }
    fclose(in);
    return seen;
}

// The process that ran the game has ended: its logs go into the session log (once per part).
void CollectPart(Session& s, bool clean) {
    if (s.collected)
        return;
    mkdir(kTesterDir, 0777);
    mkdir(s.Dir().c_str(), 0777);
    s.parts++;
    if (FILE* out = fopen(s.LogPath().c_str(), "a")) {
        fprintf(out, "===== Omni-Station tester log: %s - part %d (%s) =====\n", s.title.c_str(), s.parts,
                clean ? ("ended cleanly: " + s.how).c_str() : "no clean end: crashed, froze or closed");
        fprintf(out, "Omni-Station: %s - edition: %s\n", ps4_dev_build_line(), ps4_edition_line()); // 0.8.0 (agent F)
        const std::string trace = std::string(kLogs) + "boot-trace.prev.log";
        const bool ours = AppendLog(out, "boot-trace.log", trace, 0, "tester: session ");
        if (!ours) {
            fprintf(out, "(this boot trace is not the session's: the app was restarted in between, e.g. into a dev build)\n");
            s.trace_missing = true;
        } else if (!clean) {
            s.last_seen = FileTime(trace);
        }
        AppendLog(out, "emulator.log", std::string(kLogs) + "emulator.log", 0);
        AppendLog(out, "crash.log (new)", std::string(kLogs) + "crash.log", s.crash_off);
        AppendLog(out, "hang.log (new)", std::string(kLogs) + "hang.log", s.hang_off);
        AppendLog(out, "watchdog.log (new)", std::string(kLogs) + "watchdog.log", s.watchdog_off);
        fprintf(out, "\n");
        fclose(out);
    }
    s.collected = true;
    WriteMarker(s);
}

void NoteLogSizes(Session& s) {
    s.crash_off = FileSize(std::string(kLogs) + "crash.log");
    s.hang_off = FileSize(std::string(kLogs) + "hang.log");
    s.watchdog_off = FileSize(std::string(kLogs) + "watchdog.log");
}

// --- the review file ----------------------------------------------------------------------------

struct LogFacts {
    std::string title_id;
    int fps_samples = 0;
    double fps_sum = 0, fps_min = 1e9, fps_max = 0;
    bool crash_report = false;
};

LogFacts ScanLog(const std::string& path) {
    LogFacts facts;
    FILE* in = fopen(path.c_str(), "r");
    if (!in)
        return facts;
    static char line[4096];
    bool in_crash = false;
    while (fgets(line, sizeof(line), in)) {
        if (strncmp(line, "----- ", 6) == 0) {
            in_crash = strncmp(line, "----- crash.log (new) -----", 27) == 0;
            continue;
        }
        if (in_crash && line[0] && line[0] != '\n')
            facts.crash_report = true;
        if (const char* p = strstr(line, "perf: game ")) {
            const double fps = strtod(p + 11, nullptr);
            if (fps > 0.5) { // frames on screen (not loading)
                facts.fps_samples++;
                facts.fps_sum += fps;
                facts.fps_min = std::min(facts.fps_min, fps);
                facts.fps_max = std::max(facts.fps_max, fps);
            }
        }
        if (facts.title_id.empty() && strstr(line, "saves: user")) {
            // "... at /data/switch-emu/nand/user/save/0000000000000000/<user>/<title id>"
            std::string text = line;
            while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' '))
                text.pop_back();
            const size_t slash = text.rfind('/');
            if (slash != std::string::npos && text.size() - slash - 1 == 16)
                facts.title_id = text.substr(slash + 1);
        }
    }
    fclose(in);
    return facts;
}

// The title ID from a file name's "[0100...]" when the log has none.
std::string IdFromFile(const std::string& file) {
    for (size_t i = 0; i + 17 < file.size(); i++) {
        if (file[i] != '[' || file[i + 17] != ']')
            continue;
        bool hex = true;
        for (size_t j = i + 1; j < i + 17; j++)
            hex &= isxdigit(static_cast<unsigned char>(file[j])) != 0;
        if (hex)
            return file.substr(i + 1, 16);
    }
    return "";
}

const char* StarWords(int stars) {
    static const char* const kWords[] = {"Didn't work", "Unplayable", "Major problems", "Playable with problems",
                                         "Minor problems", "Perfect"};
    return kWords[std::clamp(stars, 0, 5)];
}

// stars < 0: not given (note says why).
void WriteReview(const Session& s, int stars, const std::string& comment, const char* note) {
    mkdir(kTesterDir, 0777);
    mkdir(s.Dir().c_str(), 0777);
    const LogFacts facts = ScanLog(s.LogPath());
    std::string id = facts.title_id.empty() ? IdFromFile(s.file) : facts.title_id;
    FILE* f = fopen(s.ReviewPath().c_str(), "w");
    if (!f) {
        TesterTrace("tester: could not write " + s.ReviewPath());
        return;
    }
    const bool crashed = s.Crashed();
    fprintf(f, "Omni-Station tester review\n\n");
    if (stars >= 0)
        fprintf(f, "Stars: %d of 5 (%s)\n", stars, StarWords(stars));
    else
        fprintf(f, "Stars: not given (%s)\n", note ? note : "review skipped");
    fprintf(f, "Comment: %s\n\n", comment.empty() ? "(none)" : comment.c_str());
    fprintf(f, "Game: %s\n", s.title.c_str());
    fprintf(f, "Title ID: %s\n", id.empty() ? "unknown" : id.c_str());
    fprintf(f, "File: %s\n", s.file.c_str());
    fprintf(f, "Omni-Station: %s\n", ps4_dev_build_line());
    fprintf(f, "Edition: %s\n", ps4_edition_line()); // 0.8.0 (agent F)
    fprintf(f, "Session start: %s\n", ShowTime(s.start).c_str());
    if (s.end) {
        fprintf(f, "Session end: %s (%s)\n", ShowTime(s.end).c_str(), s.how.c_str());
        fprintf(f, "Session length: %s\n", Duration(s.end - s.start).c_str());
    } else if (s.last_seen > s.start) {
        fprintf(f, "Session end: unknown (last log line about %s)\n", ShowTime(s.last_seen).c_str());
        fprintf(f, "Session length: about %s\n", Duration(s.last_seen - s.start).c_str());
    } else {
        fprintf(f, "Session end: unknown\nSession length: unknown\n");
    }
    const std::string error = s.error == "oom"      ? "out of memory"
                              : s.error == "freeze" ? "the game froze (no new picture for 20 s)"
                              : s.error == "freeze-gpu" ? "the game froze (GPU hang)" // 0.9.0 (agent AC)
                                                    : s.error;
    if (!s.error.empty())
        fprintf(f, "Crashed: yes (%s; the error screen showed)\n", error.c_str());
    else if (crashed)
        fprintf(f, "Crashed: yes (%s)\n", facts.crash_report ? "crash report in the log"
                                                          : "no clean return to the launcher: a crash, a freeze, or the "
                                                            "app was closed with the PS button");
    else
        fprintf(f, "Crashed: no\n");
    if (facts.fps_samples > 0)
        fprintf(f, "Frame rate: average %.1f fps, lowest %.1f, highest %.1f (%d samples of 5 s while frames showed)\n",
                facts.fps_sum / facts.fps_samples, facts.fps_min, facts.fps_max, facts.fps_samples);
    else
        fprintf(f, "Frame rate: no measurement (the game showed no frames, or ran too briefly)\n");
    if (s.parts > 1)
        fprintf(f, "Restarts: %d (Home menu > Restart game)\n", s.parts - 1);
    if (s.trace_missing)
        fprintf(f, "Note: part of the boot trace was replaced by a restart and is missing from the log\n");
    fprintf(f, "Reviewed: %s\n", ShowTime(long(time(nullptr))).c_str());
    fprintf(f, "Log: %s.log\n", s.name.c_str());
    fclose(f);
    TesterTrace("tester: review saved: " + s.ReviewPath() + (stars >= 0 ? " (" + std::to_string(stars) + " stars)" : " (no stars)"));
}

// --- the PS4 keyboard ---------------------------------------------------------------------------

constexpr int kCommentMax = 500;

#ifdef __OPENORBIS__
// OrbisImeDialogSetting with the text as UTF-16 (the system's wchar_t is 16 bits).
struct ImeDialogParam {
    int32_t user_id;
    int32_t type; // 0: default
    uint64_t supported_languages;
    int32_t enter_label;
    int32_t input_method;
    void* filter;
    uint32_t option;
    uint32_t max_text_length;
    char16_t* input_text_buffer;
    float posx, posy;
    int32_t horizontal_alignment, vertical_alignment;
    const char16_t* placeholder;
    const char16_t* title;
    int8_t reserved[16];
};
static_assert(sizeof(ImeDialogParam) == 96, "OrbisImeDialogSetting layout");
struct DialogResult {
    int32_t end_status; // 0 OK, 1 cancel, 2 aborted
    int8_t reserved[12];
};
extern "C" {
int32_t sceImeDialogInit(const ImeDialogParam* param, void* extended);
int32_t sceImeDialogGetStatus(); // 0 none, 1 running, 2 finished
int32_t sceImeDialogGetResult(DialogResult* result);
int32_t sceImeDialogTerm();
}
char16_t g_ime_text[kCommentMax + 1];
#endif

int g_keyboard = -1; // -1 not tried; 0 unavailable; 1 ready
bool g_ime_running = false;

bool KeyboardReady() {
#ifdef __OPENORBIS__
    if (g_keyboard < 0) {
        if (Exists(kKeyboardOffFile)) {
            g_keyboard = 0;
            TesterTrace("tester: keyboard off (tester-keyboard-off)");
            return false;
        }
        // Calling into a module that isn't loaded kills the app (crashlog.cpp): only with both loaded.
        const uint32_t common = sceSysmoduleLoadModuleInternal(0x80000018); // INTERNAL_COMMON_DIALOG
        const int32_t ime = sceSysmoduleLoadModule(0x0096);                  // IME_DIALOG
        int32_t init = -1;
        if (common == 0 && ime == 0)
            init = sceCommonDialogInitialize(); // 0, or "already initialized"
        g_keyboard = common == 0 && ime == 0 ? 1 : 0;
        char line[160];
        snprintf(line, sizeof(line), "tester: keyboard modules: common dialog %#x, ime dialog %#x, init %#x -> %s",
                 unsigned(common), unsigned(ime), unsigned(init), g_keyboard ? "ready" : "unavailable");
        TesterTrace(line);
    }
    return g_keyboard == 1;
#else
    return false;
#endif
}

// Opens the keyboard with `initial` in it; false if it can't. (0.8.0 agent G: title, placeholder
// and length can be given - Settings > System > Username uses it too, via ps4_keyboard_open.)
bool KeyboardOpen(const std::string& initial, const char16_t* title = nullptr, const char16_t* placeholder = nullptr,
                  int max_len = kCommentMax) {
#ifdef __OPENORBIS__
    if (!KeyboardReady())
        return false;
    memset(g_ime_text, 0, sizeof(g_ime_text));
    // UTF-8 -> UTF-16 (0.9.0 agent Y: all of it - a PS4 name may be Japanese, say).
    const std::u16string initial16 = ps4_utf16(initial.c_str());
    for (size_t n = 0; n < initial16.size() && n < size_t(kCommentMax); n++)
        g_ime_text[n] = initial16[n];
    // 0.9.0 (agent Y): the keyboard's texts in the launcher's language (kept while it is open).
    static std::u16string kTitle, kPlaceholder;
    kTitle = ps4_utf16(Tr("What went wrong?"));
    kPlaceholder = ps4_utf16(Tr("e.g. slow in towns, crashed after the intro, missing sound"));
    if (max_len < 1 || max_len > kCommentMax)
        max_len = kCommentMax;
    g_ime_text[max_len] = 0;
    int32_t user = -1;
    sceUserServiceGetInitialUser(&user);
    ImeDialogParam p{};
    p.user_id = user;
    p.max_text_length = uint32_t(max_len);
    p.input_text_buffer = g_ime_text;
    p.posx = 1920 / 2.0f;
    p.posy = 1080 / 2.0f;
    p.horizontal_alignment = 1; // centre
    p.vertical_alignment = 1;
    p.title = title ? title : kTitle.c_str();
    p.placeholder = placeholder ? placeholder : kPlaceholder.c_str();
    const int32_t r = sceImeDialogInit(&p, nullptr);
    char line[96];
    snprintf(line, sizeof(line), "tester: keyboard opened: %#x", unsigned(r));
    TesterTrace(line);
    if (r < 0)
        return false;
    g_ime_running = true;
    return true;
#else
    (void)initial, (void)title, (void)placeholder, (void)max_len;
    return false;
#endif
}

// While open: false. Done: true, with ok (entered) and the text (UTF-8).
bool KeyboardPoll(bool& ok, std::string& text) {
#ifdef __OPENORBIS__
    if (!g_ime_running)
        return true;
    const int32_t status = sceImeDialogGetStatus();
    if (status == 1)
        return false;
    DialogResult result{};
    result.end_status = 1;
    if (status == 2)
        sceImeDialogGetResult(&result);
    sceImeDialogTerm();
    g_ime_running = false;
    ok = status == 2 && result.end_status == 0;
    text.clear();
    for (int i = 0; i < kCommentMax && g_ime_text[i]; i++) {
        const uint32_t c = g_ime_text[i];
        if (c >= 0xD800 && c <= 0xDFFF) {
            text += '?';
        } else if (c < 0x80) {
            text += (c == '\n' || c == '\r' || c == '\t') ? ' ' : char(c);
        } else if (c < 0x800) {
            text += char(0xC0 | (c >> 6));
            text += char(0x80 | (c & 0x3F));
        } else {
            text += char(0xE0 | (c >> 12));
            text += char(0x80 | ((c >> 6) & 0x3F));
            text += char(0x80 | (c & 0x3F));
        }
    }
    char line[96];
    snprintf(line, sizeof(line), "tester: keyboard closed: status %d, end %d, %zu bytes", int(status),
             int(result.end_status), text.size());
    TesterTrace(line);
    return true;
#else
    ok = false;
    text.clear();
    return true;
#endif
}

// --- copying (never deletes) --------------------------------------------------------------------

struct CopyStats {
    int files = 0, failed = 0;
    long long bytes = 0;
};

void CopyTree(const std::string& from, const std::string& to, CopyStats& st, const char* skip = nullptr) {
    DIR* dir = opendir(from.c_str());
    if (!dir) {
        st.failed++;
        return;
    }
    mkdir(to.c_str(), 0777);
    while (dirent* entry = readdir(dir)) {
        const std::string name = entry->d_name;
        if (name == "." || name == ".." || (skip && name == skip))
            continue;
        const std::string src = from + "/" + name, dst = to + "/" + name;
        struct stat info;
        if (stat(src.c_str(), &info) != 0)
            continue;
        if (S_ISDIR(info.st_mode)) {
            CopyTree(src, dst, st);
            continue;
        }
        FILE* in = fopen(src.c_str(), "rb");
        FILE* out = in ? fopen(dst.c_str(), "wb") : nullptr;
        bool ok = in && out;
        if (ok) {
            static char buffer[1 << 16];
            size_t n;
            while ((n = fread(buffer, 1, sizeof(buffer), in)) > 0) {
                if (fwrite(buffer, 1, n, out) != n) {
                    ok = false;
                    break;
                }
                st.bytes += (long long)n;
            }
            if (out && fclose(out) != 0)
                ok = false;
            out = nullptr;
        }
        if (in)
            fclose(in);
        if (out)
            fclose(out);
        if (ok)
            st.files++;
        else
            st.failed++;
    }
    closedir(dir);
}

// The first USB drive we can write to (made: <drive>/<folder>), or "".
// 0.8.0 (agent H): usb_drive.cpp tries /mnt/usbN and the sandbox's /usbN, and traces what it found.
std::string UsbFor(const char* folder) {
    return ps4_usb_find(folder, true);
}

// The first USB drive that has <folder>, or "".
std::string UsbWith(const char* folder) {
    return ps4_usb_find(folder, false);
}

// A new folder under parent named stamp (or "stamp (2)"...), made; its path.
std::string NewFolder(const std::string& parent, const std::string& stamp) {
    mkdir(parent.c_str(), 0777);
    std::string path = parent + "/" + stamp;
    for (int n = 2; Exists(path) && n < 100; n++)
        path = parent + "/" + stamp + " (" + std::to_string(n) + ")";
    mkdir(path.c_str(), 0777);
    return path;
}

// --- the screens (review, backup/restore) -------------------------------------------------------

enum Modal { kNone, kReview, kRestorePick, kRestoreConfirm };

struct State {
    Modal modal = kNone;
    int page = kReviewStars;
    Session session;
    const uint32_t* icon = nullptr;
    std::string detail;
    int stars = 3;
    std::string comment;
    bool remote = false;
    bool keyboard_failed = false;
    // Restore: the drive, its backups (newest first) and the one chosen.
    std::string usb;
    std::vector<std::string> backups;
    int pick = 0;
} g;

void ShowMessage(const char* heading, const std::string& text, const char* cross, const char* circle,
                 const char* arrows) {
    Ps4ReviewView v{};
    v.page = kReviewMessage;
    v.title = "";
    v.heading = heading;
    v.text = text.c_str();
    v.cross = cross;
    v.circle = circle;
    v.arrows = arrows;
    v.comment = "";
    v.detail = "";
    ps4_review_show(&v);
}

void ShowReview() {
    Ps4ReviewView v{};
    v.page = g.page;
    v.title = g.session.title.c_str();
    v.icon = g.icon;
    v.detail = g.detail.c_str();
    v.crashed = g.session.Crashed();
    v.stars = g.stars;
    v.comment = g.comment.c_str();
    v.text = g.keyboard_failed ? N_("The keyboard couldn't open: the review is saved without a comment.") : "";
    ps4_review_show(&v);
}

void CloseScreen() {
    g.modal = kNone;
    ps4_review_show(nullptr);
}

void FinishReview(int stars, const char* note) {
    WriteReview(g.session, stars, g.comment, note);
    remove(kMarker);
    CloseScreen();
    ps4_launcher_toast(stars >= 0 ? N_("Thanks! Review saved in the tester folder") : N_("Review skipped - the log is saved"));
}

void ShowRestore() {
    if (g.modal == kRestorePick) {
        const std::string text = TrF("Backup {} of {}:  {}", g.pick + 1, int(g.backups.size()), g.backups[size_t(g.pick)]) +
                                 (g.pick == 0 ? std::string("  ") + Tr("(newest)") : std::string()) + "\n\n" +
                                 TrF("On {}. Choose with Left / Right.", g.usb);
        ShowMessage(N_("Restore saves from USB"), text, N_("Choose"), N_("Cancel"), N_("Backup"));
    } else {
        std::string text = TrF("Restore the saves from {}? Saves with the same name are replaced.\n\nYour current saves "
                               "are copied to save-backup-before-restore first, so nothing is lost.", g.backups[size_t(g.pick)]);
        ShowMessage(N_("Are you sure?"), text, N_("Restore"), N_("Cancel"), nullptr);
    }
}

void DoRestore() {
    const std::string from = g.usb + "/Omni-Station-saves/" + g.backups[size_t(g.pick)];
    ShowMessage(N_("Restoring saves..."), N_("Copying your current saves to a safety folder, then the backup. Please wait."),
                nullptr, nullptr, nullptr);
    // 1. The safety copy of what is there now.
    const std::string safety = NewFolder(kBeforeRestore, FolderStamp(long(time(nullptr))));
    CopyStats before;
    if (IsDir(kUserSaves))
        CopyTree(kUserSaves, safety + "/user-save", before);
    if (IsDir(kProfiles))
        CopyTree(kProfiles, safety + "/profiles", before);
    char line[400];
    snprintf(line, sizeof(line), "saves: safety copy before restore: %d files, %lld KiB, %d failed -> %s", before.files,
             before.bytes / 1024, before.failed, safety.c_str());
    TesterTrace(line);
    CloseScreen();
    if (before.failed > 0) {
        ps4_launcher_toast(N_("Restore stopped: the safety copy of your saves failed. Nothing was changed."));
        return;
    }
    // 2. The backup over the saves (files replaced, nothing removed). The profile list only if
    // there is none (a fresh install): with one, its users keep theirs.
    CopyStats st;
    mkdir("/data/switch-emu/nand", 0777);
    mkdir("/data/switch-emu/nand/user", 0777);
    CopyTree(from + "/user-save", kUserSaves, st);
    const bool profiles = IsDir(from + "/profiles") && !Exists(kProfilesFile);
    if (profiles) {
        mkdir("/data/switch-emu/nand/system", 0777);
        mkdir("/data/switch-emu/nand/system/save", 0777);
        CopyTree(from + "/profiles", kProfiles, st);
    }
    snprintf(line, sizeof(line), "saves: restored %s: %d files, %lld KiB, %d failed, profiles %s", from.c_str(),
             st.files, st.bytes / 1024, st.failed, profiles ? "restored" : "kept");
    TesterTrace(line);
    if (st.failed)
        snprintf(line, sizeof(line), "%s", TrF("Restore incomplete: {} files copied, {} failed", st.files, st.failed).c_str());
    else
        snprintf(line, sizeof(line), "%s", (st.files == 1 ? TrF("Saves restored ({} file)", st.files)
                                                          : TrF("Saves restored ({} files)", st.files)).c_str());
    ps4_launcher_toast(line);
}

} // namespace tester

extern "C" {

bool ps4_tester_enabled() {
    return tester::Enabled();
}

void ps4_tester_set_enabled(bool on) {
    using namespace tester;
    if (on)
        remove(kOffFile);
    else if (FILE* f = fopen(kOffFile, "w"))
        fclose(f);
    g_enabled = on ? 1 : 0;
    TesterTrace(on ? "tester: tester mode turned on" : "tester: tester mode turned off (tester-mode-off)");
}

const char* ps4_tester_prepare_review(bool remote) {
    using namespace tester;
    Session s;
    if (!ReadMarker(s))
        return nullptr;
    const bool clean = s.end != 0;
    CollectPart(s, clean);
    if (!Enabled()) { // turned off since: keep what there is, no screen
        WriteReview(s, -1, "", "tester mode was turned off");
        remove(kMarker);
        return nullptr;
    }
    g = State{};
    g.session = s;
    g.remote = remote;
    g.modal = kReview;
    g.page = kReviewStars;
    g.stars = clean ? 3 : 0;
    const long length = clean ? s.end - s.start : (s.last_seen > s.start ? s.last_seen - s.start : -1);
    g.detail = length >= 0 ? (clean ? TrF("Played for {}", Duration(length)) : TrF("Played for about {}", Duration(length)))
                           : std::string(Tr("Played"));
    g.detail += "  -  " + TrF("started {}", ShowTime(s.start));
    TesterTrace(std::string("tester: review due for ") + s.name + (clean ? "" : " (crashed)"));
    static std::string file;
    file = s.file;
    return file.c_str();
}

void ps4_tester_show_review(const uint32_t* icon) {
    using namespace tester;
    if (g.modal != kReview)
        return;
    g.icon = icon;
    ShowReview();
}

bool ps4_tester_review_poll(uint32_t pressed) {
    using namespace tester;
    constexpr uint32_t kUp = 0x0010, kDown = 0x0040, kLeft = 0x0080, kRight = 0x0020, kCross = 0x4000,
                       kTriangle = 0x1000, kCircle = 0x2000;
    if (g.modal == kNone)
        return false;
    if (g.modal == kRestorePick || g.modal == kRestoreConfirm) {
        const int count = int(g.backups.size());
        if (g.modal == kRestorePick && (pressed & (kLeft | kRight | kUp | kDown))) {
            const int old = g.pick;
            if (pressed & (kLeft | kUp))
                g.pick = std::max(0, g.pick - 1);
            if (pressed & (kRight | kDown))
                g.pick = std::min(count - 1, g.pick + 1);
            if (g.pick != old) {
                ps4_sound_play(kSoundMove);
                ShowRestore();
            }
        } else if (pressed & kCircle) {
            ps4_sound_play(kSoundBack);
            if (g.modal == kRestoreConfirm) {
                g.modal = kRestorePick;
                ShowRestore();
            } else {
                CloseScreen();
            }
        } else if (pressed & kCross) {
            ps4_sound_play(kSoundConfirm);
            if (g.modal == kRestorePick) {
                g.modal = kRestoreConfirm;
                ShowRestore();
            } else {
                DoRestore();
            }
        }
        return true;
    }
    // The review.
    if (g.page == kReviewTyping) {
        bool ok = false;
        std::string text;
        if (KeyboardPoll(ok, text)) {
            if (ok)
                g.comment = text;
            g.page = kReviewConfirm;
            ShowReview();
        }
        return true;
    }
    const int old_stars = g.stars;
    if (pressed & (kLeft | kDown))
        g.stars = std::max(0, g.stars - 1);
    if (pressed & (kRight | kUp))
        g.stars = std::min(5, g.stars + 1);
    if (g.stars != old_stars) {
        ps4_sound_play(kSoundMove);
        ShowReview();
        return true;
    }
    if (g.page == kReviewStars && (pressed & kCircle)) {
        ps4_sound_play(kSoundBack);
        FinishReview(-1, "review skipped");
        return true;
    }
    if (g.page == kReviewConfirm && (pressed & kCircle)) { // back to the stars
        ps4_sound_play(kSoundBack);
        g.page = kReviewStars;
        ShowReview();
        return true;
    }
    const bool edit = g.page == kReviewConfirm && (pressed & kTriangle);
    if ((pressed & kCross) || edit) {
        ps4_sound_play(kSoundConfirm);
        if (g.page == kReviewConfirm && !edit) {
            FinishReview(g.stars, nullptr);
        } else if (g.stars == 5 && !edit) {
            FinishReview(5, nullptr);
        } else if (g.remote) { // a script can't type
            FinishReview(g.stars, nullptr);
        } else if (KeyboardOpen(g.comment)) {
            g.keyboard_failed = false;
            g.page = kReviewTyping;
            ShowReview();
        } else {
            g.keyboard_failed = true;
            g.page = kReviewConfirm;
            ShowReview();
        }
    }
    return true;
}

// Agent C's error page for the last session was closed (error_screen.h; weak there): the review
// (prepared before the page) says what happened. kind: "oom", "crash" or "freeze".
void ps4_tester_after_error(const char* kind, const char* /*game*/) {
    using namespace tester;
    if (g.modal != kReview || !kind || !kind[0])
        return;
    g.session.error = kind;
    WriteMarker(g.session);
    if (g.stars == 3 && g.page == kReviewStars)
        g.stars = 0;
    TesterTrace(std::string("tester: the review notes the error page (") + kind + ")");
    if (g.icon || !g.session.title.empty())
        ShowReview();
}

void ps4_tester_session_start(const char* file, const char* title) {
    using namespace tester;
    Session old;
    if (ReadMarker(old)) { // a review never given (remote testing started a game, or the app closed)
        CollectPart(old, old.end != 0);
        WriteReview(old, -1, "", "not reviewed: another game was started first");
        remove(kMarker);
    }
    g.modal = kNone;
    if (!Enabled())
        return;
    Session s;
    s.file = file ? file : "";
    s.title = title && title[0] ? title : s.file;
    s.folder = SafeName(s.title);
    s.start = long(time(nullptr));
    const std::string stamp = FileStamp(s.start) + " " + s.folder;
    s.name = stamp;
    for (int n = 2; n < 100 && (Exists(s.LogPath()) || Exists(s.ReviewPath())); n++)
        s.name = stamp + " (" + std::to_string(n) + ")";
    NoteLogSizes(s);
    WriteMarker(s);
    TesterTrace("tester: session " + s.name + " starts (log and review in " + s.Dir() + ")");
}

void ps4_tester_session_continue() {
    using namespace tester;
    Session s;
    if (!ReadMarker(s))
        return;
    CollectPart(s, s.end != 0);
    // A new part: the clean end was only a restart.
    s.end = 0;
    s.how.clear();
    s.collected = false;
    NoteLogSizes(s);
    WriteMarker(s);
    TesterTrace("tester: session " + s.name + " continues (part " + std::to_string(s.parts + 1) + ")");
}

void ps4_tester_session_end(const char* how) {
    using namespace tester;
    Session s;
    if (!ReadMarker(s) || s.end != 0 || s.collected)
        return;
    if (FILE* f = fopen(kMarker, "a")) {
        fprintf(f, "end=%ld %s\n", long(time(nullptr)), how ? how : "quit");
        fclose(f);
    }
    TesterTrace(std::string("tester: session ended cleanly (") + (how ? how : "quit") + ")");
}

void ps4_tester_copy_to_usb(char* msg, int size) {
    using namespace tester;
    if (!IsDir(kTesterDir)) {
        snprintf(msg, size_t(size), "%s", Tr("Nothing to copy yet: play a game in tester mode first"));
        return;
    }
    const std::string usb = UsbFor("Omni-Station-tester");
    if (usb.empty()) {
        snprintf(msg, size_t(size), "%s", Tr("No USB drive found. Use a FAT32 or exFAT USB drive in a front port, then try again."));
        return;
    }
    ShowMessage(N_("Copying to USB..."), TrF("Copying the tester folder to {}. Please wait.", usb + "/Omni-Station-tester"),
                nullptr, nullptr, nullptr);
    CopyStats st;
    CopyTree(kTesterDir, usb + "/Omni-Station-tester", st, "session.txt");
    CloseScreen();
    char line[300];
    snprintf(line, sizeof(line), "tester: copied to %s/Omni-Station-tester: %d files, %lld KiB, %d failed", usb.c_str(),
             st.files, st.bytes / 1024, st.failed);
    TesterTrace(line);
    if (st.failed)
        snprintf(msg, size_t(size), "%s", TrF("Copy incomplete: {} files copied, {} failed", st.files, st.failed).c_str());
    else
        snprintf(msg, size_t(size), "%s", (st.files == 1 ? TrF("Done: {} file copied to Omni-Station-tester on the USB drive", st.files)
                                                         : TrF("Done: {} files copied to Omni-Station-tester on the USB drive", st.files)).c_str());
}

void ps4_saves_backup_to_usb(char* msg, int size) {
    using namespace tester;
    if (!IsDir(kUserSaves)) {
        snprintf(msg, size_t(size), "%s", Tr("No saves yet - nothing to back up"));
        return;
    }
    const std::string usb = UsbFor("Omni-Station-saves");
    if (usb.empty()) {
        snprintf(msg, size_t(size), "%s", Tr("No USB drive found. Use a FAT32 or exFAT USB drive in a front port, then try again."));
        return;
    }
    const std::string stamp = FolderStamp(long(time(nullptr)));
    ShowMessage(N_("Backing up saves..."), TrF("Copying your saves to {}. Please wait.", usb + "/Omni-Station-saves/" + stamp),
                nullptr, nullptr, nullptr);
    const std::string to = NewFolder(usb + "/Omni-Station-saves", stamp);
    CopyStats st;
    CopyTree(kUserSaves, to + "/user-save", st);
    if (IsDir(kProfiles))
        CopyTree(kProfiles, to + "/profiles", st);
    if (FILE* f = fopen((to + "/backup-info.txt").c_str(), "w")) {
        fprintf(f, "Omni-Station save backup\nMade: %s\nBy: %s\nFiles: %d (%lld KiB)%s\n\n"
                   "user-save = nand/user/save, profiles = nand/system/save/8000000000000010 (the user list).\n"
                   "Restore with Settings > Saves > Restore saves from USB.\n",
                ShowTime(long(time(nullptr))).c_str(), ps4_dev_build_line(), st.files, st.bytes / 1024,
                st.failed ? ", SOME FILES FAILED" : "");
        fclose(f);
    }
    CloseScreen();
    char line[300];
    snprintf(line, sizeof(line), "saves: backup to %s: %d files, %lld KiB, %d failed", to.c_str(), st.files,
             st.bytes / 1024, st.failed);
    TesterTrace(line);
    if (st.failed)
        snprintf(msg, size_t(size), "%s", TrF("Backup incomplete: {} files copied, {} failed", st.files, st.failed).c_str());
    else
        snprintf(msg, size_t(size), "%s", TrF("Done: saves backed up to USB ({})", stamp).c_str());
}

void ps4_saves_restore_from_usb(char* msg, int size) {
    using namespace tester;
    msg[0] = 0;
    const std::string usb = UsbWith("Omni-Station-saves");
    if (usb.empty()) {
        snprintf(msg, size_t(size), "%s", Tr("No save backup found on a USB drive (Omni-Station-saves)"));
        return;
    }
    std::vector<std::string> backups;
    if (DIR* dir = opendir((usb + "/Omni-Station-saves").c_str())) {
        while (dirent* entry = readdir(dir)) {
            const std::string name = entry->d_name;
            if (name != "." && name != ".." && IsDir(usb + "/Omni-Station-saves/" + name + "/user-save"))
                backups.push_back(name);
        }
        closedir(dir);
    }
    if (backups.empty()) {
        snprintf(msg, size_t(size), "%s", Tr("No save backup found on the USB drive"));
        return;
    }
    std::sort(backups.rbegin(), backups.rend()); // newest first (the names are dates)
    g = State{};
    g.usb = usb;
    g.backups = backups;
    g.modal = kRestorePick;
    ShowRestore();
}

} // extern "C"

// 0.8.0 (agent G): the same keyboard for other screens (tester_mode.h).
extern "C" bool ps4_keyboard_open(const char* initial, const char16_t* title, const char16_t* placeholder, int max_len) {
    return tester::KeyboardOpen(initial ? initial : "", title, placeholder, max_len);
}
extern "C" void ps4_keyboard_close() {
#ifdef __OPENORBIS__
    if (tester::g_ime_running) {
        tester::sceImeDialogTerm();
        tester::g_ime_running = false;
        tester::TesterTrace("tester: keyboard closed by the launcher (stuck or gone)");
    }
#endif
}
extern "C" bool ps4_keyboard_poll(bool* ok, char* text, int size) {
    bool entered = false;
    std::string typed;
    if (!tester::KeyboardPoll(entered, typed))
        return false;
    *ok = entered;
    snprintf(text, size_t(size), "%s", typed.c_str());
    return true;
}
