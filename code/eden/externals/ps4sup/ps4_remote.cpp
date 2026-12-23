// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Remote testing: runs scripts a PC leaves in /data/switch-emu/remote/cmd.txt (over GoldHEN's FTP
// server), so tests run on the PS4 without anyone holding the controller. See ps4_remote.h and
// docs/DEVELOPMENT.md ("Remote testing") for the command language.
//
// One thread, started when the setting is first on, runs for the whole process (launcher and
// game alike). It checks cmd.txt once a second (a stat; the file is read once its size and time
// have stayed the same for a second, so a half-uploaded file isn't taken), moves an accepted
// script to active.txt and runs it line by line. Before each line its place goes to state.txt:
// commands that restart the app (launch from a game, restart, quit) leave the next line there,
// and the runner of the new process picks it up - after the game's first frame where one was
// started. Malformed lines and failed commands are noted in status.txt and skipped; a game that
// doesn't start or crashes ends the script.
//
// Dev builds (ps4_dev.h): while the launcher shows, a new usable /data/switch-emu/dev/eboot.bin
// (checked with cmd.txt, once a second) restarts the app into it - between script lines, so a
// script goes on in the new build. "update" does it on request, also from a game.

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <sys/stat.h>

#include "ps4_dev.h"
#include "ps4_remote.h"

extern "C" {
void ps4_boot_trace(const char* stage);
void ps4_launcher_toast(const char* text);
// stb_image_write, compiled into Eden (src/common/stb.cpp).
int stbi_write_png_to_func(void (*func)(void* context, void* data, int size), void* context, int w, int h, int comp,
                           const void* data, int stride_in_bytes);
}

namespace ps4remote {

constexpr const char* kRemoteDir = "/data/switch-emu/remote";
constexpr const char* kShotsDir = "/data/switch-emu/remote/shots";
constexpr const char* kCmdFile = "/data/switch-emu/remote/cmd.txt";
constexpr const char* kActiveFile = "/data/switch-emu/remote/active.txt";
constexpr const char* kStateFile = "/data/switch-emu/remote/state.txt";
constexpr const char* kStatusFile = "/data/switch-emu/remote/status.txt";
constexpr const char* kLogFile = "/data/switch-emu/remote/log.txt";
constexpr const char* kGamesDir = "/data/switch-emu/games/";
constexpr const char* kFlagDir = "/data/switch-emu/";
constexpr int kShotW = 1280, kShotH = 720;
constexpr double kBootTimeout = 300, kExecTimeout = 120;

// --- The command language (no system calls: tools/menu-test runs it on a PC) --------------------

enum Op { kOpNone, kOpId, kOpLaunch, kOpWait, kOpPress, kOpStick, kOpScreenshot, kOpFlag, kOpFlagText,
          kOpQuit, kOpRestart, kOpLog, kOpUpdate, kOpUi };

struct Command {
    Op op = kOpNone;
    std::string text; // id, file, screenshot/flag name, log text
    std::string body; // flagtext's contents
    uint32_t buttons = 0; // press: Switch buttons; ui: launcher buttons (OrbisPad bits)
    int ms = 0;
    int count = 1; // ui: how many presses
    double seconds = 0;
    int stick = 0; // 0 left, 1 right
    float x = 0, y = 0;
    bool on = false;
};

// Switch buttons by name, numbered as the virtual gamepad's (input_common/drivers/virtual_gamepad.h).
struct ButtonName {
    const char* name;
    int bit;
};
constexpr ButtonName kButtonNames[] = {
    {"A", 0},      {"B", 1},       {"X", 2},       {"Y", 3},       {"LSTICK", 4}, {"RSTICK", 5},
    {"L", 6},      {"R", 7},       {"ZL", 8},      {"ZR", 9},      {"PLUS", 10},  {"MINUS", 11},
    {"DLEFT", 12}, {"DUP", 13},    {"DRIGHT", 14}, {"DDOWN", 15},  {"LEFT", 12},  {"UP", 13},
    {"RIGHT", 14}, {"DOWN", 15},   {"L3", 4},      {"R3", 5},      {"START", 10}, {"SELECT", 11},
};

// Launcher buttons by name (OrbisPad bits, as ps4_menu.cpp reads them), for "ui".
constexpr ButtonName kUiButtonNames[] = {
    {"CROSS", 0x4000}, {"CIRCLE", 0x2000}, {"SQUARE", 0x8000}, {"TRIANGLE", 0x1000}, {"UP", 0x0010},
    {"DOWN", 0x0040},  {"LEFT", 0x0080},   {"RIGHT", 0x0020},  {"L1", 0x0400},       {"R1", 0x0800},
    {"L2", 0x0100},    {"R2", 0x0200},     {"OPTIONS", 0x0008},
};

std::string Upper(std::string s) {
    for (char& c : s)
        c = char(toupper(static_cast<unsigned char>(c)));
    return s;
}

std::string Trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && isspace(static_cast<unsigned char>(s[a])))
        a++;
    while (b > a && isspace(static_cast<unsigned char>(s[b - 1])))
        b--;
    return s.substr(a, b - a);
}

// Splits off the first word; rest: what follows it (trimmed).
std::string FirstWord(const std::string& line, std::string* rest) {
    const std::string t = Trim(line);
    size_t end = 0;
    while (end < t.size() && !isspace(static_cast<unsigned char>(t[end])))
        end++;
    if (rest)
        *rest = Trim(t.substr(end));
    return t.substr(0, end);
}

std::vector<std::string> Words(const std::string& s) {
    std::vector<std::string> out;
    std::string rest = s;
    for (;;) {
        std::string w = FirstWord(rest, &rest);
        if (w.empty())
            break;
        out.push_back(w);
    }
    return out;
}

bool ParseNumber(const std::string& s, double& out) {
    if (s.empty())
        return false;
    char* end = nullptr;
    out = strtod(s.c_str(), &end);
    return end && *end == 0 && out == out; // all of it, not NaN
}

bool ParseMs(const std::string& s, int& out) {
    double v = 0;
    if (!ParseNumber(s, v) || v < 1 || v > 60000)
        return false;
    out = int(v);
    return true;
}

// Screenshot and flag names: a plain file name.
bool SafeName(const std::string& s) {
    if (s.empty() || s.size() > 64 || s[0] == '.')
        return false;
    for (const char c : s)
        if (!isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_' && c != '.')
            return false;
    return true;
}

bool ParseButtons(const std::string& spec, uint32_t& mask, std::string& error) {
    mask = 0;
    size_t start = 0;
    while (start <= spec.size()) {
        size_t plus = spec.find('+', start);
        if (plus == std::string::npos)
            plus = spec.size();
        const std::string name = Upper(spec.substr(start, plus - start));
        int bit = -1;
        for (const ButtonName& b : kButtonNames)
            if (name == b.name)
                bit = b.bit;
        if (bit < 0) {
            error = "unknown button \"" + spec.substr(start, plus - start) + "\"";
            return false;
        }
        mask |= 1u << bit;
        start = plus + 1;
    }
    return mask != 0;
}

// "ui" buttons: one name or several joined by '+' (pressed together).
bool ParseUiButtons(const std::string& spec, uint32_t& mask, std::string& error) {
    mask = 0;
    size_t start = 0;
    while (start <= spec.size()) {
        size_t plus = spec.find('+', start);
        if (plus == std::string::npos)
            plus = spec.size();
        const std::string name = Upper(spec.substr(start, plus - start));
        int bit = 0;
        for (const ButtonName& b : kUiButtonNames)
            if (name == b.name)
                bit = b.bit;
        if (!bit) {
            error = "unknown launcher button \"" + spec.substr(start, plus - start) +
                    "\" (cross circle square triangle up down left right l1 r1 l2 r2 options)";
            return false;
        }
        mask |= uint32_t(bit);
        start = plus + 1;
    }
    return mask != 0;
}

// One line of a script. Blank lines and comments ('#' first) give kOpNone. False: malformed (error
// says why).
bool ParseLine(const std::string& raw, Command& out, std::string& error) {
    out = Command{};
    error.clear();
    std::string rest;
    const std::string word = FirstWord(raw, &rest);
    if (word.empty() || word[0] == '#')
        return true;
    const std::string op = Upper(word);
    const std::vector<std::string> args = Words(rest);
    const auto fail = [&](const std::string& why) {
        error = Trim(raw).substr(0, 80) + ": " + why;
        return false;
    };
    if (op == "ID") {
        if (args.size() != 1 || !SafeName(args[0]) || args[0].size() > 32)
            return fail("expected id <name or number>");
        out.op = kOpId;
        out.text = args[0];
    } else if (op == "LAUNCH") {
        if (rest.empty())
            return fail("expected launch <file name in /data/switch-emu/games>");
        if (rest.find('/') != std::string::npos || rest == "." || rest == "..")
            return fail("a file name only (no folders)");
        out.op = kOpLaunch;
        out.text = rest;
    } else if (op == "WAIT") {
        if (args.size() != 1 || !ParseNumber(args[0], out.seconds) || out.seconds < 0 || out.seconds > 3600)
            return fail("expected wait <seconds, 0..3600>");
        out.op = kOpWait;
    } else if (op == "PRESS") {
        if (args.empty() || args.size() > 2)
            return fail("expected press <button[+button...]> [hold ms]");
        std::string why;
        if (!ParseButtons(args[0], out.buttons, why))
            return fail(why.empty() ? "no button" : why);
        out.ms = 100;
        if (args.size() == 2 && !ParseMs(args[1], out.ms))
            return fail("hold time: 1..60000 ms");
        out.op = kOpPress;
    } else if (op == "UI") {
        if (args.empty() || args.size() > 2)
            return fail("expected ui <button> [count]");
        std::string why;
        if (!ParseUiButtons(args[0], out.buttons, why))
            return fail(why.empty() ? "no button" : why);
        double n = 1;
        if (args.size() == 2 && (!ParseNumber(args[1], n) || n < 1 || n > 50 || n != int(n)))
            return fail("ui: count 1..50");
        out.count = int(n);
        out.op = kOpUi;
    } else if (op == "STICK") {
        if (args.size() != 4)
            return fail("expected stick <left|right> <x> <y> <ms>");
        const std::string which = Upper(args[0]);
        if (which != "LEFT" && which != "RIGHT")
            return fail("stick: left or right");
        out.stick = which == "LEFT" ? 0 : 1;
        double x = 0, y = 0;
        if (!ParseNumber(args[1], x) || !ParseNumber(args[2], y) || x < -1 || x > 1 || y < -1 || y > 1)
            return fail("stick: x and y from -1 to 1");
        if (!ParseMs(args[3], out.ms))
            return fail("stick: time 1..60000 ms");
        out.x = float(x), out.y = float(y);
        out.op = kOpStick;
    } else if (op == "SCREENSHOT") {
        if (args.size() != 1 || !SafeName(args[0]))
            return fail("expected screenshot <name> (letters, digits, - _ .)");
        out.op = kOpScreenshot;
        out.text = args[0];
    } else if (op == "FLAG") {
        if (args.size() != 2 || !SafeName(args[0]))
            return fail("expected flag <name> on|off");
        const std::string v = Upper(args[1]);
        if (v != "ON" && v != "OFF")
            return fail("flag: on or off");
        out.op = kOpFlag;
        out.text = args[0];
        out.on = v == "ON";
    } else if (op == "FLAGTEXT") {
        std::string text;
        const std::string name = FirstWord(rest, &text);
        if (!SafeName(name))
            return fail("expected flagtext <name> <text>");
        out.op = kOpFlagText;
        out.text = name;
        for (size_t i = 0; i < text.size(); i++) { // "\n" for a line break
            if (text[i] == '\\' && i + 1 < text.size() && text[i + 1] == 'n') {
                out.body += '\n';
                i++;
            } else {
                out.body += text[i];
            }
        }
    } else if (op == "QUIT" || op == "RESTART" || op == "UPDATE") {
        if (!args.empty())
            return fail("takes nothing after it");
        out.op = op == "QUIT" ? kOpQuit : op == "RESTART" ? kOpRestart : kOpUpdate;
    } else if (op == "LOG") {
        out.op = kOpLog;
        out.text = rest;
    } else {
        return fail("unknown command \"" + word + "\"");
    }
    return true;
}

// The script's lines (CR and a UTF-8 BOM dropped) and its id ("" without an id line).
std::vector<std::string> SplitLines(const std::string& text) {
    std::vector<std::string> lines;
    std::string cur;
    size_t i = text.compare(0, 3, "\xEF\xBB\xBF") == 0 ? 3 : 0;
    for (; i < text.size(); i++) {
        if (text[i] == '\n') {
            lines.push_back(cur);
            cur.clear();
        } else if (text[i] != '\r') {
            cur += text[i];
        }
    }
    if (!cur.empty())
        lines.push_back(cur);
    return lines;
}

std::string ScriptId(const std::vector<std::string>& lines) {
    for (const std::string& line : lines) {
        Command c;
        std::string error;
        if (ParseLine(line, c, error) && c.op == kOpId)
            return c.text;
    }
    return "";
}

// After the app restarted with a script in progress: what its saved place means, given where the
// app is now. expect: "none" (the line ran in the launcher), "game" (it ran in a game - which is
// gone now), "boot" (a game was being started), "launcher" (going back to the launcher).
enum Resume { kResumeContinue, kResumeWaitBoot, kResumeWaitLauncher, kResumeFailBoot, kResumeFailGame };
Resume DecideResume(const std::string& expect, int context) {
    if (expect == "boot")
        return context == kRemoteLauncher ? kResumeFailBoot : kResumeWaitBoot;
    if (expect == "launcher")
        return context == kRemoteLauncher ? kResumeContinue : kResumeWaitLauncher;
    if (expect == "game")
        return kResumeFailGame;
    return kResumeContinue;
}

// Switch buttons as launcher buttons (OrbisPad bits): A confirms (Cross), B goes back (Circle),
// X = Triangle, Y = Square, L/R = L1/R1, PLUS = Options, the D-pad moves.
uint32_t MenuButtons(uint32_t switch_buttons) {
    static const struct {
        int bit;
        uint32_t pad;
    } kMap[] = {{0, 0x4000}, {1, 0x2000}, {2, 0x1000}, {3, 0x8000}, {6, 0x0400}, {7, 0x0800},
                {10, 0x0008}, {12, 0x0080}, {13, 0x0010}, {14, 0x0020}, {15, 0x0040}};
    uint32_t out = 0;
    for (const auto& m : kMap)
        if (switch_buttons & (1u << m.bit))
            out |= m.pad;
    return out;
}

// --- Shared with the launcher and the emulator -------------------------------------------------

std::atomic<bool> g_enabled{false}, g_thread_started{false};
std::atomic<int> g_context{kRemoteUnknown};
std::mutex g_launch_mutex;
std::string g_launch_file;
std::atomic<bool> g_launch_pending{false}, g_launch_failed{false};
std::atomic<uint32_t> g_menu_buttons{0};
std::atomic<Ps4RemoteInputFn> g_input{nullptr};
std::atomic<Ps4RemoteReadyFn> g_first_frame{nullptr};
std::atomic<int> g_exec{0};
std::atomic<bool> g_update_wanted{false}, g_update_failed{false};
std::atomic<bool> g_shot_wanted{false};
std::atomic<unsigned> g_shot_seq{0}, g_shot_done{0};
std::mutex g_shot_mutex;
std::vector<uint8_t> g_shot_rgb; // BGRA as the renderer gives it
int g_shot_w = 0, g_shot_h = 0;
bool g_shot_flip = false;

// --- The runner (its own thread) ---------------------------------------------------------------

void Sleep(int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

double Now() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void Trace(const std::string& text) {
    ps4_boot_trace(("remote: " + text).c_str());
}

std::string Stamp() {
    const time_t now = time(nullptr);
    char text[48];
    tm local{};
    if (localtime_r(&now, &local))
        strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", &local);
    else
        text[0] = 0;
    return std::string(text) + " (" + std::to_string(long(now)) + ")";
}

const char* ContextName(int c) {
    switch (c) {
    case kRemoteLauncher: return "launcher";
    case kRemoteBooting: return "booting";
    case kRemoteGame: return "game";
    default: return "starting";
    }
}

bool ReadFile(const char* path, std::string& out, size_t limit = 256 * 1024) {
    out.clear();
    FILE* f = fopen(path, "rb");
    if (!f)
        return false;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0 && out.size() < limit)
        out.append(buf, n);
    fclose(f);
    return true;
}

// Written whole to <path>.tmp, then renamed over it: a reader over FTP never sees half a file.
bool WriteFileAtomic(const char* path, const std::string& text) {
    const std::string tmp = std::string(path) + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f)
        return false;
    const bool ok = fwrite(text.data(), 1, text.size(), f) == text.size();
    fclose(f);
    if (!ok || rename(tmp.c_str(), path) != 0) {
        remove(tmp.c_str());
        return false;
    }
    return true;
}

void AppendLog(const std::string& text) {
    if (FILE* f = fopen(kLogFile, "a")) {
        fprintf(f, "%s  %s\n", Stamp().c_str(), text.c_str());
        fclose(f);
    }
}

struct Run {
    bool active = false;
    std::string id;
    std::vector<std::string> lines;
    int next = 0;                // the line to run next (0-based)
    std::string expect = "none"; // see DecideResume
    long started = 0;
    int errors = 0;
    std::string last_error;
    std::string current; // the line running now
    std::string state = "idle";
};

void SaveState(const Run& r) {
    std::string text = "active " + std::to_string(r.active ? 1 : 0) + "\nid " + r.id + "\nnext " +
                       std::to_string(r.next) + "\nexpect " + r.expect + "\nstarted " + std::to_string(r.started) +
                       "\nerrors " + std::to_string(r.errors) + "\nlasterror " + r.last_error + "\n";
    WriteFileAtomic(kStateFile, text);
}

bool LoadState(Run& r) {
    std::string text;
    if (!ReadFile(kStateFile, text))
        return false;
    for (const std::string& line : SplitLines(text)) {
        std::string value;
        const std::string key = FirstWord(line, &value);
        if (key == "active") r.active = value == "1";
        else if (key == "id") r.id = value;
        else if (key == "next") r.next = atoi(value.c_str());
        else if (key == "expect") r.expect = value;
        else if (key == "started") r.started = atol(value.c_str());
        else if (key == "errors") r.errors = atoi(value.c_str());
        else if (key == "lasterror") r.last_error = value;
    }
    if (!r.active)
        return true;
    std::string script;
    if (!ReadFile(kActiveFile, script)) {
        r.active = false;
        return true;
    }
    r.lines = SplitLines(script);
    if (r.next < 0 || r.next > int(r.lines.size()))
        r.next = int(r.lines.size());
    return true;
}

void WriteStatus(const Run& r) {
    char line_text[64];
    snprintf(line_text, sizeof(line_text), "%d of %d", std::min(r.next + 1, int(r.lines.size())), int(r.lines.size()));
    std::string text = "id " + (r.id.empty() ? std::string("-") : r.id) + "\nstate " + r.state + "\nline " +
                       line_text + "\ncommand " + (r.current.empty() ? std::string("-") : r.current) +
                       "\ncontext " + ContextName(g_context) + "\nstarted " +
                       (r.started ? std::to_string(r.started) : std::string("-")) + "\nupdated " + Stamp() +
                       "\nerrors " + std::to_string(r.errors) + "\nlast_error " +
                       (r.last_error.empty() ? std::string("-") : r.last_error) + "\nbuild " +
                       ps4_dev_build_line() + "\n";
    WriteFileAtomic(kStatusFile, text);
}

void NoteError(Run& r, int line, const std::string& why) {
    r.errors++;
    r.last_error = "line " + std::to_string(line + 1) + ": " + why;
    AppendLog("id " + r.id + " " + r.last_error);
    Trace("id " + r.id + " " + r.last_error);
}

void Finish(Run& r, const char* state) {
    r.active = false;
    r.state = state;
    r.current.clear();
    SaveState(r);
    WriteStatus(r);
    char text[160];
    snprintf(text, sizeof(text), "script %s %s (%d error%s)", r.id.c_str(), state, r.errors, r.errors == 1 ? "" : "s");
    AppendLog(text);
    Trace(text);
    if (g_context == kRemoteLauncher)
        ps4_launcher_toast((std::string("Remote test ") + r.id + ": " + state).c_str());
}

// cmd.txt, once its size and time have held for one check (a second): a complete upload.
struct Watch {
    bool seen = false;
    off_t size = 0;
    time_t mtime = 0;
    double next_check = 0;
};
Watch g_watch;

// Checks cmd.txt (at most once a second). A script with a new id replaces what runs (true).
bool PollCommandFile(Run& r) {
    const double now = Now();
    if (now < g_watch.next_check)
        return false;
    g_watch.next_check = now + 1.0;
    struct stat st;
    if (stat(kCmdFile, &st) != 0) {
        g_watch.seen = false;
        return false;
    }
    if (!g_watch.seen || st.st_size != g_watch.size || st.st_mtime != g_watch.mtime) {
        g_watch.seen = true, g_watch.size = st.st_size, g_watch.mtime = st.st_mtime;
        return false; // still arriving, perhaps: next second
    }
    g_watch.seen = false;
    std::string text;
    if (!ReadFile(kCmdFile, text))
        return false;
    const std::vector<std::string> lines = SplitLines(text);
    const std::string id = ScriptId(lines);
    const std::string done_name = std::string(kRemoteDir) + "/cmd-" + (id.empty() ? "bad" : id) + ".txt";
    if (id.empty()) {
        rename(kCmdFile, done_name.c_str());
        Run bad;
        bad.state = "error";
        bad.last_error = "cmd.txt has no \"id <name>\" line - not run (moved to cmd-bad.txt)";
        bad.errors = 1;
        WriteStatus(bad);
        AppendLog(bad.last_error);
        Trace(bad.last_error);
        return false;
    }
    if (id == r.id) {
        rename(kCmdFile, done_name.c_str());
        AppendLog("id " + id + " already run - ignored (use a new id)");
        Trace("id " + id + " already run - ignored");
        return false;
    }
    if (r.active) {
        r.state = "cancelled";
        r.current.clear();
        WriteStatus(r);
        AppendLog("script " + r.id + " cancelled at line " + std::to_string(r.next + 1) + " by script " + id);
    }
    // active.txt keeps the script for a restarted app; cmd.txt goes (the PC sees it was taken).
    if (rename(kCmdFile, kActiveFile) != 0) {
        WriteFileAtomic(kActiveFile, text);
        remove(kCmdFile);
    }
    r = Run{};
    r.active = true;
    r.id = id;
    r.lines = lines;
    r.started = long(time(nullptr));
    r.state = "running";
    SaveState(r);
    WriteStatus(r);
    char note[128];
    snprintf(note, sizeof(note), "script %s started (%d lines, app in the %s)", id.c_str(), int(lines.size()),
             ContextName(g_context));
    AppendLog(note);
    Trace(note);
    if (g_context == kRemoteLauncher)
        ps4_launcher_toast((std::string("Remote test ") + id + " started").c_str());
    return true;
}

// Waits up to `seconds` for done() (checked every 50 ms), watching for a new script once a second
// (false then; replaced set) and for the setting going off (waits it out).
enum WaitResult { kWaitDone, kWaitTimeout, kWaitReplaced };
template <typename Done>
WaitResult WaitFor(Run& r, double seconds, Done done) {
    const double end = Now() + seconds;
    for (;;) {
        if (done())
            return kWaitDone;
        if (Now() >= end)
            return kWaitTimeout;
        if (g_enabled && PollCommandFile(r))
            return kWaitReplaced;
        Sleep(std::max(1, std::min(50, int((end - Now()) * 1000))));
    }
}

void SendInput(uint32_t buttons, float lx, float ly, float rx, float ry) {
    if (Ps4RemoteInputFn input = g_input.load())
        input(buttons, lx, ly, rx, ry);
}

bool GameReady() {
    Ps4RemoteReadyFn ready = g_first_frame.load();
    return g_context == kRemoteGame && ready && ready();
}

bool SavePng(const std::string& path, const uint8_t* rgb, int w, int h) {
    const std::string tmp = path + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f)
        return false;
    const int ok = stbi_write_png_to_func(
        [](void* file, void* data, int size) { fwrite(data, 1, size_t(size), static_cast<FILE*>(file)); }, f, w, h, 3,
        rgb, w * 3);
    const bool closed = fclose(f) == 0;
    if (!ok || !closed || rename(tmp.c_str(), path.c_str()) != 0) {
        remove(tmp.c_str());
        return false;
    }
    return true;
}

// Asks the app to restart (the emulator's main loop does it: ps4_remote_exec_wanted), then waits
// for the process to end. Returns only if it didn't.
WaitResult RequestRestart(Run& r) {
    g_exec = 1;
    const WaitResult w = WaitFor(r, kExecTimeout, [] { return false; });
    g_exec = 0;
    return w;
}

enum Outcome { kOk, kFailed, kAbort, kReplaced };

Outcome Execute(Run& r, int i, const Command& c, std::string& error) {
    const int ctx = g_context;
    switch (c.op) {
    case kOpWait:
        return WaitFor(r, c.seconds, [] { return false; }) == kWaitReplaced ? kReplaced : kOk;
    case kOpLog:
        AppendLog("id " + r.id + " log: " + c.text);
        return kOk;
    case kOpFlag:
    case kOpFlagText: {
        const std::string path = std::string(kFlagDir) + c.text;
        struct stat st;
        if (stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
            error = c.text + " is a folder - not touched";
            return kFailed;
        }
        if (c.op == kOpFlag && !c.on) {
            remove(path.c_str());
            return kOk;
        }
        FILE* f = fopen(path.c_str(), "wb");
        if (!f) {
            error = "can't write " + path;
            return kFailed;
        }
        if (c.op == kOpFlagText && !c.body.empty())
            fprintf(f, "%s\n", c.body.c_str());
        fclose(f);
        return kOk;
    }
    case kOpPress:
        if (ctx == kRemoteLauncher) {
            g_menu_buttons.fetch_or(MenuButtons(c.buttons));
            return WaitFor(r, c.ms / 1000.0 + 0.1, [] { return false; }) == kWaitReplaced ? kReplaced : kOk;
        }
        if (ctx != kRemoteGame || !g_input.load()) {
            error = "press: no game running";
            return kFailed;
        } else {
            SendInput(c.buttons, 0, 0, 0, 0);
            const WaitResult w = WaitFor(r, c.ms / 1000.0, [] { return false; });
            SendInput(0, 0, 0, 0, 0);
            if (w == kWaitReplaced)
                return kReplaced;
            // A gap, so the next press of the same button is a new press (games read at 60 Hz).
            return WaitFor(r, 0.1, [] { return false; }) == kWaitReplaced ? kReplaced : kOk;
        }
    case kOpUi: {
        // Launcher presses: one per poll of the launcher's loop (ps4_remote_take_menu_buttons),
        // each taken before the next is offered, with a gap so the screen can redraw between them.
        if (ctx == kRemoteGame || ctx == kRemoteBooting) {
            error = "ui: a game is running, use press";
            return kFailed;
        }
        if (ctx != kRemoteLauncher) {
            error = "ui: the launcher isn't up yet";
            return kFailed;
        }
        const auto taken = [] { return g_menu_buttons.load() == 0; };
        int done = 0;
        for (; done < c.count; done++) {
            WaitResult w = WaitFor(r, 5, taken); // an earlier press still waiting
            if (w == kWaitDone) {
                g_menu_buttons.fetch_or(c.buttons);
                w = WaitFor(r, 5, taken);
            }
            if (w == kWaitReplaced)
                return kReplaced;
            if (w == kWaitTimeout || g_context != kRemoteLauncher) {
                g_menu_buttons = 0;
                error = "ui: the launcher didn't take press " + std::to_string(done + 1) + " of " +
                        std::to_string(c.count) + (g_context != kRemoteLauncher ? " (it left the launcher)" : " (busy?)");
                break;
            }
            if (WaitFor(r, 0.15, [] { return false; }) == kWaitReplaced)
                return kReplaced;
        }
        char note[160];
        snprintf(note, sizeof(note), "ui 0x%04x x%d: %d taken by the launcher", unsigned(c.buttons), c.count, done);
        Trace(note);
        AppendLog("id " + r.id + " " + note);
        return done == c.count ? kOk : kFailed;
    }
    case kOpStick: {
        if (ctx != kRemoteGame || !g_input.load()) {
            error = "stick: no game running";
            return kFailed;
        }
        const float lx = c.stick == 0 ? c.x : 0, ly = c.stick == 0 ? c.y : 0;
        const float rx = c.stick == 1 ? c.x : 0, ry = c.stick == 1 ? c.y : 0;
        SendInput(0, lx, ly, rx, ry);
        const WaitResult w = WaitFor(r, c.ms / 1000.0, [] { return false; });
        SendInput(0, 0, 0, 0, 0);
        return w == kWaitReplaced ? kReplaced : kOk;
    }
    case kOpScreenshot: {
        mkdir(kShotsDir, 0777);
        const std::string path = std::string(kShotsDir) + "/" + c.text + ".png";
        std::vector<uint8_t> rgb(size_t(kShotW) * kShotH * 3);
        const double t0 = Now();
        if (ctx != kRemoteGame && ps4_status_capture(rgb.data(), kShotW, kShotH, 2000)) {
            // the launcher (or the loading screen it draws)
        } else if (ctx == kRemoteGame) {
            const unsigned seq = ++g_shot_seq;
            g_shot_wanted = true;
            const WaitResult w = WaitFor(r, 10, [seq] { return g_shot_done.load() == seq; });
            g_shot_wanted = false;
            if (w == kWaitReplaced)
                return kReplaced;
            if (w == kWaitTimeout) {
                error = "screenshot: no frame from the game within 10 s (paused, Home menu, or no graphics?)";
                return kFailed;
            }
            std::lock_guard lock{g_shot_mutex};
            if (g_shot_w != kShotW || g_shot_h != kShotH || g_shot_rgb.size() != size_t(kShotW) * kShotH * 4) {
                error = "screenshot: unexpected picture size";
                return kFailed;
            }
            for (int y = 0; y < kShotH; y++) { // BGRA -> RGB
                const uint8_t* src = g_shot_rgb.data() + size_t(g_shot_flip ? kShotH - 1 - y : y) * kShotW * 4;
                uint8_t* dst = rgb.data() + size_t(y) * kShotW * 3;
                for (int x = 0; x < kShotW; x++)
                    dst[x * 3] = src[x * 4 + 2], dst[x * 3 + 1] = src[x * 4 + 1], dst[x * 3 + 2] = src[x * 4];
            }
            std::vector<uint8_t>().swap(g_shot_rgb);
        } else {
            error = "screenshot: nothing on screen to capture yet";
            return kFailed;
        }
        const double t1 = Now();
        if (!SavePng(path, rgb.data(), kShotW, kShotH)) {
            error = "screenshot: can't write " + path;
            return kFailed;
        }
        char note[200];
        snprintf(note, sizeof(note), "screenshot %s.png (%s): captured in %.0f ms, saved in %.0f ms", c.text.c_str(),
                 ctx == kRemoteGame ? "game" : "launcher", (t1 - t0) * 1000, (Now() - t1) * 1000);
        Trace(note);
        return kOk;
    }
    case kOpLaunch: {
        struct stat st;
        const std::string path = std::string(kGamesDir) + c.text;
        if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
            error = "launch: no file \"" + c.text + "\" in /data/switch-emu/games";
            return kFailed;
        }
        if (ctx == kRemoteGame || ctx == kRemoteBooting) {
            // From a game: back to the launcher first; this line runs again there.
            r.next = i, r.expect = "launcher";
            SaveState(r);
            AppendLog("id " + r.id + " line " + std::to_string(i + 1) + ": leaving the game to launch " + c.text);
            const WaitResult w = RequestRestart(r);
            if (w == kWaitReplaced)
                return kReplaced;
            r.expect = "none";
            error = "launch: the app didn't restart";
            return kFailed;
        }
        if (ctx != kRemoteLauncher) {
            error = "launch: the launcher isn't up";
            return kFailed;
        }
        r.next = i + 1, r.expect = "boot";
        SaveState(r);
        {
            std::lock_guard lock{g_launch_mutex};
            g_launch_file = c.text;
        }
        g_launch_failed = false;
        g_launch_pending = true;
        WaitResult w = WaitFor(r, 10, [] { return g_launch_failed.load() || g_context != kRemoteLauncher; });
        if (w != kWaitDone || g_launch_failed) {
            g_launch_pending = false;
            if (w == kWaitReplaced)
                return kReplaced;
            r.expect = "none";
            error = g_launch_failed ? "launch: the launcher doesn't list \"" + c.text + "\" as a game"
                                    : "launch: the launcher didn't respond";
            return kFailed;
        }
        w = WaitFor(r, kBootTimeout, GameReady);
        if (w == kWaitReplaced)
            return kReplaced;
        if (w == kWaitTimeout) {
            error = "launch: no picture from the game after 300 s";
            return kAbort;
        }
        r.expect = "game";
        return kOk;
    }
    case kOpUpdate: {
        // A dev build that's still arriving: up to 30 s for it to be complete.
        int state = 0;
        const WaitResult ready = WaitFor(r, 30, [&state] { return (state = ps4_dev_update_state()) != 0; });
        if (ready == kWaitReplaced)
            return kReplaced;
        if (state == 0) {
            error = "update: no usable /data/switch-emu/dev/eboot.bin (missing, incomplete, set aside or skipped - "
                    "see Settings > Tools > Dev build and boot-trace.log)";
            return kFailed;
        }
        if (state == 2) {
            AppendLog("id " + r.id + " update: already running " + ps4_dev_build_line());
            return kOk;
        }
        if (ctx == kRemoteLauncher) {
            r.next = i + 1, r.expect = "launcher";
            SaveState(r);
            g_update_failed = false;
            g_update_wanted = true;
            const WaitResult w = WaitFor(r, kExecTimeout, [] { return g_update_failed.load(); });
            g_update_wanted = false;
            if (w == kWaitReplaced)
                return kReplaced;
            r.expect = "none";
            error = g_update_failed ? "update: the dev build couldn't be started (see boot-trace.log)"
                                    : "update: the app didn't restart";
            return kFailed;
        }
        if (ctx != kRemoteGame && ctx != kRemoteBooting) {
            error = "the app is still starting";
            return kFailed;
        }
        // From a game: back to the launcher, which restarts into the dev build (ps4_exec_self).
        r.next = i + 1, r.expect = "launcher";
        SaveState(r);
        const WaitResult w = RequestRestart(r);
        if (w == kWaitReplaced)
            return kReplaced;
        r.expect = "none";
        error = "the app didn't restart";
        return kFailed;
    }
    case kOpRestart:
    case kOpQuit: {
        if (ctx == kRemoteLauncher) {
            if (c.op == kOpQuit)
                return kOk; // already there
            error = "restart: no game running";
            return kFailed;
        }
        if (ctx != kRemoteGame && ctx != kRemoteBooting) {
            error = "the app is still starting";
            return kFailed;
        }
        if (c.op == kOpRestart)
            if (FILE* f = fopen("/data/switch-emu/autostart", "w"))
                fclose(f);
        r.next = i + 1, r.expect = c.op == kOpRestart ? "boot" : "launcher";
        SaveState(r);
        const WaitResult w = RequestRestart(r);
        if (w == kWaitReplaced)
            return kReplaced;
        if (c.op == kOpRestart)
            remove("/data/switch-emu/autostart");
        r.expect = "none";
        error = "the app didn't restart";
        return kFailed;
    }
    default:
        return kOk;
    }
}

// Runs the next line of the script (or finishes it).
void Step(Run& r) {
    if (r.next >= int(r.lines.size())) {
        Finish(r, r.errors ? "error" : "done");
        return;
    }
    const int i = r.next;
    Command c;
    std::string error;
    if (!ParseLine(r.lines[size_t(i)], c, error)) {
        NoteError(r, i, error);
        r.next = i + 1;
        SaveState(r);
        WriteStatus(r);
        return;
    }
    if (c.op == kOpNone || c.op == kOpId) {
        r.next = i + 1;
        return;
    }
    r.current = Trim(r.lines[size_t(i)]);
    r.expect = g_context == kRemoteGame ? "game" : "none";
    r.state = "running";
    SaveState(r);
    WriteStatus(r);
    const Outcome o = Execute(r, i, c, error);
    if (o == kReplaced)
        return; // r is the new script now
    if (o == kOk) {
        AppendLog("id " + r.id + " line " + std::to_string(i + 1) + ": " + r.current + " -> ok");
    } else {
        NoteError(r, i, error);
    }
    r.next = i + 1;
    r.current.clear();
    if (o == kAbort) {
        Finish(r, "error");
        return;
    }
    SaveState(r);
    WriteStatus(r);
}

// The app (re)started with a script in progress: carry on, or say why it can't.
void ResumeAfterStart(Run& r) {
    const int ctx = g_context;
    const Resume what = DecideResume(r.expect, ctx);
    char note[160];
    snprintf(note, sizeof(note), "script %s resumes at line %d (expected %s, app in the %s)", r.id.c_str(),
             r.next + 1, r.expect.c_str(), ContextName(ctx));
    AppendLog(note);
    Trace(note);
    r.state = "running";
    WriteStatus(r);
    switch (what) {
    case kResumeContinue:
        break;
    case kResumeWaitBoot: {
        const WaitResult w = WaitFor(r, kBootTimeout, GameReady);
        if (w == kWaitTimeout) {
            NoteError(r, r.next - 1, "the game showed no picture within 300 s");
            Finish(r, "error");
        }
        break;
    }
    case kResumeWaitLauncher: {
        const WaitResult w = WaitFor(r, 60, [] { return g_context == kRemoteLauncher; });
        if (w == kWaitTimeout) {
            NoteError(r, r.next, "the launcher didn't come up");
            Finish(r, "error");
        }
        break;
    }
    case kResumeFailBoot:
        NoteError(r, r.next - 1, "the game didn't start (it failed to load or crashed - see logs/)");
        Finish(r, "error");
        break;
    case kResumeFailGame:
        NoteError(r, r.next, "the game exited or crashed while this line ran (see logs/)");
        r.next++;
        Finish(r, "error");
        break;
    }
    if (r.active)
        r.expect = "none";
}

// A new dev build while the launcher shows (once a second): restart into it. Between script lines
// (state.txt has the next one), so a script carries on in the new build.
double g_next_dev_check = 0;
void PollDevBuild() {
    const double now = Now();
    if (now < g_next_dev_check || g_context != kRemoteLauncher || g_update_wanted)
        return;
    g_next_dev_check = now + 1.0;
    if (!ps4_dev_update_ready())
        return;
    AppendLog("new dev build: restarting into it");
    Trace("new dev build in /data/switch-emu/dev: restarting into it");
    g_update_failed = false;
    g_update_wanted = true;
    // The launcher restarts the app (or says it couldn't, and the build is set aside).
    for (int waited = 0; waited < 30000 && !g_update_failed; waited += 50)
        Sleep(50);
    g_update_wanted = false;
}

void RunnerMain() {
    mkdir(kRemoteDir, 0777);
    mkdir(kShotsDir, 0777);
    Trace("runner started");
    // Where the app is (the launcher, or a game starting straight away) decides how to resume.
    for (int waited = 0; waited < 60000 && g_context == kRemoteUnknown; waited += 50)
        Sleep(50);
    Run r;
    LoadState(r);
    if (r.active) {
        while (!g_enabled)
            Sleep(250);
        ResumeAfterStart(r);
    } else {
        r.state = "idle";
        WriteStatus(r);
    }
    for (;;) {
        if (!g_enabled) { // off: nothing is checked
            Sleep(250);
            continue;
        }
        if (r.active) {
            if (!PollCommandFile(r))
                Step(r);
            if (r.active)
                PollDevBuild();
            continue;
        }
        PollCommandFile(r);
        PollDevBuild();
        Sleep(200);
    }
}

} // namespace ps4remote

extern "C" {

void ps4_remote_enable(bool on) {
    using namespace ps4remote;
    if (g_enabled.exchange(on) == on)
        return;
    Trace(on ? "remote testing on" : "remote testing off");
    if (on && !g_thread_started.exchange(true))
        std::thread(RunnerMain).detach();
}

void ps4_remote_set_context(int context) {
    ps4remote::g_context = context;
}

bool ps4_remote_take_launch(char* file, int size) {
    using namespace ps4remote;
    if (!g_launch_pending.load(std::memory_order_relaxed))
        return false;
    std::lock_guard lock{g_launch_mutex};
    if (!g_launch_pending.exchange(false))
        return false;
    snprintf(file, size_t(size), "%s", g_launch_file.c_str());
    return true;
}

void ps4_remote_launch_failed() {
    ps4remote::g_launch_failed = true;
}

bool ps4_remote_take_update() {
    using namespace ps4remote;
    return g_update_wanted.load(std::memory_order_relaxed) && g_update_wanted.exchange(false);
}

void ps4_remote_update_failed() {
    ps4remote::g_update_failed = true;
}

uint32_t ps4_remote_take_menu_buttons() {
    using namespace ps4remote;
    return g_menu_buttons.load(std::memory_order_relaxed) ? g_menu_buttons.exchange(0) : 0;
}

void ps4_remote_attach_game(Ps4RemoteInputFn input, Ps4RemoteReadyFn first_frame) {
    using namespace ps4remote;
    g_input = input;
    g_first_frame = first_frame;
    g_context = kRemoteGame;
}

int ps4_remote_exec_wanted() {
    return ps4remote::g_exec.load(std::memory_order_relaxed);
}

bool ps4_remote_screenshot_wanted(bool claim) {
    using namespace ps4remote;
    if (!g_shot_wanted.load(std::memory_order_relaxed))
        return false;
    return claim ? g_shot_wanted.exchange(false) : true;
}

void ps4_remote_screenshot_done(const uint8_t* bgra, int w, int h, bool flip_y) {
    using namespace ps4remote;
    if (!bgra || w <= 0 || h <= 0)
        return;
    {
        std::lock_guard lock{g_shot_mutex};
        g_shot_rgb.assign(bgra, bgra + size_t(w) * h * 4); // converted on the runner's thread
        g_shot_w = w, g_shot_h = h;
        g_shot_flip = flip_y;
    }
    g_shot_done = g_shot_seq.load();
}

} // extern "C"
