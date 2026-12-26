// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.7.0 (agent B): the in-app updater (see updater.h and RELEASING.md).
//
// Networking: the PS4's own HTTPS stack (libSceHttp + libSceSsl, loaded on first use), with the
// system's certificate store and certificate checks turned on (DECISIONS.md, 2026-12-08). A
// download is trusted only after its Ed25519 signature checks out against kReleasePublicKey, so
// even a broken TLS chain can't install anything the release key didn't sign.
//
// Everything slow runs on one background thread; the launcher's loop only looks at the state
// (ps4_updater_tick) and draws a dialog. tools/menu-test includes this file (file:// URLs stand in
// for the network there).

#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "ps4_dev.h"
#include "ps4_launcher.h"
#include "update_crypto.h"
#include "updater.h"
#include "ps4_text.h" // 0.9.0 (agent Y): languages

extern "C" void ps4_boot_trace(const char* stage);

#ifdef __OPENORBIS__
// libSceNet / libSceSsl / libSceHttp (OpenOrbis stubs; signatures as in the SDK's Http.h, Ssl.h
// and Net.h, with the few the SDK declares as void(void) written out).
extern "C" {
uint32_t sceSysmoduleLoadModuleInternal(uint32_t id);
int32_t sceNetInit();
int32_t sceNetPoolCreate(const char* name, int32_t size, int32_t flags);
int32_t sceSslInit(size_t pool_size);
int32_t sceHttpInit(int32_t net_pool, int32_t ssl_ctx, size_t pool_size);
int32_t sceHttpCreateTemplate(int32_t http_ctx, const char* user_agent, int32_t http_version, int32_t auto_proxy);
int32_t sceHttpDeleteTemplate(int32_t tmpl);
int32_t sceHttpCreateConnectionWithURL(int32_t tmpl, const char* url, bool keep_alive);
int32_t sceHttpDeleteConnection(int32_t conn);
int32_t sceHttpCreateRequestWithURL(int32_t conn, int32_t method, const char* url, uint64_t content_length);
int32_t sceHttpDeleteRequest(int32_t req);
int32_t sceHttpAddRequestHeader(int32_t id, const char* name, const char* value, int32_t mode);
int32_t sceHttpSetAutoRedirect(int32_t id, int32_t enable);
int32_t sceHttpSetResolveTimeOut(int32_t id, uint32_t usec);
int32_t sceHttpSetConnectTimeOut(int32_t id, uint32_t usec);
int32_t sceHttpSetSendTimeOut(int32_t id, uint32_t usec);
int32_t sceHttpSetRecvTimeOut(int32_t id, uint32_t usec);
int32_t sceHttpsEnableOption(int32_t id, uint32_t flags);
int32_t sceHttpSendRequest(int32_t req, const void* data, size_t size);
int32_t sceHttpGetStatusCode(int32_t req, int32_t* status);
int32_t sceHttpGetResponseContentLength(int32_t req, int32_t* result, uint64_t* length);
int32_t sceHttpGetAllResponseHeaders(int32_t req, char** headers, size_t* size);
int32_t sceHttpReadData(int32_t req, void* data, uint32_t size);
int32_t sceHttpAbortRequest(int32_t req);
int32_t sceHttpsGetSslError(int32_t id, int32_t* err, uint32_t* detail);
}
#endif

namespace upd {

// ============================================================================================
// THE RELEASE PUBLIC KEY: release public key (Ed25519), made 2026-12-17 with tools/release/keygen
// (RELEASING.md). If it were all zeros the updater would refuse to install. Only the PUBLIC key
// goes here; the private key never leaves the release maker's PC.
// ============================================================================================
constexpr uint8_t kReleasePublicKey[32] = {
    0x50, 0x81, 0xca, 0x5c, 0xc6, 0x42, 0x1d, 0xfb, 0xa9, 0xa3, 0xed, 0x05, 0x72, 0x93, 0x75, 0xe7,
    0xa2, 0xb6, 0x79, 0x8a, 0x07, 0x00, 0x51, 0xe5, 0x0d, 0x5d, 0x96, 0xb9, 0x09, 0x00, 0xa9, 0xb4,
};

constexpr const char* kApiUrl = "https://api.github.com/repos/OlusenBg/Omni-Station/releases/latest";
constexpr const char* kOffFlag = "/data/switch-emu/updater-off";
constexpr const char* kTestUrlFile = "/data/switch-emu/update-test-url";
constexpr const char* kTestKeyFile = "/data/switch-emu/update-test-key";
constexpr const char* kDir = "/data/switch-emu/update";
constexpr const char* kEbootPart = "/data/switch-emu/update/eboot.bin.part";
constexpr const char* kSigPart = "/data/switch-emu/update/eboot.bin.sig.part";
constexpr long long kMaxJson = 1 << 20;          // the release JSON (notes included) is a few KiB
constexpr long long kMaxSig = 4096;              // eboot.bin.sig is ~300 bytes
constexpr long long kMaxEboot = 1024LL << 20;    // eden-cli's eboot is ~60 MiB
constexpr long long kMinEboot = 1 << 20;
// libSceHttp HTTPS checks: server certificate, its name, not expired, not before its start, a known
// CA (SCE_HTTPS_FLAG_SERVER_VERIFY | CN_CHECK | NOT_AFTER_CHECK | NOT_BEFORE_CHECK | KNOWN_CA_CHECK).
constexpr uint32_t kHttpsVerifyFlags = 0x01 | 0x04 | 0x08 | 0x10 | 0x20;

bool g_sync = false; // tools/menu-test: the work runs on the caller's thread

void Trace(const std::string& text) {
    ps4_boot_trace(("update: " + text).c_str());
}

bool Exists(const char* path) {
    struct stat st;
    return stat(path, &st) == 0;
}

std::string FirstLine(const char* path) {
    char line[512] = "";
    if (FILE* f = fopen(path, "r")) {
        if (!fgets(line, sizeof(line), f))
            line[0] = 0;
        fclose(f);
    }
    line[strcspn(line, "\r\n")] = 0;
    std::string s = line;
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t'))
        s.pop_back();
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\t'))
        start++;
    return s.substr(start);
}

bool StartsWith(const std::string& s, const char* prefix) {
    return s.compare(0, strlen(prefix), prefix) == 0;
}

// "1.2.3" (digits and two dots, nothing else): the only versions a release may have.
bool PlainVersion(const std::string& v) {
    int dots = 0;
    bool digit = false;
    for (const char c : v) {
        if (c == '.') {
            if (!digit)
                return false;
            dots++, digit = false;
        } else if (c >= '0' && c <= '9') {
            digit = true;
        } else {
            return false;
        }
    }
    return dots == 2 && digit && v.size() < 24;
}

int HexValue(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

bool ParseHex(const std::string& text, uint8_t* out, size_t size) {
    if (text.size() != size * 2)
        return false;
    for (size_t i = 0; i < size; i++) {
        const int hi = HexValue(text[2 * i]), lo = HexValue(text[2 * i + 1]);
        if (hi < 0 || lo < 0)
            return false;
        out[i] = uint8_t(hi * 16 + lo);
    }
    return true;
}

std::string Hex(const uint8_t* p, size_t n) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; i++)
        s += d[p[i] >> 4], s += d[p[i] & 15];
    return s;
}

// --- JSON (just enough for GitHub's release object) ----------------------------------------------

struct Json {
    enum Type { kNull, kBool, kNumber, kString, kArray, kObject } type = kNull;
    std::string str;
    double num = 0;
    std::vector<Json> items;       // array
    std::vector<std::string> keys; // object: keys[i] -> values[i]
    std::vector<Json> values;
    const Json* Get(const char* key) const {
        for (size_t i = 0; i < keys.size(); i++)
            if (keys[i] == key)
                return &values[i];
        return nullptr;
    }
    std::string Str(const char* key) const {
        const Json* v = Get(key);
        return v && v->type == kString ? v->str : "";
    }
    long long Num(const char* key, long long fallback) const {
        const Json* v = Get(key);
        return v && v->type == kNumber ? (long long)v->num : fallback;
    }
};

class JsonParser {
public:
    JsonParser(const char* p, const char* end) : p_(p), end_(end) {}
    bool Parse(Json& out) {
        if (!Value(out, 0))
            return false;
        Space();
        return p_ == end_;
    }

private:
    void Space() {
        while (p_ < end_ && (*p_ == ' ' || *p_ == '\t' || *p_ == '\n' || *p_ == '\r'))
            p_++;
    }
    bool Literal(const char* word) {
        const size_t n = strlen(word);
        if (size_t(end_ - p_) < n || memcmp(p_, word, n) != 0)
            return false;
        p_ += n;
        return true;
    }
    static void Utf8(std::string& s, uint32_t c) {
        if (c < 0x80) {
            s += char(c);
        } else if (c < 0x800) {
            s += char(0xC0 | (c >> 6)), s += char(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            s += char(0xE0 | (c >> 12)), s += char(0x80 | ((c >> 6) & 0x3F)), s += char(0x80 | (c & 0x3F));
        } else {
            s += char(0xF0 | (c >> 18)), s += char(0x80 | ((c >> 12) & 0x3F));
            s += char(0x80 | ((c >> 6) & 0x3F)), s += char(0x80 | (c & 0x3F));
        }
    }
    bool Hex4(uint32_t& v) {
        if (end_ - p_ < 4)
            return false;
        v = 0;
        for (int i = 0; i < 4; i++) {
            const int h = HexValue(*p_++);
            if (h < 0)
                return false;
            v = v * 16 + uint32_t(h);
        }
        return true;
    }
    bool String(std::string& s) {
        if (p_ >= end_ || *p_ != '"')
            return false;
        p_++;
        while (p_ < end_ && *p_ != '"') {
            const char c = *p_++;
            if (c != '\\') {
                s += c;
                continue;
            }
            if (p_ >= end_)
                return false;
            const char e = *p_++;
            switch (e) {
            case '"': s += '"'; break;
            case '\\': s += '\\'; break;
            case '/': s += '/'; break;
            case 'b': s += '\b'; break;
            case 'f': s += '\f'; break;
            case 'n': s += '\n'; break;
            case 'r': s += '\r'; break;
            case 't': s += '\t'; break;
            case 'u': {
                uint32_t c1;
                if (!Hex4(c1))
                    return false;
                if (c1 >= 0xD800 && c1 < 0xDC00 && end_ - p_ >= 6 && p_[0] == '\\' && p_[1] == 'u') {
                    p_ += 2;
                    uint32_t c2;
                    if (!Hex4(c2))
                        return false;
                    c1 = (c2 >= 0xDC00 && c2 < 0xE000) ? 0x10000 + ((c1 - 0xD800) << 10) + (c2 - 0xDC00) : 0xFFFD;
                }
                Utf8(s, c1);
                break;
            }
            default: return false;
            }
        }
        if (p_ >= end_)
            return false;
        p_++;
        return true;
    }
    bool Value(Json& v, int depth) {
        if (depth > 32)
            return false;
        Space();
        if (p_ >= end_)
            return false;
        const char c = *p_;
        if (c == '{') {
            v.type = Json::kObject;
            p_++;
            Space();
            if (p_ < end_ && *p_ == '}')
                return p_++, true;
            for (;;) {
                Space();
                std::string key;
                if (!String(key))
                    return false;
                Space();
                if (p_ >= end_ || *p_++ != ':')
                    return false;
                Json item;
                if (!Value(item, depth + 1))
                    return false;
                v.keys.push_back(std::move(key));
                v.values.push_back(std::move(item));
                Space();
                if (p_ < end_ && *p_ == ',') {
                    p_++;
                    continue;
                }
                return p_ < end_ && *p_++ == '}';
            }
        }
        if (c == '[') {
            v.type = Json::kArray;
            p_++;
            Space();
            if (p_ < end_ && *p_ == ']')
                return p_++, true;
            for (;;) {
                Json item;
                if (!Value(item, depth + 1))
                    return false;
                v.items.push_back(std::move(item));
                Space();
                if (p_ < end_ && *p_ == ',') {
                    p_++;
                    continue;
                }
                return p_ < end_ && *p_++ == ']';
            }
        }
        if (c == '"') {
            v.type = Json::kString;
            return String(v.str);
        }
        if (Literal("true") || Literal("false")) {
            v.type = Json::kBool;
            return true;
        }
        if (Literal("null"))
            return true;
        if (c == '-' || (c >= '0' && c <= '9')) {
            char buf[40];
            size_t n = 0;
            while (p_ < end_ && n < sizeof(buf) - 1 && (isdigit((unsigned char)*p_) || strchr("+-.eE", *p_)))
                buf[n++] = *p_++;
            buf[n] = 0;
            v.type = Json::kNumber;
            v.num = strtod(buf, nullptr);
            return true;
        }
        return false;
    }
    const char* p_;
    const char* end_;
};

// --- Fetching: https:// / http:// (libSceHttp), file:// (tests) ----------------------------------

struct Fetched {
    int status = 0;         // HTTP status (file://: 200, or 404 if the file isn't there); 0: no answer
    std::string error;      // why there was no answer (or the body was cut short)
};

using Sink = std::function<bool(const void* data, size_t size, long long total)>; // false: stop

bool FetchFile(const std::string& url, const Sink& sink, long long max_bytes, Fetched& r) {
    const std::string path = url.substr(7); // file:///data/... -> /data/...
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        r.status = 404;
        return true;
    }
    r.status = 200;
    fseek(f, 0, SEEK_END);
    const long long total = ftell(f);
    fseek(f, 0, SEEK_SET);
    std::vector<char> buf(64 * 1024);
    long long got = 0;
    bool ok = true;
    for (;;) {
        const size_t n = fread(buf.data(), 1, buf.size(), f);
        if (n == 0)
            break;
        got += (long long)n;
        if (got > max_bytes) {
            r.error = "too large";
            ok = false;
            break;
        }
        if (!sink(buf.data(), n, total)) {
            r.error = "stopped";
            ok = false;
            break;
        }
    }
    fclose(f);
    return ok;
}

// 1.1.0 (agent BC): one request at a time over the PS4's HTTP library (the updater's check and the
// diagnosis reports both start in the background when the launcher opens).
std::mutex g_net_mutex;

#ifdef __OPENORBIS__
int g_http_ctx = -1;

bool NetInit(std::string& error) {
    if (g_http_ctx >= 0)
        return true;
    // The system modules (calling into one that isn't loaded kills the app: crashlog.cpp).
    const uint32_t ssl_mod = sceSysmoduleLoadModuleInternal(0x8000000B);  // ORBIS_SYSMODULE_INTERNAL_SSL
    const uint32_t http_mod = sceSysmoduleLoadModuleInternal(0x8000000A); // ORBIS_SYSMODULE_INTERNAL_HTTP
    char line[160];
    snprintf(line, sizeof(line), "network modules: ssl %#x, http %#x", unsigned(ssl_mod), unsigned(http_mod));
    Trace(line);
    if (int32_t(ssl_mod) < 0 || int32_t(http_mod) < 0) {
        error = "the PS4's HTTPS library didn't load";
        return false;
    }
    const int net = sceNetInit(); // (also done by Eden's start-up: "already initialised" is fine)
    const int pool = sceNetPoolCreate("omni-update", 64 * 1024, 0);
    const int ssl = pool >= 0 ? sceSslInit(256 * 1024) : -1;
    const int http = ssl >= 0 ? sceHttpInit(pool, ssl, 256 * 1024) : -1;
    snprintf(line, sizeof(line), "network init: net %#x, pool %#x, ssl %#x, http %#x", unsigned(net), unsigned(pool),
             unsigned(ssl), unsigned(http));
    Trace(line);
    if (http < 0) {
        error = "the PS4's HTTPS library didn't start";
        return false;
    }
    g_http_ctx = http; // kept for the app's lifetime (a few hundred KiB)
    return true;
}

// Location: from a 3xx answer's headers.
std::string Location(int req) {
    char* headers = nullptr;
    size_t size = 0;
    if (sceHttpGetAllResponseHeaders(req, &headers, &size) < 0 || !headers)
        return "";
    const std::string all(headers, size);
    size_t at = 0;
    while (at < all.size()) {
        size_t eol = all.find('\n', at);
        if (eol == std::string::npos)
            eol = all.size();
        std::string line = all.substr(at, eol - at);
        at = eol + 1;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.size() > 9 && strncasecmp(line.c_str(), "location:", 9) == 0) {
            size_t v = 9;
            while (v < line.size() && line[v] == ' ')
                v++;
            return line.substr(v);
        }
    }
    return "";
}

// One request; status, redirect target, body into sink. False: no usable answer.
// 1.1.0 (agent BC): post_body non-null: a POST of that body (Content-Type: application/json) instead
// of a GET; timeout_s > 0: that many seconds for each step instead of the updater's 10/15/30/30.
bool FetchOnce(const std::string& url, const char* accept, const Sink& sink, long long max_bytes, Fetched& r,
               std::string& redirect, const std::string* post_body = nullptr, int timeout_s = 0) {
    const bool https = StartsWith(url, "https://");
    const std::string agent = std::string("Omni-Station/") + ps4_running_version();
    const int tmpl = sceHttpCreateTemplate(g_http_ctx, agent.c_str(), 2 /* HTTP/1.1 */, 1);
    if (tmpl < 0) {
        r.error = "template " + std::to_string(tmpl);
        return false;
    }
    const uint32_t step_us = timeout_s > 0 ? uint32_t(timeout_s) * 1000u * 1000u : 0u;
    sceHttpSetResolveTimeOut(tmpl, step_us ? step_us : 10 * 1000 * 1000);
    sceHttpSetConnectTimeOut(tmpl, step_us ? step_us : 15 * 1000 * 1000);
    sceHttpSetSendTimeOut(tmpl, step_us ? step_us : 30 * 1000 * 1000);
    sceHttpSetRecvTimeOut(tmpl, step_us ? step_us : 30 * 1000 * 1000);
    sceHttpSetAutoRedirect(tmpl, 0); // redirects are followed below (each one checked and traced)
    char line[200];
    if (https) {
        const int rc = sceHttpsEnableOption(tmpl, kHttpsVerifyFlags);
        if (rc < 0) {
            snprintf(line, sizeof(line), "certificate checks couldn't be turned on (%#x)", unsigned(rc));
            r.error = line;
            sceHttpDeleteTemplate(tmpl);
            return false; // never without them
        }
    }
    bool ok = false;
    const int conn = sceHttpCreateConnectionWithURL(tmpl, url.c_str(), true);
    const int req = conn >= 0 ? sceHttpCreateRequestWithURL(conn, post_body ? 1 /* POST */ : 0 /* GET */, url.c_str(),
                                                            post_body ? uint64_t(post_body->size()) : 0)
                              : -1;
    if (conn < 0 || req < 0) {
        snprintf(line, sizeof(line), "bad URL (connection %#x, request %#x)", unsigned(conn), unsigned(req));
        r.error = line;
    } else {
        sceHttpAddRequestHeader(req, "Accept", accept, 0 /* overwrite */);
        if (post_body)
            sceHttpAddRequestHeader(req, "Content-Type", "application/json", 0 /* overwrite */);
        const int sent = post_body ? sceHttpSendRequest(req, post_body->data(), post_body->size())
                                   : sceHttpSendRequest(req, nullptr, 0);
        int status = 0;
        if (sent < 0) {
            int32_t ssl_err = 0;
            uint32_t ssl_detail = 0;
            if (https)
                sceHttpsGetSslError(req, &ssl_err, &ssl_detail);
            snprintf(line, sizeof(line), "no connection (%#x%s)", unsigned(sent),
                     https && ssl_err ? (", TLS error " + std::to_string(ssl_err) + " detail " +
                                         std::to_string(ssl_detail)).c_str()
                                      : "");
            r.error = line;
        } else if (sceHttpGetStatusCode(req, &status) < 0) {
            r.error = "no status";
        } else {
            r.status = status;
            if (status >= 300 && status < 400) {
                redirect = Location(req);
                ok = !redirect.empty();
                if (!ok)
                    r.error = "redirect without a target";
            } else if (status != 200) {
                ok = true; // (the caller decides what a 404 means)
            } else {
                int32_t has_length = -1;
                uint64_t length = 0;
                const long long total =
                    sceHttpGetResponseContentLength(req, &has_length, &length) >= 0 && has_length == 0 ? (long long)length
                                                                                                          : -1;
                if (total > max_bytes) {
                    r.error = "too large (" + std::to_string(total) + " bytes)";
                } else {
                    std::vector<char> buf(64 * 1024);
                    long long got = 0;
                    ok = true;
                    for (;;) {
                        const int n = sceHttpReadData(req, buf.data(), uint32_t(buf.size()));
                        if (n < 0) {
                            snprintf(line, sizeof(line), "download cut short (%#x)", unsigned(n));
                            r.error = line;
                            ok = false;
                            break;
                        }
                        if (n == 0)
                            break;
                        got += n;
                        if (got > max_bytes || !sink(buf.data(), size_t(n), total)) {
                            r.error = got > max_bytes ? "too large" : "stopped";
                            sceHttpAbortRequest(req);
                            ok = false;
                            break;
                        }
                    }
                }
            }
        }
    }
    if (req >= 0)
        sceHttpDeleteRequest(req);
    if (conn >= 0)
        sceHttpDeleteConnection(conn);
    sceHttpDeleteTemplate(tmpl);
    return ok;
}
#endif

// GET url (following up to 5 redirects). allow_plain: http:// and file:// allowed (the dev test
// URL only); real releases are https:// all the way.
bool Fetch(std::string url, const char* accept, const Sink& sink, long long max_bytes, bool allow_plain, Fetched& r) {
    for (int hop = 0; hop <= 5; hop++) {
        const bool https = StartsWith(url, "https://");
        if (!https && !(allow_plain && (StartsWith(url, "http://") || StartsWith(url, "file://")))) {
            r.error = "refused a non-HTTPS address";
            Trace("refused " + url.substr(0, 120) + " (not https://)");
            return false;
        }
        if (StartsWith(url, "file://"))
            return FetchFile(url, sink, max_bytes, r);
#ifdef __OPENORBIS__
        std::unique_lock net_lock(g_net_mutex); // (1.1.0 agent BC)
        if (!NetInit(r.error))
            return false;
        std::string redirect;
        r = Fetched{};
        const bool ok = FetchOnce(url, accept, sink, max_bytes, r, redirect);
        net_lock.unlock();
        if (!ok || redirect.empty())
            return ok;
        if (redirect[0] == '/') { // a path on the same server
            const size_t host_end = url.find('/', url.find("://") + 3);
            redirect = url.substr(0, host_end) + redirect;
        }
        const size_t host_end = redirect.find('/', redirect.find("://") == std::string::npos ? 0 : redirect.find("://") + 3);
        Trace("redirect " + std::to_string(r.status) + " -> " + redirect.substr(0, host_end));
        url = redirect;
#else
        (void)accept;
        r.error = "no network in this build";
        return false;
#endif
    }
    r.error = "too many redirects";
    return false;
}

// 1.1.0 (agent BC): POST a JSON body once (diagnosis.cpp's reports). https:// only, unless allow_plain
// (the dev test URL): then http:// too, and file:// writes the body to that file (tools/menu-test).
// No redirects followed. Returns the HTTP status (0: no answer, error says why).
int PostJson(const std::string& url, const std::string& body, int timeout_s, bool allow_plain, std::string& error) {
    const bool https = StartsWith(url, "https://");
    if (!https && !(allow_plain && (StartsWith(url, "http://") || StartsWith(url, "file://")))) {
        error = "refused a non-HTTPS address";
        return 0;
    }
    if (StartsWith(url, "file://")) {
        FILE* f = fopen(url.substr(7).c_str(), "w");
        if (!f) {
            error = "can't write the test file";
            return 0;
        }
        const bool ok = fwrite(body.data(), 1, body.size(), f) == body.size();
        fclose(f);
        return ok ? 200 : 0;
    }
#ifdef __OPENORBIS__
    std::lock_guard net_lock(g_net_mutex);
    Fetched r;
    if (!NetInit(r.error)) {
        error = r.error;
        return 0;
    }
    std::string redirect;
    std::string answer;
    FetchOnce(url, "application/json",
              [&](const void* d, size_t n, long long) {
                  answer.append(static_cast<const char*>(d), n);
                  return true;
              },
              4096, r, redirect, &body, timeout_s);
    error = r.error;
    return r.status;
#else
    (void)timeout_s;
    error = "no network in this build";
    return 0;
#endif
}

// --- The release -----------------------------------------------------------------------------

struct Asset {
    std::string url;
    long long size = -1;
};

struct Release {
    std::string version; // "1.0.1" (the tag without its v)
    std::string notes;   // the release text, markdown
    Asset eboot, sig;
};

// The release notes' first lines, as plain text for the dialog.
std::string NotesPreview(const std::string& notes) {
    std::string out;
    int lines = 0;
    size_t at = 0;
    while (at < notes.size() && lines < 5) {
        size_t eol = notes.find('\n', at);
        if (eol == std::string::npos)
            eol = notes.size();
        std::string line = notes.substr(at, eol - at);
        at = eol + 1;
        std::string clean;
        for (size_t i = 0; i < line.size(); i++) {
            const char c = line[i];
            if (c == '\r' || c == '`' || (c == '*' && i + 1 < line.size() && line[i + 1] == '*'))
                continue;
            if (c == '*' && i > 0 && line[i - 1] == '*')
                continue;
            if (c == '\t')
                clean += ' ';
            else
                clean += c;
        }
        size_t s = 0;
        while (s < clean.size() && (clean[s] == ' ' || clean[s] == '#'))
            s++;
        clean = clean.substr(s);
        if (StartsWith(clean, "* ") || StartsWith(clean, "+ "))
            clean[0] = '-';
        if (clean.empty())
            continue;
        if (out.empty()) { // the dialog says "What's new:" itself
            std::string lower;
            for (const char c : clean)
                lower += char(tolower((unsigned char)c));
            if (lower == "what's new" || lower == "what's new:" || lower == "whats new" || lower == "changes" ||
                lower == "changelog")
                continue;
        }
        if (clean.size() > 110)
            clean = clean.substr(0, 107) + "...";
        out += (out.empty() ? "" : "\n") + clean;
        lines++;
    }
    return out;
}

// --- The state the launcher shows ------------------------------------------------------------

enum Phase {
    kIdle,
    kChecking,
    kNoRelease,     // 404: nothing released yet
    kUpToDate,
    kAvailable,     // a newer release: ask
    kCheckFailed,
    kInstalling,
    kInstalled,     // restart into it
    kInstallFailed,
    kRestartFailed, // 0.8.0 (agent I): installed, but the restart into it didn't happen
};

struct State {
    std::mutex mutex;
    Phase phase = kIdle;
    bool manual = false;    // started from Settings (else: at launch, silent unless there's news)
    bool shown = false;     // the dialog for this phase is up
    Release release;
    std::string detail;     // an error's details
    std::atomic<long long> done{0}, total{0};
    std::atomic<bool> cancel{false};
    std::atomic<bool> busy{false};
} g;

bool g_first_tick = true;
std::string g_value = "";       // Settings row
std::string g_dialog_title, g_dialog_body;
double g_restart_at = 0;        // after "installed": restart when the clock passes this
std::string g_notice;           // a rollback notice waiting to be shown

const char* RunningVersion() {
    const char* v = ps4_running_version();
    return v && v[0] ? v : "0.0.0";
}

bool TestMode(std::string* url = nullptr) {
    const std::string u = FirstLine(kTestUrlFile);
    if (url && !u.empty()) // (only then: without the flag, *url keeps the GitHub URL)
        *url = u;
    return !u.empty();
}

// The address the check asks (at launch and from Settings): GitHub, or the dev test URL.
std::string CheckUrl(bool* test = nullptr) {
    std::string url = kApiUrl;
    const bool t = TestMode(&url);
    if (test)
        *test = t;
    return url;
}

// The key a download must be signed with; false while only the placeholder is compiled in.
bool ReleaseKey(uint8_t key[32], bool& test_key) {
    test_key = false;
    if (TestMode()) {
        const std::string hex = FirstLine(kTestKeyFile);
        if (!hex.empty()) {
            if (ParseHex(hex, key, 32)) {
                test_key = true;
                return true;
            }
            Trace("update-test-key is not 64 hex digits: ignored");
        }
    }
    memcpy(key, kReleasePublicKey, 32);
    for (int i = 0; i < 32; i++)
        if (key[i] != 0)
            return true;
    return false; // all zeros: no key
}

void SetPhase(Phase p, const std::string& detail = "") {
    std::lock_guard lock(g.mutex);
    g.phase = p;
    g.detail = detail;
    g.shown = false;
}

// --- Worker: check ---------------------------------------------------------------------------

void CheckWork() {
    bool test = false;
    const std::string url = CheckUrl(&test);
    if (test)
        Trace("TEST URL in use (update-test-url): " + url.substr(0, 160));
    Trace(std::string("check ") + (test ? "test URL" : "GitHub") + ", running v" + RunningVersion());
    std::string body;
    Fetched r;
    const bool ok = Fetch(url, "application/vnd.github+json",
                          [&](const void* d, size_t n, long long) {
                              body.append(static_cast<const char*>(d), n);
                              return true;
                          },
                          kMaxJson, test, r);
    if (ok && r.status == 404) {
        Trace("result: no release yet (404)");
        SetPhase(kNoRelease);
        return;
    }
    if (!ok || r.status != 200) {
        const std::string why = !ok ? r.error : "the server answered " + std::to_string(r.status);
        Trace("result: check failed - " + why);
        SetPhase(kCheckFailed, why);
        return;
    }
    Json root;
    JsonParser parser(body.data(), body.data() + body.size());
    if (!parser.Parse(root) || root.type != Json::kObject) {
        Trace("result: the release information couldn't be read (" + std::to_string(body.size()) + " bytes)");
        SetPhase(kCheckFailed, "the release information couldn't be read");
        return;
    }
    Release rel;
    std::string tag = root.Str("tag_name");
    rel.version = tag.size() > 1 && (tag[0] == 'v' || tag[0] == 'V') ? tag.substr(1) : tag;
    rel.notes = root.Str("body");
    if (const Json* assets = root.Get("assets"); assets && assets->type == Json::kArray)
        for (const Json& a : assets->items) {
            const std::string name = a.Str("name");
            Asset* slot = name == "eboot.bin" ? &rel.eboot : name == "eboot.bin.sig" ? &rel.sig : nullptr;
            if (slot) {
                slot->url = a.Str("browser_download_url");
                slot->size = a.Num("size", -1);
            }
        }
    if (!PlainVersion(rel.version)) {
        Trace("result: latest release tag \"" + tag.substr(0, 40) + "\" is not vM.m.p: ignored");
        SetPhase(kCheckFailed, "the latest release has no version number (" + tag.substr(0, 40) + ")");
        return;
    }
    const int cmp = ps4_version_compare(rel.version.c_str(), RunningVersion());
    Trace("result: latest v" + rel.version + ", running v" + RunningVersion() +
          (cmp > 0 ? " - newer" : " - not newer") + (rel.eboot.url.empty() ? ", no eboot.bin asset" : "") +
          (rel.sig.url.empty() ? ", no eboot.bin.sig asset" : ""));
    {
        std::lock_guard lock(g.mutex);
        g.release = rel;
    }
    SetPhase(cmp > 0 ? kAvailable : kUpToDate);
}

// --- Worker: install -------------------------------------------------------------------------

bool InstallWork(std::string& why) {
    Release rel;
    {
        std::lock_guard lock(g.mutex);
        rel = g.release;
    }
    const bool test = TestMode();
    uint8_t key[32];
    bool test_key = false;
    if (!ReleaseKey(key, test_key)) {
        why = "this build has no release key, so it can't check updates";
        Trace("install refused: the release public key is all zeros");
        return false;
    }
    if (test_key)
        Trace("TEST key in use (update-test-key)");
    if (rel.eboot.url.empty() || rel.sig.url.empty()) {
        why = "the release has no eboot.bin / eboot.bin.sig";
        return false;
    }
    mkdir("/data/switch-emu", 0777);
    mkdir(kDir, 0777);
    remove(kEbootPart);
    remove(kSigPart);
    // 1. The signature file (small).
    Trace("download eboot.bin.sig");
    std::string sig_text;
    Fetched r;
    if (!Fetch(rel.sig.url, "application/octet-stream",
               [&](const void* d, size_t n, long long) {
                   sig_text.append(static_cast<const char*>(d), n);
                   return true;
               },
               kMaxSig, test, r) ||
        r.status != 200) {
        why = "the signature couldn't be downloaded (" + (r.error.empty() ? std::to_string(r.status) : r.error) + ")";
        Trace("download eboot.bin.sig failed: " + why);
        return false;
    }
    std::string s_version, s_sha, s_sig;
    long long s_size = -1;
    for (size_t at = 0; at < sig_text.size();) {
        size_t eol = sig_text.find('\n', at);
        if (eol == std::string::npos)
            eol = sig_text.size();
        std::string line = sig_text.substr(at, eol - at);
        at = eol + 1;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (StartsWith(line, "version "))
            s_version = line.substr(8);
        else if (StartsWith(line, "size "))
            s_size = atoll(line.c_str() + 5);
        else if (StartsWith(line, "sha256 "))
            s_sha = line.substr(7);
        else if (StartsWith(line, "ed25519 "))
            s_sig = line.substr(8);
    }
    uint8_t want_sha[32], signature[64];
    if (!StartsWith(sig_text, "omni-station-signature 1\n") || !ParseHex(s_sha, want_sha, 32) ||
        !ParseHex(s_sig, signature, 64) || s_size < kMinEboot || s_size > kMaxEboot) {
        why = "the signature file is damaged";
        Trace("verify: eboot.bin.sig unreadable");
        return false;
    }
    if (s_version != rel.version) {
        why = "the signature is for v" + s_version.substr(0, 20) + ", not v" + rel.version;
        Trace("verify: " + why);
        return false;
    }
    if (rel.eboot.size >= 0 && rel.eboot.size != s_size) {
        why = "eboot.bin's size doesn't match its signature";
        Trace("verify: asset size " + std::to_string(rel.eboot.size) + " != signed size " + std::to_string(s_size));
        return false;
    }
    // 2. The program, into eboot.bin.part, hashed on the way.
    Trace("download eboot.bin (" + std::to_string(s_size) + " bytes)");
    FILE* out = fopen(kEbootPart, "wb");
    if (!out) {
        why = "can't write to /data/switch-emu/update";
        return false;
    }
    updcrypto::Sha256 sha;
    long long got = 0;
    bool write_ok = true;
    g.total = s_size;
    g.done = 0;
    const bool fetched = Fetch(rel.eboot.url, "application/octet-stream",
                               [&](const void* d, size_t n, long long) {
                                   if (g.cancel)
                                       return false;
                                   if (fwrite(d, 1, n, out) != n) {
                                       write_ok = false;
                                       return false;
                                   }
                                   sha.Update(d, n);
                                   got += (long long)n;
                                   g.done = got;
                                   return true;
                               },
                               s_size, test, r);
    // 0.8.0 (agent I): on the storage before it is renamed into place and LoadExec'd, and runnable
    // like an FTP upload (-rwxrwxrwx; fopen makes -rw-rw-rw-, the first install test never started).
    if (fflush(out) != 0 || fsync(fileno(out)) != 0)
        write_ok = false;
    if (fchmod(fileno(out), 0777) != 0)
        Trace("eboot.bin.part: chmod 0777 failed (tried again before the restart)");
    if (fclose(out) != 0)
        write_ok = false;
    if (g.cancel) {
        remove(kEbootPart);
        why = "cancelled";
        Trace("download cancelled");
        return false;
    }
    if (!fetched || r.status != 200 || !write_ok || got != s_size) {
        remove(kEbootPart);
        why = !write_ok ? "not enough space on the PS4's storage?"
                        : "the download failed (" + (r.error.empty() ? "status " + std::to_string(r.status) : r.error) + ")";
        Trace("download eboot.bin failed: got " + std::to_string(got) + " of " + std::to_string(s_size) + " bytes, " +
              why);
        return false;
    }
    // 3. Hash and signature (over SHA-256 || version, see tools/release/omni_release.py).
    uint8_t have_sha[32];
    sha.Final(have_sha);
    if (memcmp(have_sha, want_sha, 32) != 0) {
        remove(kEbootPart);
        why = "the download is damaged (SHA-256 differs)";
        Trace("verify: SHA-256 " + Hex(have_sha, 32) + " != signed " + s_sha);
        return false;
    }
    std::vector<uint8_t> msg(have_sha, have_sha + 32);
    msg.insert(msg.end(), rel.version.begin(), rel.version.end());
    if (!updcrypto::Ed25519Verify(signature, msg.data(), msg.size(), key)) {
        remove(kEbootPart);
        why = "the signature is not valid - not installed";
        Trace("verify: Ed25519 signature INVALID (key " + Hex(key, 4) + "...)");
        return false;
    }
    Trace("verify: SHA-256 and signature OK (v" + rel.version + ")");
    // The signature file next to it, then the slot (ps4_dev.cpp).
    if (FILE* f = fopen(kSigPart, "w")) {
        fwrite(sig_text.data(), 1, sig_text.size(), f);
        fclose(f);
    }
    char error[160] = "";
    if (!ps4_update_slot_install(kEbootPart, kSigPart, rel.version.c_str(), s_size, error, sizeof(error))) {
        why = error;
        Trace(std::string("install failed: ") + error);
        return false;
    }
    return true;
}

void Run(void (*work)()) {
    g.busy = true;
    if (g_sync) {
        work();
        g.busy = false;
        return;
    }
    std::thread([work] {
        work();
        g.busy = false;
    }).detach();
}

void StartCheck(bool manual) {
    if (g.busy) {
        // The check at start is still running: this one shows its result.
        std::lock_guard lock(g.mutex);
        if (g.phase == kChecking && manual && !g.manual)
            g.manual = true, g.shown = false;
        return;
    }
    {
        std::lock_guard lock(g.mutex);
        g.manual = manual;
        g.phase = kChecking;
        g.shown = false;
    }
    Run([] { CheckWork(); });
}

void StartInstall() {
    if (g.busy)
        return;
    g.cancel = false;
    g.done = 0;
    g.total = 0;
    SetPhase(kInstalling);
    Run([] {
        std::string why;
        if (InstallWork(why)) {
            SetPhase(kInstalled);
        } else {
            remove(kSigPart);
            SetPhase(kInstallFailed, why);
        }
    });
}

double Now() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return double(ts.tv_sec) + double(ts.tv_nsec) / 1e9;
}

std::string g_dialog_buttons;

// (unchanged text: nothing to redraw)
bool g_can_install = false; // the "available" dialog offers Install (0.9.0 agent Y)

void Dialog(const std::string& title, const std::string& body, const char* confirm, const char* cancel) {
    const std::string buttons = std::string(confirm ? confirm : "") + "|" + (cancel ? cancel : "");
    if (title == g_dialog_title && body == g_dialog_body && buttons == g_dialog_buttons)
        return;
    g_dialog_title = title, g_dialog_body = body, g_dialog_buttons = buttons;
    ps4_launcher_dialog(g_dialog_title.c_str(), g_dialog_body.c_str(), confirm, cancel);
}

void CloseDialog() {
    ps4_launcher_dialog(nullptr, nullptr, nullptr, nullptr);
    g_dialog_title.clear(), g_dialog_body.clear(), g_dialog_buttons.clear();
}

bool Tick(uint32_t pressed) {
    constexpr uint32_t kCross = 0x4000, kCircle = 0x2000;
    if (g_first_tick) {
        g_first_tick = false;
        g_notice = ps4_update_slot_notice();
        if (Exists(kOffFlag)) {
            Trace("check at start off (updater-off)");
        } else if (!ps4_started_from_home()) {
            // (restarted by the app, e.g. after a game: checked when the app was started)
        } else {
            Trace("check at start on (off switch updater-off)");
            StartCheck(false);
        }
    }
    // A rollback notice first (shown once).
    if (!g_notice.empty()) {
        if (g_dialog_title.empty())
            Dialog(Tr("Update set aside"), g_notice, N_("OK"), nullptr);
        if (pressed & (kCross | kCircle)) {
            g_notice.clear();
            CloseDialog();
            ps4_sound_play(kSoundConfirm);
        }
        return true;
    }
    std::unique_lock lock(g.mutex);
    const Phase phase = g.phase;
    const bool manual = g.manual;
    const Release rel = g.release;
    const std::string detail = g.detail;
    const bool first = !g.shown;
    g.shown = true;
    lock.unlock();

    char text[480];
    switch (phase) {
    case kIdle:
        g_value = std::string("v") + RunningVersion();
        return false;
    case kChecking:
        g_value = Tr("Checking...");
        if (!manual)
            return false;
        if (first)
            Dialog(Tr("Check for updates"), Tr("Checking for a new version of Omni-Station..."), nullptr, N_("Close"));
        if (pressed & kCircle) { // (the check finishes in the background, silently)
            std::lock_guard l(g.mutex);
            g.manual = false;
            CloseDialog();
            ps4_sound_play(kSoundBack);
        }
        return true;
    case kNoRelease:
        g_value = TrF("v{} (no release yet)", RunningVersion());
        if (!manual)
            return false;
        if (first)
            Dialog(Tr("Check for updates"), Tr("This is not released yet, you might be a beta tester then!"), N_("OK"), nullptr);
        break;
    case kUpToDate:
        g_value = TrF("v{} (up to date)", RunningVersion());
        if (!manual)
            return false;
        if (first)
            Dialog(Tr("Check for updates"), TrF("Omni-Station is up to date (v{}).", RunningVersion()), N_("OK"), nullptr);
        break;
    case kCheckFailed:
        g_value = Tr("Couldn't check");
        if (!manual)
            return false;
        if (first)
            Dialog(Tr("Couldn't check for updates"),
                   std::string(Tr("Is the PS4 connected to the internet? Try again later.")) + "\n(" + detail + ")", N_("OK"), nullptr);
        break;
    case kAvailable: {
        g_value = TrF("v{} available", rel.version);
        if (first) {
            // At launch, a version that already failed to start here isn't offered again.
            if (!manual && rel.version == ps4_update_bad_version()) {
                Trace("v" + rel.version + " was set aside on this PS4 before: not offered at start");
                std::lock_guard l(g.mutex);
                g.phase = kIdle;
                return false;
            }
            uint8_t key[32];
            bool test_key;
            std::string body;
            const std::string notes = NotesPreview(rel.notes);
            if (!notes.empty())
                body += std::string(Tr("What's new:")) + "\n" + notes + "\n\n";
            g_can_install = false; // (0.9.0 agent Y: a flag - the body is translated now)
            if (!ReleaseKey(key, test_key)) {
                // 1.1.0 (agent AF): names both versions ({1} the new one, {2} the running one).
                body += TrF("A newer version (v{1}) is out, but this build (v{2}) can't install it by itself. "
                            "Install the new version's .pkg by hand.",
                            rel.version, RunningVersion());
                Dialog(TrF("Omni-Station {} is available", rel.version), body, N_("OK"), nullptr);
            } else if (rel.eboot.url.empty() || rel.sig.url.empty()) {
                body += Tr("This release can't be installed from here. Install its .pkg by hand.");
                Dialog(TrF("Omni-Station {} is available", rel.version), body, N_("OK"), nullptr);
            } else {
                body += Tr("Install now?");
                g_can_install = true;
                Dialog(TrF("Omni-Station {} is available", rel.version), body, N_("Install"), N_("Later"));
            }
        }
        const bool can_install = g_can_install && !g_dialog_body.empty();
        if ((pressed & kCross) && can_install) {
            Trace("user: install v" + rel.version);
            ps4_sound_play(kSoundConfirm);
            StartInstall();
            return true;
        }
        if (pressed & (kCross | kCircle)) {
            Trace(std::string("user: ") + (can_install ? "later" : "OK") + " (v" + rel.version + ")");
            ps4_sound_play(kSoundBack);
            CloseDialog();
            std::lock_guard l(g.mutex);
            g.phase = kIdle;
        }
        return true;
    }
    case kInstalling: {
        const long long done = g.done, total = g.total;
        if (total > 0)
            snprintf(text, sizeof(text), "%s", TrF("Downloading... {} of {} MB", done >> 20, total >> 20).c_str());
        else
            snprintf(text, sizeof(text), "%s", Tr("Getting ready..."));
        g_value = Tr("Installing...");
        Dialog(TrF("Installing Omni-Station {}", rel.version), text, nullptr, g.cancel ? nullptr : N_("Cancel"));
        if ((pressed & kCircle) && !g.cancel) {
            Trace("user: cancel the download");
            g.cancel = true;
            ps4_sound_play(kSoundBack);
        }
        return true;
    }
    case kInstalled: {
        g_value = TrF("v{} installed", rel.version);
        static bool dev_first = false;
        if (first)
            dev_first = strcmp(ps4_self_path(), "/data/switch-emu/dev/eboot.bin") == 0;
        if (first) {
            if (dev_first) {
                Trace("installed; a dev build runs first, so no restart");
                Dialog(TrF("Omni-Station {} is installed", rel.version),
                       Tr("A dev build (Settings > Tools > Dev build) runs first. Turn it off to use the update."), N_("OK"),
                       nullptr);
            } else {
                Dialog(TrF("Omni-Station {} is installed", rel.version), Tr("Restarting Omni-Station to start it..."), nullptr,
                       nullptr);
                g_restart_at = Now() + 1.5;
            }
        }
        if (dev_first) {
            if (pressed & (kCross | kCircle)) {
                CloseDialog();
                std::lock_guard l(g.mutex);
                g.phase = kIdle;
            }
            return true;
        }
        if (g_restart_at > 0 && Now() >= g_restart_at) {
            g_restart_at = 0;
            Trace("restart into v" + rel.version);
            char why[160] = "";
            if (!ps4_update_slot_restart(why, sizeof(why))) {
                Trace(std::string("restart failed: ") + why + " - staying in this version");
                SetPhase(kRestartFailed, why);
            }
        }
        return true;
    }
    case kRestartFailed:
        g_value = Tr("Update failed");
        if (first)
            Dialog(Tr("Omni-Station couldn't restart"),
                   TrF("v{} couldn't be started: {}.", rel.version, detail) + "\n" +
                       Tr("You can keep using this version. If it keeps happening, install the new .pkg by hand."),
                   N_("OK"), nullptr);
        break;
    case kInstallFailed:
        g_value = Tr("Update failed");
        if (first)
            Dialog(Tr("The update wasn't installed"),
                   detail == "cancelled" ? std::string(Tr("Cancelled. Nothing was changed."))
                                         : std::string(Tr("Nothing was changed.")) + " (" + detail + ")",
                   N_("OK"), nullptr);
        break;
    }
    // A result with an OK button: it closes it.
    if (pressed & (kCross | kCircle)) {
        ps4_sound_play(kSoundConfirm);
        CloseDialog();
        std::lock_guard l(g.mutex);
        g.phase = kIdle;
        g.manual = false;
    }
    return true;
}

} // namespace upd

extern "C" {

bool ps4_updater_tick(uint32_t pressed) {
    return upd::Tick(pressed);
}

void ps4_updater_check_now() {
    upd::Trace("Settings: check for updates");
    upd::StartCheck(true);
}

int ps4_http_post_json(const char* url, const char* body, size_t size, int timeout_s, bool allow_plain, char* error,
                       size_t error_size) {
    std::string why;
    const int status = upd::PostJson(url ? url : "", std::string(body ? body : "", body ? size : 0), timeout_s,
                                     allow_plain, why);
    if (error && error_size)
        snprintf(error, error_size, "%s", why.c_str());
    return status;
}

const char* ps4_updater_settings_value() {
    if (upd::g_value.empty())
        upd::g_value = std::string("v") + upd::RunningVersion();
    return upd::g_value.c_str();
}

} // extern "C"
