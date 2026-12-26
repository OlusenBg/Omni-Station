// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Dev builds (see ps4_dev.h and docs/DEVELOPMENT.md, "Dev builds"). Files in /data/switch-emu/dev:
//   eboot.bin   the dev build (fake-signed SELF, as in the .pkg); eboot.off / eboot.bad: set aside
//   info.txt    written by the PC: "version <v>", "built <text>", "size <bytes>" (all optional)
//   boot.txt    starts of the dev build that haven't reached the launcher yet
//   bad.txt     why eboot.bad was set aside
//   skip.txt    "<size> <mtime> <why>": that eboot.bin is skipped (L1 at start, a crash in its
//               launcher) until the app is next started from the home screen or a new one arrives
//   exec.txt    written just before each LoadExec: which program the new process is
//
// 0.7.0 (agent B): the update slot, /data/switch-emu/update (filled by updater.cpp after the
// download's signature checked out), with the same safety: eboot.bin + info.txt ("version 1.0.1",
// "size <bytes>"), boot.txt, eboot.bad + bad.txt ("<version> <why>"), skip.txt. Order at start: a
// usable dev build, else a usable update newer than the installed package, else the installed
// program; L1 held at start runs the installed program. An update older than (or as new as) the
// installed package is set aside as eboot.old (the user installed a newer .pkg by hand).
//
// tools/menu-test includes this file: only fopen/stat/rename/remove/mkdir touch files outside
// ps4_dev_after_crash (which uses system calls only, for the signal handler).

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ps4_dev.h"
#include "edition.h" // 0.8.0 (agent F)

extern "C" {
void ps4_boot_trace(const char* stage);
int sceSystemServiceLoadExec(const char* path, char* const argv[]);
#ifdef __OPENORBIS__
int32_t sceUserServiceInitialize(const void* params);
int32_t sceUserServiceGetInitialUser(int32_t* user);
int32_t scePadInit();
int32_t scePadOpen(int32_t user, int32_t type, int32_t index, const void* param);
int32_t scePadClose(int32_t handle);
int32_t scePadReadState(int32_t handle, void* data);
#endif
}

namespace ps4dev {

constexpr const char* kDevDir = "/data/switch-emu/dev";
constexpr const char* kDevEboot = "/data/switch-emu/dev/eboot.bin";
constexpr const char* kDevBad = "/data/switch-emu/dev/eboot.bad";
constexpr const char* kDevOff = "/data/switch-emu/dev/eboot.off";
constexpr const char* kInfoFile = "/data/switch-emu/dev/info.txt";
constexpr const char* kBootsFile = "/data/switch-emu/dev/boot.txt";
constexpr const char* kBadWhyFile = "/data/switch-emu/dev/bad.txt";
constexpr const char* kSkipFile = "/data/switch-emu/dev/skip.txt";
constexpr const char* kExecFile = "/data/switch-emu/dev/exec.txt";
constexpr const char* kAppEboot = "/app0/eboot.bin";
constexpr const char* kUpdDir = "/data/switch-emu/update";
constexpr const char* kUpdEboot = "/data/switch-emu/update/eboot.bin";
constexpr const char* kUpdSig = "/data/switch-emu/update/eboot.bin.sig";
constexpr const char* kUpdBad = "/data/switch-emu/update/eboot.bad";
constexpr const char* kUpdOld = "/data/switch-emu/update/eboot.old";
constexpr const char* kUpdInfo = "/data/switch-emu/update/info.txt";
constexpr const char* kUpdBoots = "/data/switch-emu/update/boot.txt";
constexpr const char* kUpdBadWhy = "/data/switch-emu/update/bad.txt";
constexpr const char* kUpdSkip = "/data/switch-emu/update/skip.txt";
constexpr off_t kMinSize = 1 << 20;   // eden-cli is tens of MiB: anything this small is a broken upload
constexpr long kStableSeconds = 2;    // unchanged this long: the upload is complete
constexpr int kMaxBoots = 3;          // starts without reaching the launcher before it's set aside
// 0.8.0 (agent I): the update slot gives up after 2 such starts, and at once when the program it
// LoadExec'd never ran at all (exec.txt left behind). Off switch: update-fast-rollback-off (3, as 0.7.0).
constexpr const char* kFastRollbackOff = "/data/switch-emu/update-fast-rollback-off";
constexpr long kExecFreshSeconds = 20; // exec.txt older than this is from an earlier run

// false (tools/menu-test): a LoadExec that returns 0 counts as done (the PS4 replaces the process).
bool g_exec_waits = true;
bool g_test_l1 = false; // tools/menu-test: L1 held at start

struct Ident {
    off_t size = 0;
    time_t mtime = 0;
    bool operator==(const Ident& o) const {
        return size == o.size && mtime == o.mtime;
    }
};

struct Info {
    std::string version, built;
    long long size = -1;
};

// The program this process is.
struct Running {
    bool dev = false;
    bool update = false; // the update slot's program (dev and update are never both true)
    Ident id;
    Info info;
    bool restarted = false; // started by the app itself (not from the PS4's home screen)
};
Running g_run;
bool g_boot_ok = false;
// What happened to the update slot at start, for the launcher (ps4_update_slot_notice).
std::string g_update_notice;

// For the signal handler (no allocation): where a restart goes, as last worked out.
char g_cached_self[64] = "/app0/eboot.bin";
Ident g_cached_ident;

// Update watch (ps4_dev_update_ready): the identity seen at the last call.
bool g_seen = false;
Ident g_seen_id;

void Trace(const std::string& text) {
    ps4_boot_trace(("dev: " + text).c_str());
}

// 0.8.0 (agent I): update-fast-rollback-off (stat once, cached).
bool FastRollback() {
    static int on = -1;
    if (on < 0) {
        struct stat st;
        on = stat(kFastRollbackOff, &st) != 0;
        Trace(on ? "update: fast rollback on (2 failed starts, or a LoadExec'd update that never ran; off: "
                   "update-fast-rollback-off)"
                 : "update: fast rollback off (update-fast-rollback-off: 3 failed starts)");
    }
    return on != 0;
}

int MaxUpdBoots() {
    return FastRollback() ? 2 : kMaxBoots;
}

// 0.8.0 (agent I): files the app writes are -rw-rw-rw- (fopen), FTP uploads -rwxrwxrwx. The update
// slot's program gets the x bits like an FTP upload before it is LoadExec'd (fd-based: fchmod).
// Returns the file's mode afterwards (-1: no such file).
int MakeRunnable(const char* path) {
    struct stat st;
    if (stat(path, &st) != 0)
        return -1;
    if ((st.st_mode & 0111) == 0111)
        return int(st.st_mode & 0777);
    int rc = -1;
    if (FILE* f = fopen(path, "rb")) {
        rc = fchmod(fileno(f), 0777);
        fclose(f);
    }
    const int before = int(st.st_mode & 0777);
    const int after = stat(path, &st) == 0 ? int(st.st_mode & 0777) : -1;
    char line[160];
    snprintf(line, sizeof(line), "update: %s mode 0%o -> 0%o (chmod %s)", path, unsigned(before), unsigned(after),
             rc == 0 ? "ok" : "FAILED");
    Trace(line);
    return after;
}

std::string FirstLine(const char* path) {
    char line[256] = "";
    if (FILE* f = fopen(path, "r")) {
        if (!fgets(line, sizeof(line), f))
            line[0] = 0;
        fclose(f);
    }
    line[strcspn(line, "\r\n")] = 0;
    return line;
}

Info ReadInfo() {
    Info info;
    FILE* f = fopen(kInfoFile, "r");
    if (!f)
        return info;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        char* value = strchr(line, ' ');
        if (!value)
            continue;
        *value++ = 0;
        while (*value == ' ')
            value++;
        if (strcmp(line, "version") == 0)
            info.version = std::string(value).substr(0, 48);
        else if (strcmp(line, "built") == 0)
            info.built = std::string(value).substr(0, 48);
        else if (strcmp(line, "size") == 0)
            info.size = atoll(value);
    }
    fclose(f);
    return info;
}

int ReadBoots(const char* file = kBootsFile) {
    int n = 0;
    if (FILE* f = fopen(file, "r")) {
        if (fscanf(f, "%d", &n) != 1)
            n = 0;
        fclose(f);
    }
    return n < 0 ? 0 : n;
}

void WriteBoots(int n, const char* file = kBootsFile) {
    if (n <= 0) {
        remove(file);
        return;
    }
    if (FILE* f = fopen(file, "w")) {
        fprintf(f, "%d\n", n);
        fclose(f);
    }
}

bool ReadSkip(Ident& id, const char* file = kSkipFile) {
    FILE* f = fopen(file, "r");
    if (!f)
        return false;
    long long size = 0, mtime = 0;
    const bool ok = fscanf(f, "%lld %lld", &size, &mtime) == 2;
    fclose(f);
    id.size = off_t(size), id.mtime = time_t(mtime);
    return ok;
}

void WriteSkip(const Ident& id, const char* why, const char* file = kSkipFile) {
    if (FILE* f = fopen(file, "w")) {
        fprintf(f, "%lld %lld %s\n", (long long)id.size, (long long)id.mtime, why);
        fclose(f);
    }
}

enum State { kNone, kReady, kArriving, kSizeMismatch, kTooSmall, kPlainElf, kNotSelf, kSkipped, kOlder };

int CompareVersions(const char* a, const char* b);
int CompareNumericVersions(const char* a, const char* b);

// 1.1.0 (agent AF): info.txt's version is a real version ("1.1.0-dev1", "v0.9.0"), not a label
// like ps4deploy.sh's default "dev-1225-101500" (that one can't be compared: it always runs).
bool IsNumericVersion(const std::string& v) {
    const size_t i = !v.empty() && (v[0] == 'v' || v[0] == 'V') ? 1 : 0;
    return i < v.size() && v[i] >= '0' && v[i] <= '9';
}

// The dev build is strictly older than the installed package (1.0.0 installed over a 0.9.0-dev4
// dev build left in the slot): skipped, so the installed version runs. An equal version still runs
// (a dev rebuild of the installed version), and so does one with no version or a label.
// 1.2.0 (agent BJ): only the numbers count here. "1.2.0-dev3" over an installed "1.2.0" runs (a dev
// build of the installed release); the updater's order (a -suffix below its release) is unchanged.
bool DevOlderThanInstalled(const std::string& dev_version, std::string* installed = nullptr) {
    const std::string app = FirstLine("/app0/version.txt");
    if (installed)
        *installed = app;
    return IsNumericVersion(dev_version) && IsNumericVersion(app) &&
           CompareNumericVersions(dev_version.c_str(), app.c_str()) < 0;
}

// A dev build that runs only because the dev slot ignores the -suffix (the updater would call it
// older): "1.2.0-dev3" over "1.2.0". For the boot trace.
bool DevSameNumbersAsInstalled(const std::string& dev_version, std::string* installed = nullptr) {
    const std::string app = FirstLine("/app0/version.txt");
    if (installed)
        *installed = app;
    return IsNumericVersion(dev_version) && IsNumericVersion(app) &&
           CompareNumericVersions(dev_version.c_str(), app.c_str()) == 0 &&
           CompareVersions(dev_version.c_str(), app.c_str()) < 0;
}

// dev/eboot.bin: usable (kReady), or why not.
State Check(Ident* out = nullptr) {
    struct stat st;
    if (stat(kDevEboot, &st) != 0)
        return kNone;
    Ident id;
    id.size = st.st_size, id.mtime = st.st_mtime;
    if (out)
        *out = id;
    const long age = long(time(nullptr) - st.st_mtime);
    if (age < kStableSeconds && age > -60) // (a clock far off: don't wait forever)
        return kArriving;
    if (st.st_size < kMinSize)
        return kTooSmall;
    unsigned char magic[4] = {};
    if (FILE* f = fopen(kDevEboot, "rb")) {
        if (fread(magic, 1, 4, f) != 4)
            memset(magic, 0, 4);
        fclose(f);
    }
    if (memcmp(magic, "\x7F" "ELF", 4) == 0)
        return kPlainElf;
    if (memcmp(magic, "\x4F\x15\x3D\x1D", 4) != 0) // a SELF (create-fself's eboot.bin)
        return kNotSelf;
    const Info info = ReadInfo();
    if (info.size >= 0 && info.size != (long long)st.st_size)
        return kSizeMismatch; // info.txt is for another upload (or this one is incomplete)
    if (DevOlderThanInstalled(info.version))
        return kOlder;
    Ident skip;
    if (ReadSkip(skip) && skip == id)
        return kSkipped;
    return kReady;
}

const char* StateText(State s) {
    switch (s) {
    case kNone: return "no dev/eboot.bin";
    case kReady: return "ready";
    case kArriving: return "still changing (upload in progress?)";
    case kSizeMismatch: return "size differs from info.txt (upload incomplete?)";
    case kTooSmall: return "too small to be a build";
    case kPlainElf: return "a plain ELF - upload the fake-signed eboot.bin (create-fself output)";
    case kNotSelf: return "not a SELF file";
    case kSkipped: return "skipped (L1 at start or a crash in its launcher)";
    case kOlder: return "older than the installed version (rename or delete it)";
    }
    return "?";
}

bool DevUsable(Ident* id = nullptr) {
    return Check(id) == kReady && ReadBoots() < kMaxBoots;
}

void Cache(const char* path, const Ident& id) {
    snprintf(g_cached_self, sizeof(g_cached_self), "%s", path);
    g_cached_ident = id;
}

// Sets dev/eboot.bin aside as eboot.bad (bad.txt says why).
void MarkBad(const std::string& why) {
    remove(kDevBad);
    rename(kDevEboot, kDevBad);
    if (FILE* f = fopen(kBadWhyFile, "w")) {
        fprintf(f, "%s\n", why.c_str());
        fclose(f);
    }
    WriteBoots(0);
    remove(kSkipFile);
    Cache(kAppEboot, Ident{});
    Trace("dev/eboot.bin set aside as eboot.bad (" + why + ")");
}

// --- The update slot (updater.cpp installs into it) ---------------------------------------------

// Semantic versions: "v1.2.3", "1.2.3", "1.2.3-dev1" (a pre-release, below 1.2.3). Missing parts
// are 0; text that isn't a version counts as 0.0.0. <0, 0, >0 like strcmp.
void ParseVersion(const char* s, long (&n)[3], const char*& pre) {
    n[0] = n[1] = n[2] = 0;
    while (*s == ' ')
        s++;
    if (*s == 'v' || *s == 'V')
        s++;
    for (int i = 0; i < 3 && *s >= '0' && *s <= '9'; i++) {
        n[i] = strtol(s, const_cast<char**>(&s), 10);
        if (*s == '.')
            s++;
    }
    pre = *s == '-' ? s + 1 : "";
}

// Only M.m.p, any -suffix ignored ("1.2.0-dev3" == "1.2.0"). The dev slot's check.
int CompareNumericVersions(const char* a, const char* b) {
    long x[3], y[3];
    const char *px = "", *py = "";
    ParseVersion(a ? a : "", x, px);
    ParseVersion(b ? b : "", y, py);
    for (int i = 0; i < 3; i++)
        if (x[i] != y[i])
            return x[i] < y[i] ? -1 : 1;
    return 0;
}

int CompareVersions(const char* a, const char* b) {
    long x[3], y[3];
    const char *px = "", *py = "";
    ParseVersion(a ? a : "", x, px);
    ParseVersion(b ? b : "", y, py);
    for (int i = 0; i < 3; i++)
        if (x[i] != y[i])
            return x[i] < y[i] ? -1 : 1;
    if (!*px != !*py)
        return *px ? -1 : 1; // a pre-release comes before its release
    return strcmp(px, py) < 0 ? -1 : strcmp(px, py) > 0 ? 1 : 0;
}

struct UpdInfo {
    std::string version;
    long long size = -1;
};

UpdInfo ReadUpdInfo() {
    UpdInfo info;
    if (FILE* f = fopen(kUpdInfo, "r")) {
        char line[160];
        while (fgets(line, sizeof(line), f)) {
            line[strcspn(line, "\r\n")] = 0;
            if (strncmp(line, "version ", 8) == 0)
                info.version = std::string(line + 8).substr(0, 32);
            else if (strncmp(line, "size ", 5) == 0)
                info.size = atoll(line + 5);
        }
        fclose(f);
    }
    return info;
}

enum UpdState { kUpdNone, kUpdReady, kUpdBroken, kUpdNotNewer, kUpdSkipped };

// update/eboot.bin: usable (kUpdReady), or why not.
UpdState CheckUpdate(Ident* out = nullptr, UpdInfo* info_out = nullptr) {
    struct stat st;
    if (stat(kUpdEboot, &st) != 0)
        return kUpdNone;
    Ident id;
    id.size = st.st_size, id.mtime = st.st_mtime;
    if (out)
        *out = id;
    const UpdInfo info = ReadUpdInfo();
    if (info_out)
        *info_out = info;
    unsigned char magic[4] = {};
    if (FILE* f = fopen(kUpdEboot, "rb")) {
        if (fread(magic, 1, 4, f) != 4)
            memset(magic, 0, 4);
        fclose(f);
    }
    if (st.st_size < kMinSize || memcmp(magic, "\x4F\x15\x3D\x1D", 4) != 0 || info.version.empty() ||
        info.size != (long long)st.st_size)
        return kUpdBroken;
    if (CompareVersions(info.version.c_str(), FirstLine("/app0/version.txt").c_str()) <= 0)
        return kUpdNotNewer;
    Ident skip;
    if (ReadSkip(skip, kUpdSkip) && skip == id)
        return kUpdSkipped;
    return kUpdReady;
}

bool UpdateUsable(Ident* id = nullptr) {
    return CheckUpdate(id) == kUpdReady && ReadBoots(kUpdBoots) < MaxUpdBoots();
}

// Sets update/eboot.bin aside as eboot.bad (bad.txt: "<version> <why>") and tells the launcher.
void MarkUpdateBad(const std::string& why) {
    const UpdInfo info = ReadUpdInfo();
    remove(kUpdBad);
    rename(kUpdEboot, kUpdBad);
    if (FILE* f = fopen(kUpdBadWhy, "w")) {
        fprintf(f, "%s %s\n", info.version.empty() ? "?" : info.version.c_str(), why.c_str());
        fclose(f);
    }
    WriteBoots(0, kUpdBoots);
    remove(kUpdSkip);
    Cache(kAppEboot, Ident{});
    Trace("update: update/eboot.bin (v" + info.version + ") set aside as eboot.bad (" + why + ")");
    g_update_notice = "The update to v" + info.version + " didn't start on this PS4, so Omni-Station went back to " +
                      "the installed version.";
}

void WriteExecFile(const char* path, const Ident& id) {
    if (FILE* f = fopen(kExecFile, "w")) {
        fprintf(f, "path %s\nsize %lld\nmtime %lld\ntime %lld\n", path, (long long)id.size, (long long)id.mtime,
                (long long)time(nullptr));
        fclose(f);
    }
}

// The last LoadExec's result (0: accepted), for ps4_update_slot_restart's message.
int g_last_exec_rc = 0;

// LoadExec into path. True only in tools/menu-test (g_exec_waits false); on a PS4 a LoadExec that
// works doesn't come back. A dev build the system refuses is set aside.
bool ExecInto(const char* path) {
    const bool dev = strcmp(path, kDevEboot) == 0;
    const bool upd = strcmp(path, kUpdEboot) == 0; // the update slot: counted the same way
    Ident id;
    char line[240];
    if (dev || upd) {
        if (upd)
            MakeRunnable(path); // (0.8.0 agent I: x bits, like an FTP upload)
        struct stat st;
        if (stat(path, &st) == 0)
            id.size = st.st_size, id.mtime = st.st_mtime;
        const char* boots_file = upd ? kUpdBoots : kBootsFile;
        const int boots = ReadBoots(boots_file) + 1;
        WriteBoots(boots, boots_file);
        snprintf(line, sizeof(line), "LoadExec %s (start %d of %d without reaching the launcher, mode 0%o)", path,
                 boots, upd ? MaxUpdBoots() : kMaxBoots, unsigned(stat(path, &st) == 0 ? st.st_mode & 0777 : 0));
    } else {
        snprintf(line, sizeof(line), "LoadExec %s", path);
    }
    Trace(line);
    WriteExecFile(path, id);
    const int rc = sceSystemServiceLoadExec(path, nullptr);
    g_last_exec_rc = rc;
    if (rc == 0 && !g_exec_waits)
        return true;
    if (rc == 0) // the system replaces the process shortly after (if it's going to)
        for (int i = 0; i < 100; i++)
            usleep(100 * 1000);
    remove(kExecFile);
    snprintf(line, sizeof(line), "LoadExec %s failed 0x%08x%s", path, unsigned(rc),
             rc == 0 ? " (returned 0 but the app still runs after 10 s)" : "");
    Trace(line);
    if ((dev || upd) && rc != 0) {
        snprintf(line, sizeof(line), "LoadExec refused 0x%08x", unsigned(rc));
        if (upd)
            MarkUpdateBad(line);
        else
            MarkBad(line);
    }
    return false;
}

#ifdef __OPENORBIS__
// L1 on the initial user's pad (read a few times: the first reads after opening can be empty).
bool L1Held() {
    sceUserServiceInitialize(nullptr); // (main calls it again later: "already initialized", harmless)
    int32_t user = -1;
    if (sceUserServiceGetInitialUser(&user) != 0 || user < 0)
        return false;
    scePadInit();
    const int32_t pad = scePadOpen(user, 0, 0, nullptr);
    if (pad < 0)
        return false;
    bool held = false;
    for (int i = 0; i < 10 && !held; i++) {
        uint8_t data[0x200] = {}; // OrbisPadData (smaller); buttons first
        uint32_t buttons = 0;
        if (scePadReadState(pad, data) == 0) {
            memcpy(&buttons, data, 4);
            held = (buttons & 0x0400) != 0;
        }
        usleep(20 * 1000);
    }
    scePadClose(pad);
    return held;
}
#else
bool L1Held() {
    return g_test_l1;
}
#endif

std::string InstalledVersion() {
    const std::string v = FirstLine("/app0/version.txt");
    return v.empty() ? "unknown" : "v" + v;
}

std::string DevText(const Info& info) {
    std::string text = info.version.empty() ? "(no version in info.txt)" : info.version;
    if (!info.built.empty())
        text += " (" + info.built + ")";
    return text;
}

// --- Signal handler helpers: system calls only -------------------------------------------------

void RawAppend(char*& p, const char* end, const char* s) {
    while (*s && p < end - 1)
        *p++ = *s++;
}

void RawNumber(char*& p, const char* end, long long v) {
    char digits[24];
    int n = 0;
    bool negative = v < 0;
    unsigned long long u = negative ? 0ull - (unsigned long long)v : (unsigned long long)v;
    do {
        digits[n++] = char('0' + u % 10);
        u /= 10;
    } while (u && n < 23);
    if (negative && p < end - 1)
        *p++ = '-';
    while (n > 0 && p < end - 1)
        *p++ = digits[--n];
}

void RawWrite(const char* path, const char* text, size_t length) {
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0)
        return;
    while (length > 0) {
        const ssize_t n = write(fd, text, length);
        if (n <= 0)
            break;
        text += n;
        length -= size_t(n);
    }
    close(fd);
}

bool CrashExec(const char* path, const Ident& id) {
    char text[200];
    char* p = text;
    const char* end = text + sizeof(text);
    RawAppend(p, end, "path ");
    RawAppend(p, end, path);
    RawAppend(p, end, "\nsize ");
    RawNumber(p, end, (long long)id.size);
    RawAppend(p, end, "\nmtime ");
    RawNumber(p, end, (long long)id.mtime);
    RawAppend(p, end, "\ntime ");
    RawNumber(p, end, (long long)time(nullptr));
    RawAppend(p, end, "\n");
    RawWrite(kExecFile, text, size_t(p - text));
    return sceSystemServiceLoadExec(path, nullptr) == 0;
}

} // namespace ps4dev

extern "C" {

void ps4_dev_startup(int argc, char** argv) {
    using namespace ps4dev;
    mkdir(kDevDir, 0777);
    // Which program is this: exec.txt from the process that started this one (fresh), else the
    // installed program started from the home screen.
    std::string exec_path;
    Ident exec_id;
    long long written = 0;
    if (FILE* f = fopen(kExecFile, "r")) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            line[strcspn(line, "\r\n")] = 0;
            long long v = 0;
            if (strncmp(line, "path ", 5) == 0)
                exec_path = line + 5;
            else if (sscanf(line, "size %lld", &v) == 1)
                exec_id.size = off_t(v);
            else if (sscanf(line, "mtime %lld", &v) == 1)
                exec_id.mtime = time_t(v);
            else if (sscanf(line, "time %lld", &v) == 1)
                written = v;
        }
        fclose(f);
        remove(kExecFile);
    }
    const long long age = (long long)time(nullptr) - written;
    const bool restarted = !exec_path.empty() && age >= -5 && age <= kExecFreshSeconds;
    g_run.restarted = restarted;
    g_run.dev = restarted && exec_path == kDevEboot;
    g_run.update = restarted && exec_path == kUpdEboot;
    const char* arg0 = argc > 0 && argv && argv[0] ? argv[0] : "";
    if (strstr(arg0, "/data/switch-emu/update/"))
        g_run.update = true, g_run.dev = false; // (the system's own word, when it gives a path)
    else if (strstr(arg0, "/data/"))
        g_run.dev = true, g_run.update = false;
    else if (strstr(arg0, "/app0/"))
        g_run.dev = false, g_run.update = false;
    if (!restarted) {
        remove(kSkipFile); // started from the home screen: an earlier skip is over
        remove(kUpdSkip);
    }
    // 0.8.0 (agent I): exec.txt left behind (the new process reads and removes it first thing) for
    // the update slot's program that hasn't reached the launcher yet (boot.txt > 0, so not a
    // restart after a game crash in a good update): that LoadExec was accepted but the program never
    // ran. Set it aside now, instead of vanishing again at the next starts.
    if (!restarted && exec_path == kUpdEboot && ReadBoots(kUpdBoots) > 0 && FastRollback()) {
        struct stat st;
        if (stat(kUpdEboot, &st) == 0 && st.st_size == exec_id.size && st.st_mtime == exec_id.mtime) {
            char why[120];
            snprintf(why, sizeof(why), "never started (LoadExec accepted %llds ago, no new process)", age);
            MarkUpdateBad(why);
        }
    }
    if (g_run.dev || g_run.update) {
        g_run.id = exec_id;
        if (g_run.id.size == 0) {
            struct stat st;
            if (stat(g_run.dev ? kDevEboot : kUpdEboot, &st) == 0)
                g_run.id.size = st.st_size, g_run.id.mtime = st.st_mtime;
        }
        if (g_run.dev)
            g_run.info = ReadInfo();
        else
            g_run.info.version = ReadUpdInfo().version;
    }
    char line[400];
    snprintf(line, sizeof(line), "running %s (%s%s, size %lld) - %s, argv[0] \"%.80s\"",
             g_run.dev ? kDevEboot : g_run.update ? kUpdEboot : kAppEboot,
             g_run.dev ? "dev " : g_run.update ? "update v" : "installed ",
             g_run.dev ? DevText(g_run.info).c_str() : g_run.update ? g_run.info.version.c_str() : InstalledVersion().c_str(),
             (long long)g_run.id.size, restarted ? "restarted by the app" : "started from the home screen", arg0);
    Trace(line);
    if (g_run.dev) {
        snprintf(line, sizeof(line), "dev build start %d of %d without reaching the launcher", ReadBoots(), kMaxBoots);
        Trace(line);
        Cache(kDevEboot, g_run.id);
        return;
    }
    if (g_run.update) {
        snprintf(line, sizeof(line), "update: start %d of %d without reaching the launcher", ReadBoots(kUpdBoots),
                 MaxUpdBoots());
        Trace(line);
        Cache(kUpdEboot, g_run.id);
        return;
    }
    // The installed program: on to the dev build, if there's one to run, else to the update slot.
    const int boots = ReadBoots();
    Ident id;
    const State s = Check(&id);
    if (boots >= kMaxBoots) {
        if (s != kNone) {
            snprintf(line, sizeof(line), "crashed at start (%d starts never reached the launcher)", boots);
            MarkBad(line);
        } else {
            WriteBoots(0);
        }
    } else if (s == kReady) {
        if (!restarted && L1Held()) {
            WriteSkip(id, "L1");
            Trace("L1 held at start: the installed program runs (until the next start from the home screen or a new "
                  "dev build)");
            return; // (the update slot is skipped too)
        }
        {
            std::string installed;
            const std::string dev = ReadInfo().version;
            const auto vee = [](const std::string& v) { return (v[0] == 'v' || v[0] == 'V' ? "" : "v") + v; };
            if (DevSameNumbersAsInstalled(dev, &installed))
                Trace(std::string(kDevEboot) + " is " + vee(dev) + ", same version numbers as the installed " +
                      vee(installed) + ": runs (the dev slot ignores the -suffix)");
        }
        if (ExecInto(kDevEboot))
            return;
        Trace("running the installed program instead");
    } else if (s == kOlder) {
        std::string installed;
        const std::string dev = ReadInfo().version;
        DevOlderThanInstalled(dev, &installed);
        const auto vee = [](const std::string& v) { return (v[0] == 'v' || v[0] == 'V' ? "" : "v") + v; };
        Trace(std::string(kDevEboot) + " is " + vee(dev) + ", older than the installed " + vee(installed) +
              " (lower version numbers): skipped (rename or delete it)");
    } else if (s != kNone) {
        Trace(std::string("dev/eboot.bin not used: ") + StateText(s));
    }
    // The update slot.
    UpdInfo info;
    const UpdState u = CheckUpdate(&id, &info);
    const int upd_boots = ReadBoots(kUpdBoots);
    if (u == kUpdNone) {
        if (upd_boots > 0)
            WriteBoots(0, kUpdBoots);
        return;
    }
    if (upd_boots >= MaxUpdBoots()) {
        snprintf(line, sizeof(line), "crashed at start (%d starts never reached the launcher)", upd_boots);
        MarkUpdateBad(line);
        return;
    }
    if (u == kUpdNotNewer) {
        remove(kUpdOld);
        rename(kUpdEboot, kUpdOld);
        WriteBoots(0, kUpdBoots);
        Trace("update: update/eboot.bin (v" + info.version + ") is not newer than the installed package (" +
              InstalledVersion() + "): set aside as eboot.old");
        return;
    }
    if (u != kUpdReady) {
        Trace(std::string("update: update/eboot.bin not used: ") +
              (u == kUpdSkipped ? "skipped (L1 at start or a crash in its launcher)" : "incomplete or damaged"));
        return;
    }
    if (!restarted && L1Held()) {
        WriteSkip(id, "L1", kUpdSkip);
        Trace("update: L1 held at start: the installed program runs (until the next start from the home screen)");
        return;
    }
    if (!ExecInto(kUpdEboot))
        Trace("update: running the installed program instead");
}

const char* ps4_self_path() {
    using namespace ps4dev;
    Ident id;
    if (DevUsable(&id)) {
        Cache(kDevEboot, id);
        return kDevEboot;
    }
    if (UpdateUsable(&id)) {
        Cache(kUpdEboot, id);
        return kUpdEboot;
    }
    Cache(kAppEboot, Ident{});
    return kAppEboot;
}

bool ps4_exec_self() {
    using namespace ps4dev;
    const char* path = ps4_self_path();
    if (ExecInto(path))
        return true;
    return strcmp(path, kAppEboot) != 0 && ExecInto(kAppEboot);
}

void ps4_dev_boot_ok() {
    using namespace ps4dev;
    if ((!g_run.dev && !g_run.update) || g_boot_ok)
        return;
    g_boot_ok = true;
    if (g_run.update) {
        if (ReadBoots(kUpdBoots) > 0) {
            WriteBoots(0, kUpdBoots);
            Trace("update: v" + g_run.info.version + " reached the launcher: start counter reset");
        }
        return;
    }
    if (ReadBoots() > 0) {
        WriteBoots(0);
        Trace("the dev build reached the launcher: start counter reset");
    }
}

bool ps4_dev_update_ready() {
    using namespace ps4dev;
    Ident id;
    if (!DevUsable(&id) || (g_run.dev && id == g_run.id)) {
        g_seen = false;
        return false;
    }
    if (!g_seen || !(id == g_seen_id)) {
        g_seen = true, g_seen_id = id;
        return false; // the same on the next call (a second later): then
    }
    return true;
}

int ps4_dev_update_state() {
    using namespace ps4dev;
    Ident id;
    if (!DevUsable(&id))
        return 0;
    return g_run.dev && id == g_run.id ? 2 : 1;
}

const char* ps4_dev_build_line() {
    using namespace ps4dev;
    static char text[160];
    if (g_run.dev)
        snprintf(text, sizeof(text), "dev %s", DevText(g_run.info).c_str());
    else if (g_run.update)
        snprintf(text, sizeof(text), "update v%s", g_run.info.version.c_str());
    else
        snprintf(text, sizeof(text), "installed %s", InstalledVersion().c_str());
    return text;
}

// 0.7.0 (agent C): the running build's version for the launcher and Settings > About - the dev
// build's info.txt version ("v0.6.0-dev1") when the dev build runs, else the package's version.txt
// ("v0.6.0"). A version that doesn't start with a digit is shown as it is ("dev-1204-175700").
const char* ps4_dev_version() {
    using namespace ps4dev;
    static char text[64];
    if (g_run.dev && !g_run.info.version.empty()) {
        const std::string& v = g_run.info.version;
        snprintf(text, sizeof(text), "%s%s", v[0] >= '0' && v[0] <= '9' ? "v" : "", v.c_str());
    } else if (g_run.dev) {
        snprintf(text, sizeof(text), "dev build");
    } else if (g_run.update && !g_run.info.version.empty()) { // (agent B: the update slot's version)
        snprintf(text, sizeof(text), "v%s", g_run.info.version.c_str());
    } else {
        const std::string v = FirstLine("/app0/version.txt");
        snprintf(text, sizeof(text), "%s", v.empty() ? "" : ("v" + v).c_str());
    }
    if (text[0]) // 0.8.0 (agent F, edition.cpp): "v0.8.0 (tester)" in the tester edition
        snprintf(text + strlen(text), sizeof(text) - strlen(text), "%s", ps4_edition_suffix());
    return text;
}

void ps4_dev_settings_value(char* out, size_t size) {
    using namespace ps4dev;
    struct stat st;
    Ident id;
    const State s = Check(&id);
    if (s != kNone) {
        const Info info = ReadInfo();
        const std::string name = info.version.empty() ? "Dev build" : info.version;
        if (s == kReady && ReadBoots() >= kMaxBoots)
            snprintf(out, size, "Bad (crashed at start)");
        else if (s == kReady && g_run.dev && id == g_run.id)
            snprintf(out, size, "%s%s%s", name.c_str(), info.built.empty() ? "" : ", ", info.built.c_str());
        else if (s == kReady)
            snprintf(out, size, "%s (next restart)", name.c_str());
        else if (s == kSkipped)
            snprintf(out, size, "Skipped this session");
        else if (s == kArriving || s == kSizeMismatch)
            snprintf(out, size, "Arriving...");
        else if (s == kOlder)
            snprintf(out, size, "%s: older than installed (not used)", name.c_str());
        else
            snprintf(out, size, "Not usable (%s)", s == kPlainElf ? "plain ELF" : s == kTooSmall ? "too small" : "not a SELF");
    } else if (stat(kDevBad, &st) == 0) {
        const std::string why = FirstLine(kBadWhyFile);
        snprintf(out, size, "Bad (%s)", why.rfind("LoadExec", 0) == 0 ? "LoadExec refused" : "crashed at start");
    } else if (stat(kDevOff, &st) == 0) {
        snprintf(out, size, "Off (installed in use)");
    } else {
        snprintf(out, size, "Off");
    }
}

bool ps4_dev_settings_action(char* toast, size_t size) {
    using namespace ps4dev;
    struct stat st;
    if (stat(kDevEboot, &st) == 0) {
        // Off: back to the installed version (nothing deleted).
        remove(kDevOff);
        rename(kDevEboot, kDevOff);
        WriteBoots(0);
        remove(kSkipFile);
        Trace("Settings: dev build off (eboot.bin -> eboot.off)");
        if (g_run.dev) {
            snprintf(toast, size, "Dev build off - restarting into the installed version");
            return true;
        }
        snprintf(toast, size, "Dev build off: the installed version runs");
        return false;
    }
    const char* from = stat(kDevOff, &st) == 0 ? kDevOff : stat(kDevBad, &st) == 0 ? kDevBad : nullptr;
    if (!from) {
        snprintf(toast, size, "No dev build: tools/remote/ps4deploy.sh puts one in /data/switch-emu/dev");
        return false;
    }
    rename(from, kDevEboot);
    remove(kBadWhyFile);
    WriteBoots(0);
    remove(kSkipFile);
    Trace(std::string("Settings: dev build on again (") + (from == kDevOff ? "eboot.off" : "eboot.bad") +
          " -> eboot.bin)");
    if (DevUsable()) {
        snprintf(toast, size, "Dev build on - restarting into it");
        return true;
    }
    snprintf(toast, size, "Dev build on, but %s", StateText(Check()));
    return false;
}

void ps4_dev_after_crash(bool program_started) {
    using namespace ps4dev;
    if (program_started) {
        // A program crashed: back to the launcher, of the dev build if that's where restarts go.
        if (CrashExec(g_cached_self, g_cached_ident))
            return;
        if (strcmp(g_cached_self, kAppEboot) != 0)
            CrashExec(kAppEboot, Ident{});
        return;
    }
    if (!g_run.dev && !g_run.update)
        return; // the installed launcher crashed: as before (the system's crash report)
    if (g_boot_ok) {
        // The dev build's launcher crashed after it came up: the installed program, without
        // coming back here (skip.txt) - a crash that repeats would otherwise loop.
        char text[96];
        char* p = text;
        const char* end = text + sizeof(text);
        RawNumber(p, end, (long long)g_run.id.size);
        RawAppend(p, end, " ");
        RawNumber(p, end, (long long)g_run.id.mtime);
        RawAppend(p, end, " crash in its launcher\n");
        RawWrite(g_run.update ? kUpdSkip : kSkipFile, text, size_t(p - text));
    }
    // Crashed during its start (boot.txt counts it: the third time it's set aside).
    CrashExec(kAppEboot, Ident{});
}

// --- 0.7.0 (agent B): the updater's side of the update slot ------------------------------------

int ps4_version_compare(const char* a, const char* b) {
    return ps4dev::CompareVersions(a, b);
}

const char* ps4_running_version() {
    using namespace ps4dev;
    static char text[64];
    if (g_run.dev || g_run.update)
        snprintf(text, sizeof(text), "%s", g_run.info.version.c_str());
    else
        snprintf(text, sizeof(text), "%s", FirstLine("/app0/version.txt").c_str());
    return text;
}

bool ps4_started_from_home() {
    return !ps4dev::g_run.restarted;
}

const char* ps4_update_slot_notice() {
    static std::string taken;
    taken = ps4dev::g_update_notice;
    ps4dev::g_update_notice.clear();
    return taken.c_str();
}

const char* ps4_update_bad_version() {
    using namespace ps4dev;
    static char text[40];
    struct stat st;
    text[0] = 0;
    if (stat(kUpdBad, &st) == 0) {
        const std::string line = FirstLine(kUpdBadWhy);
        snprintf(text, sizeof(text), "%s", line.substr(0, line.find(' ')).c_str());
    }
    return text;
}

bool ps4_update_slot_install(const char* eboot_part, const char* sig_part, const char* version, long long size,
                             char* error, size_t error_size) {
    using namespace ps4dev;
    mkdir(kUpdDir, 0777);
    const std::string info_new = std::string(kUpdInfo) + ".new";
    if (FILE* f = fopen(info_new.c_str(), "w")) {
        fprintf(f, "version %s\nsize %lld\n", version, size);
        fflush(f);
        fsync(fileno(f)); // (0.8.0 agent I)
        fclose(f);
    } else {
        snprintf(error, error_size, "can't write %s", info_new.c_str());
        return false;
    }
    // The program first (a rename: the old update, if any, is replaced in one step), then its info.
    if (rename(eboot_part, kUpdEboot) != 0) {
        remove(info_new.c_str());
        snprintf(error, error_size, "can't move the download into place");
        return false;
    }
    rename(info_new.c_str(), kUpdInfo);
    rename(sig_part, kUpdSig);
    MakeRunnable(kUpdEboot); // (0.8.0 agent I: updater.cpp already fchmod'd the .part; this checks it)
    WriteBoots(0, kUpdBoots);
    remove(kUpdSkip);
    remove(kUpdBad);
    remove(kUpdBadWhy);
    Trace(std::string("update: v") + version + " installed in the update slot (" + std::to_string(size) + " bytes)");
    if (CheckUpdate() != kUpdReady) {
        snprintf(error, error_size, "the installed update doesn't check out");
        return false;
    }
    return true;
}

bool ps4_update_slot_restart(char* why, size_t why_size) {
    using namespace ps4dev;
    why[0] = 0;
    const UpdState u = CheckUpdate();
    if (u != kUpdReady) {
        snprintf(why, why_size, "the installed update doesn't check out");
        Trace("update: restart refused: update/eboot.bin not ready");
        return false;
    }
    Cache(kUpdEboot, Ident{});
    if (ExecInto(kUpdEboot))
        return true; // (tools/menu-test only)
    if (g_last_exec_rc != 0)
        snprintf(why, why_size, "the PS4 refused to start it (error 0x%08x), so it was set aside",
                 unsigned(g_last_exec_rc));
    else
        snprintf(why, why_size, "the PS4 didn't restart into it (it is tried again at the next start)");
    Cache(kAppEboot, Ident{});
    ps4_self_path(); // (where a crash restart goes now)
    return false;
}

} // extern "C"
