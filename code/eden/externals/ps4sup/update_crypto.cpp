// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SHA-256 / SHA-512 (FIPS 180-4) and Ed25519 signature verification. The curve arithmetic follows
// TweetNaCl (Bernstein, van Gastel, Janssen, Lange, Schwabe, Smetsers; public domain), verify path
// only, plus a canonical-S check. The constants were generated from their definitions (cube and
// square roots of primes; d, 2d, the base point and sqrt(-1) mod 2^255-19) and the whole file is
// checked against OpenSSL / Python by tools/release/selftest (see RELEASING.md).

#include "update_crypto.h"

#include <cstring>

namespace updcrypto {

namespace {

constexpr uint32_t kK256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98,
    0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8,
    0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819,
    0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
    0xc67178f2};

constexpr uint64_t kK512[80] = {
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL, 0x3956c25bf348b538ULL,
    0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL, 0xd807aa98a3030242ULL, 0x12835b0145706fbeULL,
    0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL, 0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL,
    0xc19bf174cf692694ULL, 0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL, 0x983e5152ee66dfabULL,
    0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL, 0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL,
    0x06ca6351e003826fULL, 0x142929670a0e6e70ULL, 0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL,
    0x53380d139d95b3dfULL, 0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL, 0xd192e819d6ef5218ULL,
    0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL, 0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL,
    0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL, 0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL,
    0x682e6ff3d6b2b8a3ULL, 0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL, 0xca273eceea26619cULL,
    0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL, 0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL,
    0x113f9804bef90daeULL, 0x1b710b35131c471bULL, 0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL,
    0x431d67c49c100d4cULL, 0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL};

inline uint32_t Ror32(uint32_t x, int n) {
    return (x >> n) | (x << (32 - n));
}
inline uint64_t Ror64(uint64_t x, int n) {
    return (x >> n) | (x << (64 - n));
}

} // namespace

// --- SHA-256 -------------------------------------------------------------------------------------

Sha256::Sha256() {
    static constexpr uint32_t kH[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                       0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(h_, kH, sizeof(h_));
}

void Sha256::Block(const uint8_t* p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = uint32_t(p[4 * i]) << 24 | uint32_t(p[4 * i + 1]) << 16 | uint32_t(p[4 * i + 2]) << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        const uint32_t s0 = Ror32(w[i - 15], 7) ^ Ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = Ror32(w[i - 2], 17) ^ Ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], h = h_[7];
    for (int i = 0; i < 64; i++) {
        const uint32_t t1 = h + (Ror32(e, 6) ^ Ror32(e, 11) ^ Ror32(e, 25)) + ((e & f) ^ (~e & g)) + kK256[i] + w[i];
        const uint32_t t2 = (Ror32(a, 2) ^ Ror32(a, 13) ^ Ror32(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g, g = f, f = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
    }
    h_[0] += a, h_[1] += b, h_[2] += c, h_[3] += d, h_[4] += e, h_[5] += f, h_[6] += g, h_[7] += h;
}

void Sha256::Update(const void* data, size_t size) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    total_ += size;
    while (size > 0) {
        if (used_ == 0 && size >= 64) {
            Block(p);
            p += 64, size -= 64;
            continue;
        }
        const size_t n = size < 64 - used_ ? size : 64 - used_;
        memcpy(buf_ + used_, p, n);
        used_ += n, p += n, size -= n;
        if (used_ == 64)
            Block(buf_), used_ = 0;
    }
}

void Sha256::Final(uint8_t out[32]) {
    const uint64_t bits = total_ * 8;
    const uint8_t one = 0x80, zero = 0;
    Update(&one, 1);
    while (used_ != 56)
        Update(&zero, 1);
    uint8_t len[8];
    for (int i = 0; i < 8; i++)
        len[i] = uint8_t(bits >> (56 - 8 * i));
    Update(len, 8);
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < 4; j++)
            out[4 * i + j] = uint8_t(h_[i] >> (24 - 8 * j));
}

// --- SHA-512 (Ed25519's hash) --------------------------------------------------------------------

Sha512::Sha512() {
    static constexpr uint64_t kH[8] = {0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL,
                                       0xa54ff53a5f1d36f1ULL, 0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL,
                                       0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL};
    memcpy(h_, kH, sizeof(h_));
}

void Sha512::Block(const uint8_t* p) {
    uint64_t w[80];
    for (int i = 0; i < 16; i++) {
        w[i] = 0;
        for (int j = 0; j < 8; j++)
            w[i] = (w[i] << 8) | p[8 * i + j];
    }
    for (int i = 16; i < 80; i++) {
        const uint64_t s0 = Ror64(w[i - 15], 1) ^ Ror64(w[i - 15], 8) ^ (w[i - 15] >> 7);
        const uint64_t s1 = Ror64(w[i - 2], 19) ^ Ror64(w[i - 2], 61) ^ (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint64_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], h = h_[7];
    for (int i = 0; i < 80; i++) {
        const uint64_t t1 = h + (Ror64(e, 14) ^ Ror64(e, 18) ^ Ror64(e, 41)) + ((e & f) ^ (~e & g)) + kK512[i] + w[i];
        const uint64_t t2 = (Ror64(a, 28) ^ Ror64(a, 34) ^ Ror64(a, 39)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g, g = f, f = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
    }
    h_[0] += a, h_[1] += b, h_[2] += c, h_[3] += d, h_[4] += e, h_[5] += f, h_[6] += g, h_[7] += h;
}

void Sha512::Update(const void* data, size_t size) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    total_ += size;
    while (size > 0) {
        const size_t n = size < 128 - used_ ? size : 128 - used_;
        memcpy(buf_ + used_, p, n);
        used_ += n, p += n, size -= n;
        if (used_ == 128)
            Block(buf_), used_ = 0;
    }
}

void Sha512::Final(uint8_t out[64]) {
    const uint64_t bits = total_ * 8; // (messages here are far below 2^61 bytes: the high half is 0)
    const uint8_t one = 0x80, zero = 0;
    Update(&one, 1);
    while (used_ != 112)
        Update(&zero, 1);
    uint8_t len[16] = {};
    for (int i = 0; i < 8; i++)
        len[8 + i] = uint8_t(bits >> (56 - 8 * i));
    Update(len, 16);
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < 8; j++)
            out[8 * i + j] = uint8_t(h_[i] >> (56 - 8 * j));
}

// --- Ed25519 verify (TweetNaCl's arithmetic) -----------------------------------------------------

namespace {

typedef int64_t gf[16];

constexpr gf gf0 = {0};
constexpr gf gf1 = {1};
constexpr gf kD = {0x78a3, 0x1359, 0x4dca, 0x75eb, 0xd8ab, 0x4141, 0x0a4d, 0x0070,
                   0xe898, 0x7779, 0x4079, 0x8cc7, 0xfe73, 0x2b6f, 0x6cee, 0x5203};
constexpr gf kD2 = {0xf159, 0x26b2, 0x9b94, 0xebd6, 0xb156, 0x8283, 0x149a, 0x00e0,
                    0xd130, 0xeef3, 0x80f2, 0x198e, 0xfce7, 0x56df, 0xd9dc, 0x2406};
constexpr gf kX = {0xd51a, 0x8f25, 0x2d60, 0xc956, 0xa7b2, 0x9525, 0xc760, 0x692c,
                   0xdc5c, 0xfdd6, 0xe231, 0xc0a4, 0x53fe, 0xcd6e, 0x36d3, 0x2169};
constexpr gf kY = {0x6658, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666,
                   0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666};
constexpr gf kI = {0xa0b0, 0x4a0e, 0x1b27, 0xc4ee, 0xe478, 0xad2f, 0x1806, 0x2f43,
                   0xd7a7, 0x3dfb, 0x0099, 0x2b4d, 0xdf0b, 0x4fc1, 0x2480, 0x2b83};
// The group order L, little endian.
constexpr int64_t kL[32] = {0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7,
                            0xa2, 0xde, 0xf9, 0xde, 0x14, 0,    0,    0,    0,    0,    0,
                            0,    0,    0,    0,    0,    0,    0,    0,    0,    0x10};

int Verify32(const uint8_t* x, const uint8_t* y) {
    uint32_t d = 0;
    for (int i = 0; i < 32; i++)
        d |= uint32_t(x[i] ^ y[i]);
    return (1 & ((d - 1) >> 8)) - 1; // 0: equal, -1: different
}

void Set(gf r, const gf a) {
    for (int i = 0; i < 16; i++)
        r[i] = a[i];
}

void Car(gf o) {
    for (int i = 0; i < 16; i++) {
        o[i] += (int64_t(1) << 16);
        const int64_t c = o[i] >> 16;
        o[(i + 1) * (i < 15)] += c - 1 + 37 * (c - 1) * (i == 15);
        o[i] -= c * (int64_t(1) << 16);
    }
}

void Sel(gf p, gf q, int b) {
    const int64_t c = ~(int64_t(b) - 1);
    for (int i = 0; i < 16; i++) {
        const int64_t t = c & (p[i] ^ q[i]);
        p[i] ^= t;
        q[i] ^= t;
    }
}

void Pack25519(uint8_t* o, const gf n) {
    gf m, t;
    Set(t, n);
    Car(t);
    Car(t);
    Car(t);
    for (int j = 0; j < 2; j++) {
        m[0] = t[0] - 0xffed;
        for (int i = 1; i < 15; i++) {
            m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
            m[i - 1] &= 0xffff;
        }
        m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
        const int b = int((m[15] >> 16) & 1);
        m[14] &= 0xffff;
        Sel(t, m, 1 - b);
    }
    for (int i = 0; i < 16; i++) {
        o[2 * i] = uint8_t(t[i] & 0xff);
        o[2 * i + 1] = uint8_t(t[i] >> 8);
    }
}

int Neq(const gf a, const gf b) {
    uint8_t c[32], d[32];
    Pack25519(c, a);
    Pack25519(d, b);
    return Verify32(c, d);
}

uint8_t Par(const gf a) {
    uint8_t d[32];
    Pack25519(d, a);
    return d[0] & 1;
}

void Unpack25519(gf o, const uint8_t* n) {
    for (int i = 0; i < 16; i++)
        o[i] = n[2 * i] + (int64_t(n[2 * i + 1]) << 8);
    o[15] &= 0x7fff;
}

void Add(gf o, const gf a, const gf b) {
    for (int i = 0; i < 16; i++)
        o[i] = a[i] + b[i];
}

void Sub(gf o, const gf a, const gf b) {
    for (int i = 0; i < 16; i++)
        o[i] = a[i] - b[i];
}

void Mul(gf o, const gf a, const gf b) {
    int64_t t[31];
    for (int i = 0; i < 31; i++)
        t[i] = 0;
    for (int i = 0; i < 16; i++)
        for (int j = 0; j < 16; j++)
            t[i + j] += a[i] * b[j];
    for (int i = 0; i < 15; i++)
        t[i] += 38 * t[i + 16];
    for (int i = 0; i < 16; i++)
        o[i] = t[i];
    Car(o);
    Car(o);
}

void Sq(gf o, const gf a) {
    Mul(o, a, a);
}

void Inv(gf o, const gf i) {
    gf c;
    Set(c, i);
    for (int a = 253; a >= 0; a--) {
        Sq(c, c);
        if (a != 2 && a != 4)
            Mul(c, c, i);
    }
    Set(o, c);
}

void Pow2523(gf o, const gf i) {
    gf c;
    Set(c, i);
    for (int a = 250; a >= 0; a--) {
        Sq(c, c);
        if (a != 1)
            Mul(c, c, i);
    }
    Set(o, c);
}

void PointAdd(gf p[4], gf q[4]) {
    gf a, b, c, d, t, e, f, g, h;
    Sub(a, p[1], p[0]);
    Sub(t, q[1], q[0]);
    Mul(a, a, t);
    Add(b, p[0], p[1]);
    Add(t, q[0], q[1]);
    Mul(b, b, t);
    Mul(c, p[3], q[3]);
    Mul(c, c, kD2);
    Mul(d, p[2], q[2]);
    Add(d, d, d);
    Sub(e, b, a);
    Sub(f, d, c);
    Add(g, d, c);
    Add(h, b, a);
    Mul(p[0], e, f);
    Mul(p[1], h, g);
    Mul(p[2], g, f);
    Mul(p[3], e, h);
}

void CSwap(gf p[4], gf q[4], uint8_t b) {
    for (int i = 0; i < 4; i++)
        Sel(p[i], q[i], b);
}

void PackPoint(uint8_t* r, gf p[4]) {
    gf tx, ty, zi;
    Inv(zi, p[2]);
    Mul(tx, p[0], zi);
    Mul(ty, p[1], zi);
    Pack25519(r, ty);
    r[31] ^= uint8_t(Par(tx) << 7);
}

void ScalarMult(gf p[4], gf q[4], const uint8_t* s) {
    Set(p[0], gf0);
    Set(p[1], gf1);
    Set(p[2], gf1);
    Set(p[3], gf0);
    for (int i = 255; i >= 0; --i) {
        const uint8_t b = (s[i / 8] >> (i & 7)) & 1;
        CSwap(p, q, b);
        PointAdd(q, p);
        PointAdd(p, p);
        CSwap(p, q, b);
    }
}

void ScalarBase(gf p[4], const uint8_t* s) {
    gf q[4];
    Set(q[0], kX);
    Set(q[1], kY);
    Set(q[2], gf1);
    Mul(q[3], kX, kY);
    ScalarMult(p, q, s);
}

void ModL(uint8_t* r, int64_t x[64]) {
    int64_t carry;
    for (int i = 63; i >= 32; --i) {
        carry = 0;
        int j;
        for (j = i - 32; j < i - 12; ++j) {
            x[j] += carry - 16 * x[i] * kL[j - (i - 32)];
            carry = (x[j] + 128) >> 8;
            x[j] -= carry * 256;
        }
        x[j] += carry;
        x[i] = 0;
    }
    carry = 0;
    for (int j = 0; j < 32; j++) {
        x[j] += carry - (x[31] >> 4) * kL[j];
        carry = x[j] >> 8;
        x[j] &= 255;
    }
    for (int j = 0; j < 32; j++)
        x[j] -= carry * kL[j];
    for (int i = 0; i < 32; i++) {
        x[i + 1] += x[i] >> 8;
        r[i] = uint8_t(x[i] & 255);
    }
}

void Reduce(uint8_t* r) {
    int64_t x[64];
    for (int i = 0; i < 64; i++)
        x[i] = int64_t(uint64_t(r[i]));
    for (int i = 0; i < 64; i++)
        r[i] = 0;
    ModL(r, x);
}

// -A from its encoding (the verify equation uses -A); -1: not a point.
int UnpackNeg(gf r[4], const uint8_t p[32]) {
    gf t, chk, num, den, den2, den4, den6;
    Set(r[2], gf1);
    Unpack25519(r[1], p);
    Sq(num, r[1]);
    Mul(den, num, kD);
    Sub(num, num, r[2]);
    Add(den, r[2], den);
    Sq(den2, den);
    Sq(den4, den2);
    Mul(den6, den4, den2);
    Mul(t, den6, num);
    Mul(t, t, den);
    Pow2523(t, t);
    Mul(t, t, num);
    Mul(t, t, den);
    Mul(t, t, den);
    Mul(r[0], t, den);
    Sq(chk, r[0]);
    Mul(chk, chk, den);
    if (Neq(chk, num))
        Mul(r[0], r[0], kI);
    Sq(chk, r[0]);
    Mul(chk, chk, den);
    if (Neq(chk, num))
        return -1;
    if (Par(r[0]) == (p[31] >> 7))
        Sub(r[0], gf0, r[0]);
    Mul(r[3], r[0], r[1]);
    return 0;
}

// S < L (little endian compare): RFC 8032 rejects other encodings of the same signature.
bool ScalarCanonical(const uint8_t s[32]) {
    for (int i = 31; i >= 0; i--) {
        if (s[i] < kL[i])
            return true;
        if (s[i] > kL[i])
            return false;
    }
    return false; // equal to L
}

} // namespace

bool Ed25519Verify(const uint8_t sig[64], const uint8_t* msg, size_t len, const uint8_t pk[32]) {
    if (!ScalarCanonical(sig + 32))
        return false;
    gf p[4], q[4];
    if (UnpackNeg(q, pk) != 0)
        return false;
    // h = SHA-512(R || A || M) mod L
    uint8_t h[64];
    Sha512 sha;
    sha.Update(sig, 32);
    sha.Update(pk, 32);
    sha.Update(msg, len);
    sha.Final(h);
    Reduce(h);
    // R' = h(-A) + sB; valid when R' encodes as R.
    ScalarMult(p, q, h);
    ScalarBase(q, sig + 32);
    PointAdd(p, q);
    uint8_t t[32];
    PackPoint(t, p);
    return Verify32(sig, t) == 0;
}

} // namespace updcrypto
