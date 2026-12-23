// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The updater's checks (updater.cpp): SHA-256 of a downloaded file, and an Ed25519 signature
// check against the release key compiled into the app. Verify only: signing happens on the
// release maker's PC (tools/release/sign-eboot). No system calls: tools build it on a PC too.

#pragma once

#include <cstddef>
#include <cstdint>

namespace updcrypto {

class Sha256 {
public:
    Sha256();
    void Update(const void* data, size_t size);
    void Final(uint8_t out[32]);

private:
    void Block(const uint8_t* p);
    uint32_t h_[8];
    uint8_t buf_[64];
    size_t used_ = 0;
    uint64_t total_ = 0;
};

class Sha512 {
public:
    Sha512();
    void Update(const void* data, size_t size);
    void Final(uint8_t out[64]);

private:
    void Block(const uint8_t* p);
    uint64_t h_[8];
    uint8_t buf_[128];
    size_t used_ = 0;
    uint64_t total_ = 0;
};

// True when sig (64 bytes: R || S) is pk's Ed25519 signature (RFC 8032, pure Ed25519) of msg.
// Rejects S >= L (non-canonical) and public keys that aren't on the curve.
bool Ed25519Verify(const uint8_t sig[64], const uint8_t* msg, size_t len, const uint8_t pk[32]);

} // namespace updcrypto
