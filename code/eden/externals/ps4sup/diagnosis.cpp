// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 1.1.0 (agent BC): opt-in diagnosis reports - see diagnosis.h. tools/menu-test includes this file
// (g_diag_sync: the work runs on the caller's thread; file:// test URLs stand in for the network).

#include "diagnosis.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <dirent.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "ps4_dev.h"      // ps4_running_version
#include "ps4_launcher.h" // ps4_launcher_dialog, sounds
#include "ps4_text.h"
#include "ps4_username.h" // the profile name (scrubbed from reports)
#include "updater.h"      // ps4_http_post_json

extern "C" {
void ps4_boot_trace(const char* stage);
bool ps4_is_pro_console(); // stub.cpp
#ifdef __OPENORBIS__
int sceRandomGetRandomNumber(void* buf, size_t size);
int32_t sceUserServiceGetInitialUser(int32_t* user);
int32_t sceUserServiceGetUserName(int32_t user, char* name, size_t size);
int sceKernelGetModuleList(int* array, size_t size, size_t* available);
int sceKernelDlsym(int handle, const char* symbol, void** address);
#endif
}

namespace diag {

constexpr const char* kStateFile = "/data/switch-emu/diagnosis.txt";
constexpr const char* kDir = "/data/switch-emu/reports";
constexpr const char* kOffFlag = "/data/switch-emu/diagnosis-off";
constexpr const char* kTestUrlFile = "/data/switch-emu/diagnosis-test-url";
constexpr const char* kProbeOffFlag = "/data/switch-emu/diagnosis-model-probe-off";
constexpr const char* kProbeMarker = "/data/switch-emu/reports/model-probe-running";
constexpr const char* kPrevTrace = "/data/switch-emu/logs/boot-trace.prev.log";
constexpr const char* kCrashLog = "/data/switch-emu/logs/crash.log";
constexpr const char* kRemoteActive = "/data/switch-emu/remote/active.txt";
constexpr const char* kRemoteCmd = "/data/switch-emu/remote/cmd.txt";
constexpr const char* kUrl = "https://report.omni-station.com/v1/report";
constexpr int kMaxQueued = 8;                // reports waiting
constexpr long kMaxReportBytes = 16 * 1024;  // one report (the relay takes up to 24 KiB)
constexpr long kMaxQueueBytes = 96 * 1024;   // all of them
constexpr int kMaxTries = 5;                 // then a report is dropped
constexpr int kMaxSendsPerStart = 3;
constexpr int kTimeoutS = 8;                 // per step: resolve, connect, send, receive
constexpr int kTraceLines = 40;
constexpr size_t kMaxLine = 240;             // a trace line in a report is cut there
constexpr double kSlowFps = 15.0;
constexpr int kMinSlowSamples = 60;          // perf lines come every 5 s: 5 minutes of frames
constexpr uint32_t kCross = 0x4000, kCircle = 0x2000;

bool g_diag_sync = false; // tools/menu-test

void Trace(const std::string& text) {
    ps4_boot_trace(("diagnosis: " + text).c_str());
}

bool Exists(const char* path) {
    struct stat st;
    return stat(path, &st) == 0;
}

// --- the choice and the install ID (diagnosis.txt) -----------------------------------------------

struct State {
    int consent = -1;       // 1 yes, 0 no, -1 not chosen
    std::string install;    // 32 hex digits (Yes only)
    std::string last_trace; // "<size> <mtime>" of the last boot-trace.prev.log looked at
    bool probe_bad = false; // the model probe didn't come back once: never again
};

std::mutex g_mutex; // State and the files
State g_state;
bool g_loaded = false;

void LoadLocked() {
    if (g_loaded)
        return;
    g_loaded = true;
    g_state = State{};
    FILE* f = fopen(kStateFile, "r");
    if (!f)
        return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        char* value = strchr(line, ' ');
        if (!value)
            continue;
        *value++ = 0;
        if (strcmp(line, "consent") == 0)
            g_state.consent = strcmp(value, "yes") == 0 ? 1 : strcmp(value, "no") == 0 ? 0 : -1;
        else if (strcmp(line, "install") == 0 && strlen(value) == 32)
            g_state.install = value;
        else if (strcmp(line, "last-trace") == 0)
            g_state.last_trace = value;
        else if (strcmp(line, "probe-bad") == 0)
            g_state.probe_bad = atoi(value) != 0;
    }
    fclose(f);
}

// (written to a .tmp file and renamed over it: a start that ends mid-write keeps the old file)
void SaveLocked() {
    const std::string tmp = std::string(kStateFile) + ".tmp";
    FILE* f = fopen(tmp.c_str(), "w");
    if (!f)
        return;
    fprintf(f, "consent %s\n", g_state.consent == 1 ? "yes" : g_state.consent == 0 ? "no" : "unset");
    if (g_state.consent == 1) { // (No: only the choice is kept)
        if (!g_state.install.empty())
            fprintf(f, "install %s\n", g_state.install.c_str());
        if (!g_state.last_trace.empty())
            fprintf(f, "last-trace %s\n", g_state.last_trace.c_str());
        if (g_state.probe_bad)
            fprintf(f, "probe-bad 1\n");
    }
    const bool ok = fflush(f) == 0;
    fclose(f);
    if (!ok || rename(tmp.c_str(), kStateFile) != 0)
        remove(tmp.c_str());
}

bool RandomBytes(uint8_t* out, size_t n) {
#ifdef __OPENORBIS__
    return sceRandomGetRandomNumber(out, n) == 0;
#else
    FILE* f = fopen("/dev/urandom", "rb");
    if (!f)
        return false;
    const bool ok = fread(out, 1, n, f) == n;
    fclose(f);
    return ok;
#endif
}

std::string NewInstallId() {
    uint8_t b[16];
    if (!RandomBytes(b, sizeof(b))) { // (should not happen: time and address as a weak fallback)
        timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        uint64_t x = uint64_t(ts.tv_nsec) ^ (uint64_t(ts.tv_sec) << 20) ^ uint64_t(reinterpret_cast<uintptr_t>(&ts));
        for (size_t i = 0; i < sizeof(b); i++) {
            x ^= x << 13, x ^= x >> 7, x ^= x << 17;
            b[i] = uint8_t(x);
        }
    }
    static const char* d = "0123456789abcdef";
    std::string s;
    for (uint8_t v : b)
        s += d[v >> 4], s += d[v & 15];
    return s;
}

// The flag file diagnosis-off (stat once).
bool OffFlag() {
    static const bool off = [] {
        const bool v = Exists(kOffFlag);
        if (v)
            Trace("1.1.0 diagnosis-off: reports OFF (no popup, nothing written or sent)");
        return v;
    }();
    return off;
}

// The queue: report files, oldest first (names start with the time).
std::vector<std::string> QueuedFiles() {
    std::vector<std::string> out;
    DIR* d = opendir(kDir);
    if (!d)
        return out;
    while (dirent* e = readdir(d)) {
        const std::string name = e->d_name;
        if (name.size() > 5 && name[0] == 'r' && name.compare(name.size() - 5, 5, ".json") == 0)
            out.push_back(name);
    }
    closedir(d);
    std::sort(out.begin(), out.end());
    return out;
}

void DeleteQueueLocked() {
    int n = 0;
    for (const std::string& name : QueuedFiles())
        n += remove((std::string(kDir) + "/" + name).c_str()) == 0;
    remove(kProbeMarker);
    if (n)
        Trace("deleted " + std::to_string(n) + " queued report(s)");
}

// --- the PS4 model ---------------------------------------------------------------------------------

#ifdef __OPENORBIS__
void* FindSymbol(const char* name) {
    int handles[256];
    size_t count = 0;
    if (sceKernelGetModuleList(handles, sizeof(handles) / sizeof(handles[0]), &count) != 0)
        return nullptr;
    for (size_t i = 0; i < count && i < sizeof(handles) / sizeof(handles[0]); i++) {
        void* p = nullptr;
        if (sceKernelDlsym(handles[i], name, &p) == 0 && p)
            return p;
    }
    return nullptr;
}
#endif

// The model number's series digit from the system ("CUH-2216B" -> '2'), or 0. Only that digit is
// kept: the rest is never stored, traced or sent. Guarded: a marker file is written around the call,
// so if it ever takes the app down, the next start never tries again.
char ModelSeries() {
    static const bool probe_off = Exists(kProbeOffFlag);
    if (probe_off) {
        Trace("model: probe off (diagnosis-model-probe-off)");
        return 0;
    }
    {
        std::lock_guard lock(g_mutex);
        LoadLocked();
        if (Exists(kProbeMarker) && !g_state.probe_bad) {
            g_state.probe_bad = true; // the last probe never returned
            remove(kProbeMarker);
            SaveLocked();
        }
        if (g_state.probe_bad) {
            Trace("model: probe turned off (it didn't come back once)");
            return 0;
        }
    }
#ifdef __OPENORBIS__
    using GetModelFn = int (*)(char* buf, size_t size);
    const auto fn = reinterpret_cast<GetModelFn>(FindSymbol("sceKernelGetHwModelName"));
    if (!fn) {
        Trace("model: the system has no model name function (\"PS4\")");
        return 0;
    }
    mkdir(kDir, 0777);
    if (FILE* m = fopen(kProbeMarker, "w"))
        fclose(m);
    static char buf[1024]; // (more than the name needs, in case it writes more than it says)
    memset(buf, 0, sizeof(buf));
    const int rc = fn(buf, 64);
    remove(kProbeMarker);
    buf[sizeof(buf) - 1] = 0;
    char series = 0;
    for (size_t i = 0; i + 8 < sizeof(buf) && buf[i]; i++)
        if (strncmp(buf + i, "CUH-", 4) == 0 && isdigit((unsigned char)buf[i + 4]) && isdigit((unsigned char)buf[i + 5]) &&
            isdigit((unsigned char)buf[i + 6]) && isdigit((unsigned char)buf[i + 7])) {
            series = buf[i + 4];
            break;
        }
    memset(buf, 0, sizeof(buf));
    char line[96];
    snprintf(line, sizeof(line), "model: probe result %#x, %s", unsigned(rc),
             series ? (std::string("series ") + series + "xxx").c_str() : "no CUH-nnnn model number");
    Trace(line);
    return series;
#else
    return 0;
#endif
}

std::string ModelName() {
    if (ps4_is_pro_console())
        return "PS4 Pro";
    const char series = ModelSeries();
    if (series == '7')
        return "PS4 Pro";
    if (series == '2')
        return "PS4 Slim";
    return "PS4"; // CUH-1xxx (the original) or unknown
}

// --- scrubbing -------------------------------------------------------------------------------------

struct Names {
    std::vector<std::string> list; // the PS4 account's and the profile's name (never sent)
};
Names g_names;

std::string Lower(std::string s) {
    for (char& c : s)
        c = char(tolower((unsigned char)c));
    return s;
}

bool Alnum(char c) {
    return isalnum((unsigned char)c) || (unsigned char)c >= 0x80;
}

void AddName(const std::string& raw) {
    std::string n = raw;
    while (!n.empty() && n.back() == ' ')
        n.pop_back();
    while (!n.empty() && n.front() == ' ')
        n.erase(n.begin());
    const std::string l = Lower(n);
    if (n.size() < 2 || l == "eden" || l == "player" || l == "unknown" || l == "user")
        return; // (the defaults: not personal, and too common to cut out)
    if (std::find(g_names.list.begin(), g_names.list.end(), n) == g_names.list.end())
        g_names.list.push_back(n);
}

// Every case-insensitive occurrence of a name -> "<user>" (names of 3 bytes or less only as a word).
void ScrubNames(std::string& s) {
    for (const std::string& name : g_names.list) {
        const std::string ln = Lower(name);
        std::string ls = Lower(s);
        size_t at = 0;
        while ((at = ls.find(ln, at)) != std::string::npos) {
            const bool word = (at == 0 || !Alnum(s[at - 1])) && (at + ln.size() >= s.size() || !Alnum(s[at + ln.size()]));
            if (ln.size() <= 3 && !word) {
                at += ln.size();
                continue;
            }
            s.replace(at, ln.size(), "<user>");
            ls.replace(at, ln.size(), "<user>");
            at += 6;
        }
    }
}

bool IsHex(char c) {
    return isxdigit((unsigned char)c) != 0;
}

// IDs and addresses: IPv4 -> <ip>; MAC aa:bb:cc:dd:ee:ff -> <mac>; UUIDs and runs of 16+ hex digits
// (user, save, console IDs) -> <id>, except Switch title IDs (0100...) and 0x-prefixed numbers (code
// and memory addresses); /user/home/<id> -> /user/home/<id>.
void ScrubTokens(std::string& s) {
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        const bool start = i == 0 || !Alnum(s[i - 1]);
        if (start && s.compare(i, 11, "/user/home/") == 0) {
            out += "/user/home/<id>";
            i += 11;
            while (i < s.size() && s[i] != '/' && s[i] != ' ' && s[i] != '"')
                i++;
            continue;
        }
        if (start && isdigit((unsigned char)s[i])) { // IPv4: four dotted numbers 0-255
            size_t j = i;
            int parts = 0;
            bool ok = true;
            while (parts < 4) {
                size_t k = j;
                while (k < s.size() && isdigit((unsigned char)s[k]) && k - j < 4)
                    k++;
                if (k == j || k - j > 3 || atoi(s.substr(j, k - j).c_str()) > 255) {
                    ok = false;
                    break;
                }
                parts++;
                j = k;
                if (parts < 4) {
                    if (j < s.size() && s[j] == '.')
                        j++;
                    else {
                        ok = false;
                        break;
                    }
                }
            }
            if (ok && parts == 4 && (j >= s.size() || !Alnum(s[j]))) {
                out += "<ip>";
                i = j;
                continue;
            }
        }
        if (start && IsHex(s[i])) {
            // MAC: six hex pairs with ':' or '-'
            if (i + 17 <= s.size()) {
                bool mac = true;
                const char sep = s[i + 2];
                for (int p = 0; p < 6 && mac; p++) {
                    mac = IsHex(s[i + p * 3]) && IsHex(s[i + p * 3 + 1]);
                    if (p < 5)
                        mac = mac && s[i + p * 3 + 2] == sep && (sep == ':' || sep == '-');
                }
                if (mac && (i + 17 >= s.size() || !Alnum(s[i + 17]))) {
                    out += "<mac>";
                    i += 17;
                    continue;
                }
            }
            // a run of hex digits and '-' (UUIDs)
            size_t j = i, digits = 0;
            while (j < s.size() && (IsHex(s[j]) || s[j] == '-')) {
                digits += IsHex(s[j]);
                j++;
            }
            while (j > i && s[j - 1] == '-')
                j--;
            // ("0x..." never gets here: the run stops at the 'x', and the rest is skipped as a word)
            const bool after_ok = j >= s.size() || !Alnum(s[j]);
            const std::string tok = s.substr(i, j - i);
            const bool title_id = tok.size() == 16 && digits == 16 && tok.compare(0, 2, "01") == 0;
            if (after_ok && digits >= 16 && !title_id) {
                out += "<id>";
                i = j;
                continue;
            }
            out.append(s, i, j - i);
            i = j;
            continue;
        }
        // skip over a whole word (so a hex run inside a word, e.g. after "0x", is left alone)
        if (Alnum(s[i])) {
            size_t j = i;
            while (j < s.size() && Alnum(s[j]))
                j++;
            out.append(s, i, j - i);
            i = j;
            continue;
        }
        out += s[i++];
    }
    s.swap(out);
}

// A trace line for a report: lines about the user removed, names and IDs cut out, at most kMaxLine.
std::string ScrubLine(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
        s.pop_back();
    const std::string l = Lower(s);
    if (l.find("username") != std::string::npos || l.find("user name") != std::string::npos ||
        l.find("profile name") != std::string::npos || l.find("saves: user") != std::string::npos ||
        l.find("psn") != std::string::npos || l.find("account") != std::string::npos ||
        l.find("tester id") != std::string::npos || l.find("@") != std::string::npos)
        return "[line removed]";
    ScrubNames(s);
    ScrubTokens(s);
    if (s.size() > kMaxLine) {
        size_t cut = kMaxLine;
        while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80) // (not inside a UTF-8 character)
            cut--;
        s = s.substr(0, cut) + "...";
    }
    return s;
}

// --- reading the last run --------------------------------------------------------------------------

struct LastRun {
    bool game = false;
    std::string title_id, version, title;
    bool crashed = false;
    int fps_samples = 0;
    double fps_sum = 0;
    std::deque<std::string> tail;
    double AvgFps() const { return fps_samples ? fps_sum / fps_samples : 0.0; }
};

// "diagnosis: game <16 hex> version <v> title <name>" (yuzu.cpp, after a game loaded).
void ParseGameLine(const char* p, LastRun& run) {
    const char* g = strstr(p, "diagnosis: game ");
    if (!g)
        return;
    std::string rest = g + 16;
    while (!rest.empty() && (rest.back() == '\n' || rest.back() == '\r'))
        rest.pop_back();
    const size_t v = rest.find(" version ");
    const size_t t = rest.find(" title ");
    if (v == std::string::npos || t == std::string::npos || t < v)
        return;
    run.game = true;
    run.title_id = rest.substr(0, std::min<size_t>(v, 16));
    run.version = rest.substr(v + 9, std::min<size_t>(t - v - 9, 32));
    run.title = rest.substr(t + 7, 120);
}

LastRun ReadLastRun(FILE* in) {
    LastRun run;
    static char line[4096];
    while (fgets(line, sizeof(line), in)) {
        if (strstr(line, "diagnosis: game ")) {
            // (a game started again in the same process, e.g. a sub-program: the newest counts)
            const LastRun keep = run;
            run = LastRun{};
            run.tail = keep.tail;
            ParseGameLine(line, run);
        }
        if (const char* p = strstr(line, "perf: game ")) {
            const double fps = strtod(p + 11, nullptr);
            if (fps > 0.5) // frames on screen (not loading)
                run.fps_samples++, run.fps_sum += fps;
        }
        // crashlog.cpp writes these raw into the trace when the app goes down
        if (strncmp(line, "crashed (see crash.log)", 23) == 0 || strncmp(line, "uncaught exception", 18) == 0 ||
            strncmp(line, "std::terminate called", 21) == 0)
            run.crashed = true;
        run.tail.emplace_back(line);
        if (run.tail.size() > size_t(kTraceLines))
            run.tail.pop_front();
    }
    return run;
}

// crash.log's last entry ("=== ..." blocks): the header, the rip line and the code addresses (no
// registers); an "uncaught exception" entry right before a SIGABRT one is kept too.
std::string CrashSummary() {
    FILE* f = fopen(kCrashLog, "rb");
    if (!f)
        return "";
    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    const long from = size > 24 * 1024 ? size - 24 * 1024 : 0;
    fseek(f, from, SEEK_SET);
    std::string text(size_t(size - from), '\0');
    text.resize(fread(&text[0], 1, text.size(), f));
    fclose(f);
    std::vector<std::string> blocks;
    size_t at = 0;
    while ((at = text.find("\n=== ", at)) != std::string::npos) {
        const size_t next = text.find("\n=== ", at + 1);
        blocks.push_back(text.substr(at + 1, next == std::string::npos ? std::string::npos : next - at - 1));
        at += 1;
    }
    if (blocks.empty())
        return "";
    std::vector<std::string> use{blocks.back()};
    if (blocks.size() >= 2 && blocks.back().compare(0, 12, "=== signal 6") == 0 &&
        (blocks[blocks.size() - 2].compare(0, 22, "=== uncaught exception") == 0 ||
         blocks[blocks.size() - 2].compare(0, 25, "=== std::terminate called") == 0))
        use.insert(use.begin(), blocks[blocks.size() - 2]);
    std::string out;
    for (const std::string& b : use) {
        size_t p = 0;
        int addresses = 0;
        while (p < b.size()) {
            size_t eol = b.find('\n', p);
            if (eol == std::string::npos)
                eol = b.size();
            const std::string l = b.substr(p, eol - p);
            p = eol + 1;
            const bool keep = l.compare(0, 4, "=== ") == 0 || l.compare(0, 4, "rip ") == 0 ||
                              l.compare(0, 29, "code addresses on the stack (") == 0 ||
                              (l.compare(0, 6, "  [rsp") == 0 && addresses++ < 24);
            if (keep)
                out += ScrubLine(l) + "\n";
        }
    }
    if (out.size() > 4096)
        out = out.substr(0, 4096);
    return out;
}

// --- JSON ------------------------------------------------------------------------------------------

std::string JsonString(const std::string& s) {
    std::string out = "\"";
    for (const char ch : s) {
        const unsigned char c = (unsigned char)ch;
        if (c == '"')
            out += "\\\"";
        else if (c == '\\')
            out += "\\\\";
        else if (c == '\n')
            out += "\\n";
        else if (c == '\t')
            out += "\\t";
        else if (c < 0x20 || c == 0x7f) {
            char u[8];
            snprintf(u, sizeof(u), "\\u%04x", c);
            out += u;
        } else
            out += ch;
    }
    return out + "\"";
}

std::string Printable(const std::string& s, size_t max) {
    std::string out;
    for (const char c : s)
        if ((unsigned char)c >= 0x20 && c != 0x7f)
            out += c;
    if (out.size() > max)
        out.resize(max);
    while (!out.empty() && out.back() == ' ')
        out.pop_back();
    return out;
}

std::string BuildReport(const LastRun& run, const std::string& install, const std::string& model) {
    std::string trace;
    for (const std::string& l : run.tail)
        trace += ScrubLine(l) + "\n";
    const std::string crash = run.crashed ? CrashSummary() : "";
    char fps[32];
    snprintf(fps, sizeof(fps), "%.1f", run.AvgFps());
    const char* app = ps4_running_version();
    std::string title = Printable(run.title, 100);
    ScrubNames(title);
    std::string json = "{\n";
    json += "  \"v\": 1,\n";
    json += "  \"install_id\": " + JsonString(install) + ",\n";
    json += std::string("  \"kind\": \"") + (run.crashed ? "crash" : "slow") + "\",\n";
    json += "  \"model\": " + JsonString(model) + ",\n";
    json += "  \"game\": " + JsonString(title.empty() ? "Unknown game" : title) + ",\n";
    json += "  \"title_id\": " + JsonString(Printable(run.title_id, 16)) + ",\n";
    json += "  \"game_version\": " + JsonString(Printable(run.version, 32)) + ",\n";
    json += "  \"app_version\": " + JsonString(Printable(app && app[0] ? app : "unknown", 40)) + ",\n";
    json += std::string("  \"avg_fps\": ") + fps + ",\n";
    json += "  \"minutes\": " + std::to_string(run.fps_samples * 5 / 60) + ",\n";
    json += "  \"crash\": " + JsonString(crash) + ",\n";
    // (cut from the oldest end until the report fits)
    std::string end = "\n}\n";
    while (json.size() + trace.size() + 16 + end.size() > size_t(kMaxReportBytes) && !trace.empty()) {
        const size_t eol = trace.find('\n');
        trace.erase(0, eol == std::string::npos ? trace.size() : eol + 1);
    }
    json += "  \"trace\": " + JsonString(trace) + end;
    return json;
}

// Oldest first out until the queue fits.
void TrimQueueLocked() {
    std::vector<std::string> files = QueuedFiles();
    long total = 0;
    std::vector<long> sizes;
    for (const std::string& name : files) {
        struct stat st;
        const long sz = stat((std::string(kDir) + "/" + name).c_str(), &st) == 0 ? long(st.st_size) : 0;
        sizes.push_back(sz);
        total += sz;
    }
    size_t first = 0;
    while (first < files.size() && (int(files.size() - first) > kMaxQueued || total > kMaxQueueBytes)) {
        remove((std::string(kDir) + "/" + files[first]).c_str());
        Trace("queue full: dropped " + files[first]);
        total -= sizes[first];
        first++;
    }
}

// A report from the last run, if it was a game that crashed or ran slowly.
void QueueFromLastRun() {
    struct stat st;
    if (stat(kPrevTrace, &st) != 0) {
        Trace("no last run to look at");
        return;
    }
    const std::string key = std::to_string((long long)st.st_size) + " " + std::to_string((long long)st.st_mtime);
    {
        std::lock_guard lock(g_mutex);
        LoadLocked();
        if (g_state.consent != 1)
            return;
        if (g_state.last_trace == key) {
            Trace("last run already looked at");
            return;
        }
        g_state.last_trace = key;
        SaveLocked();
    }
    FILE* in = fopen(kPrevTrace, "r");
    if (!in)
        return;
    const LastRun run = ReadLastRun(in);
    fclose(in);
    if (!run.game) {
        Trace("the last run wasn't a game: no report");
        return;
    }
    const bool slow = run.fps_samples >= kMinSlowSamples && run.AvgFps() < kSlowFps;
    char line[200];
    snprintf(line, sizeof(line), "last run: a game, %s, average %.1f fps over %d min of frames", run.crashed ? "crashed" : "no crash",
             run.AvgFps(), run.fps_samples * 5 / 60);
    if (!run.crashed && !slow) {
        Trace(std::string(line) + ": no report");
        return;
    }
    const std::string model = ModelName();
    std::lock_guard lock(g_mutex);
    LoadLocked();
    if (g_state.consent != 1) // (switched to No meanwhile)
        return;
    if (g_state.install.empty()) {
        g_state.install = NewInstallId();
        SaveLocked();
    }
    const std::string json = BuildReport(run, g_state.install, model);
    mkdir(kDir, 0777);
    uint8_t r[2] = {};
    RandomBytes(r, 2);
    char name[64];
    snprintf(name, sizeof(name), "r%010lld-%02x%02x.t0.json", (long long)time(nullptr), r[0], r[1]);
    const std::string path = std::string(kDir) + "/" + name;
    FILE* f = fopen(path.c_str(), "w");
    if (!f) {
        Trace(std::string(line) + ": couldn't write the report");
        return;
    }
    const bool ok = fwrite(json.data(), 1, json.size(), f) == json.size();
    fclose(f);
    if (!ok) {
        remove(path.c_str());
        Trace(std::string(line) + ": couldn't write the report (storage full?)");
        return;
    }
    Trace(std::string(line) + ": report queued (" + (run.crashed ? "crash" : "slow") + ", " + model + ", " +
          std::to_string(json.size()) + " bytes, " + name + ")");
    TrimQueueLocked();
}

// --- sending ---------------------------------------------------------------------------------------

std::string TestUrl() {
    char line[512] = "";
    if (FILE* f = fopen(kTestUrlFile, "r")) {
        if (!fgets(line, sizeof(line), f))
            line[0] = 0;
        fclose(f);
    }
    line[strcspn(line, "\r\n \t")] = 0;
    return line;
}

int TriesOf(const std::string& name) {
    const size_t t = name.rfind(".t");
    return t == std::string::npos ? kMaxTries : atoi(name.c_str() + t + 2);
}

void SendQueued() {
    const std::string test = TestUrl();
    const std::string url = test.empty() ? kUrl : test;
    if (!test.empty())
        Trace("TEST URL in use (diagnosis-test-url): " + test.substr(0, 120));
    int sent = 0;
    for (const std::string& name : QueuedFiles()) {
        if (sent >= kMaxSendsPerStart)
            break;
        std::string body;
        std::string path;
        {
            std::lock_guard lock(g_mutex);
            LoadLocked();
            if (g_state.consent != 1)
                return;
            path = std::string(kDir) + "/" + name;
            const int tries = TriesOf(name);
            if (tries >= kMaxTries) {
                remove(path.c_str());
                Trace("dropped " + name + " (" + std::to_string(kMaxTries) + " tries)");
                continue;
            }
            // (the try is counted before sending: a start that ends mid-send counts as a try)
            const std::string renamed = name.substr(0, name.rfind(".t")) + ".t" + std::to_string(tries + 1) + ".json";
            const std::string new_path = std::string(kDir) + "/" + renamed;
            if (rename(path.c_str(), new_path.c_str()) != 0)
                continue;
            path = new_path;
            FILE* f = fopen(path.c_str(), "rb");
            if (!f)
                continue;
            char buf[4096];
            size_t n;
            while ((n = fread(buf, 1, sizeof(buf), f)) > 0 && body.size() <= size_t(kMaxReportBytes))
                body.append(buf, n);
            fclose(f);
        }
        if (body.size() > size_t(kMaxReportBytes)) {
            remove(path.c_str());
            Trace("dropped " + name + " (too large)");
            continue;
        }
        char error[200] = "";
        const int status = ps4_http_post_json(url.c_str(), body.c_str(), body.size(), kTimeoutS, !test.empty(), error,
                                              sizeof(error));
        sent++;
        if (status >= 200 && status < 300) {
            remove(path.c_str());
            Trace("sent " + name + " (" + std::to_string(status) + ")");
        } else if (status >= 400 && status < 500 && status != 408 && status != 429) {
            remove(path.c_str()); // the relay won't take it, now or later
            Trace("the server refused " + name + " (" + std::to_string(status) + "): dropped");
        } else {
            Trace("couldn't send " + name + " (" + (status ? "status " + std::to_string(status) : std::string(error)) +
                  "): kept for the next start");
            if (status == 0)
                break; // no connection: the rest waits too
        }
    }
}

// --- the launcher ----------------------------------------------------------------------------------

bool g_started = false;
bool g_remote = false;
bool g_popup_done = false; // decided, off, or not wanted at this start
bool g_popup_shown = false;

void Work() {
    QueueFromLastRun();
    SendQueued();
}

void LauncherStart(bool remote) {
    if (g_started)
        return;
    g_started = true;
    g_remote = remote;
    if (OffFlag()) {
        g_popup_done = true;
        return;
    }
    int consent;
    {
        std::lock_guard lock(g_mutex);
        LoadLocked();
        consent = g_state.consent;
    }
    if (consent != 1) {
        Trace(consent == 0 ? "1.1.0 reports OFF (the user chose No): nothing is written or sent"
                           : "1.1.0 reports not chosen yet: nothing is written or sent (the launcher asks)");
        g_popup_done = consent == 0;
        return;
    }
    g_popup_done = true;
    Trace("1.1.0 reports ON (the user chose Yes; Settings > System > Send reports, off switch diagnosis-off)");
    // The names to cut out of reports (read here, on the launcher's thread).
    g_names = Names{};
    AddName(ps4_username_value());
#ifdef __OPENORBIS__
    char ps4_name[64] = "";
    int32_t user = -1;
    if (sceUserServiceGetInitialUser(&user) == 0 && user >= 0 &&
        sceUserServiceGetUserName(user, ps4_name, sizeof(ps4_name) - 1) == 0) {
        ps4_name[sizeof(ps4_name) - 1] = 0;
        AddName(ps4_name);
    }
#endif
    if (g_diag_sync) {
        Work();
        return;
    }
    std::thread([] { Work(); }).detach();
}

void SetChoice(bool yes) {
    std::lock_guard lock(g_mutex);
    LoadLocked();
    g_state.consent = yes ? 1 : 0;
    if (yes) {
        if (g_state.install.empty())
            g_state.install = NewInstallId();
        // (the run before this choice isn't reported: only what happens from now on)
        struct stat st;
        if (stat(kPrevTrace, &st) == 0)
            g_state.last_trace = std::to_string((long long)st.st_size) + " " + std::to_string((long long)st.st_mtime);
    } else {
        g_state.install.clear();
        g_state.last_trace.clear();
        DeleteQueueLocked();
    }
    SaveLocked();
    Trace(yes ? "the user chose Yes: reports on" : "the user chose No: reports off, nothing is written or sent");
}

bool RemoteScript() {
    return g_remote && (Exists(kRemoteActive) || Exists(kRemoteCmd));
}

bool Tick(uint32_t pressed) {
    if (!g_started || g_popup_done)
        return false;
    // A remote testing script's presses would answer it: asked at a later start (as first_boot.cpp).
    if (RemoteScript()) {
        g_popup_done = true;
        if (g_popup_shown)
            ps4_launcher_dialog(nullptr, nullptr, nullptr, nullptr);
        Trace(g_popup_shown ? "consent popup closed: a remote testing script started (asked at a later start)"
                            : "consent popup not shown: a remote testing script is running (asked at a later start)");
        return false;
    }
    if (!g_popup_shown) {
        g_popup_shown = true;
        Trace("consent popup shown");
        ps4_launcher_dialog(Tr("Crash and performance reports"),
                            (std::string(Tr("Help speed up Omni-Station's development by sending crash and performance "
                                            "reports?")) +
                             "\n" +
                             Tr("A report holds the PS4 model, the game, the versions and the end of the log. Never "
                                "your name or anything that identifies your PS4.") +
                             "\n" + Tr("More at omni-station.com/privacy. You can change this in Settings > System."))
                                .c_str(),
                            N_("Yes please"), N_("No thank you"));
        return true;
    }
    if (pressed & (kCross | kCircle)) {
        const bool yes = (pressed & kCross) != 0;
        SetChoice(yes);
        g_popup_done = true;
        ps4_launcher_dialog(nullptr, nullptr, nullptr, nullptr);
        ps4_sound_play(yes ? kSoundConfirm : kSoundBack);
    }
    return true;
}

} // namespace diag

extern "C" {

void ps4_diagnosis_launcher_start(bool remote) {
    diag::LauncherStart(remote);
}

bool ps4_diagnosis_tick(uint32_t pressed) {
    return diag::Tick(pressed);
}

void ps4_diagnosis_dialog_lost() {
    diag::g_popup_shown = false;
}

int ps4_diagnosis_choice() {
    if (diag::OffFlag())
        return 0;
    std::lock_guard lock(diag::g_mutex);
    diag::LoadLocked();
    return diag::g_state.consent;
}

void ps4_diagnosis_set_choice(bool yes) {
    diag::SetChoice(yes);
}

} // extern "C"
