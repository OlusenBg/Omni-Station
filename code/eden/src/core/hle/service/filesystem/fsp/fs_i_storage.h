// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <memory>

#include "common/common_types.h"
#include "core/file_sys/vfs/vfs.h"
#include "core/memory.h"
#include "core/hle/service/cmif_types.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/hle/service/service.h"

namespace Service::FileSystem {

/// 0.5.0 fs-read-chunked (PS4 build, default on; off: flag file /data/switch-emu/fs-read-unchunked; agent W).
/// IStorage::Read and IFile::Read normally go through the CMIF OutBuffer path, which allocates a
/// host buffer the size of the whole guest buffer, reads the file into it, and copies it into
/// guest memory. Metroid Dread reads 103-175 MiB at a time (lengths 183866352, 172688376,
/// 120930636 and 107398152 in emulator.log): one direct-memory mapping of that size for the
/// 2-4 s of each read. With the flag, guest buffers of FsReadChunkedThreshold or more are filled
/// in FsReadChunkBytes pieces through Memory::WriteBlock, the same call
/// HLERequestContext::WriteBufferB makes, so rasterizer/cache invalidation is unchanged.
/// The difference: bytes of the guest buffer past what was read (EOF, length < buffer size, or an
/// error) are left as they were, instead of being overwritten with an uninitialized host buffer.
bool FsReadChunkedEnabled();
inline constexpr size_t FsReadChunkedThreshold = size_t{8} << 20;
inline constexpr size_t FsReadChunkBytes = size_t{4} << 20;

/// Fills up to `length` bytes of guest memory at `address` in pieces: `read(host, size, pos)`
/// reads `size` bytes at position `pos` (0 = the first byte of the request) into `host` and
/// returns how many it read, or a negative value on an error. Stops at a short read.
/// Returns the total read, or the error value (nothing more is written after it).
template <typename ReadFn>
s64 FsReadChunkedToGuest(Core::Memory::Memory& memory, u64 address, size_t length, ReadFn&& read) {
    const auto chunk = std::make_unique<u8[]>((std::min)(length, FsReadChunkBytes));
    size_t done = 0;
    while (done < length) {
        const size_t want = (std::min)(length - done, FsReadChunkBytes);
        const s64 got = read(chunk.get(), want, done);
        if (got < 0) {
            return got;
        }
        if (got > 0) {
            memory.WriteBlock(address + done, chunk.get(), static_cast<size_t>(got));
        }
        done += static_cast<size_t>(got);
        if (static_cast<size_t>(got) < want) {
            break;
        }
    }
    return static_cast<s64>(done);
}

class IStorage final : public ServiceFramework<IStorage> {
public:
    explicit IStorage(Core::System& system_, FileSys::VirtualFile backend_);

private:
    FileSys::VirtualFile backend;

    Result Read(
        OutBuffer<BufferAttr_HipcMapAlias | BufferAttr_HipcMapTransferAllowsNonSecure> out_bytes,
        s64 offset, s64 length);
    Result GetSize(Out<u64> out_size);
    void ReadChunked(HLERequestContext& ctx); // fs-read-chunked (see above)
};

} // namespace Service::FileSystem
