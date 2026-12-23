// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <vector>

#include "core/file_sys/errors.h"
#include "core/hle/service/cmif_serialization.h"
#include "core/hle/service/filesystem/fsp/fs_i_storage.h"
#include "core/hle/service/ipc_helpers.h"

#ifdef __OPENORBIS__
#include <sys/stat.h>
extern "C" __attribute__((weak)) void ps4_boot_trace(const char* line); // externals/ps4sup/crashlog.cpp
#endif

namespace Service::FileSystem {

bool FsReadChunkedEnabled() {
    static const bool enabled = [] {
#ifdef __OPENORBIS__
        struct stat st;
        // Default on since the 0.5.0 A/B (Metroid: the 103-175 MiB allocations gone, same fps);
        // fs-read-unchunked turns it off (the old opt-in file fs-read-chunked is ignored).
        const bool on = stat("/data/switch-emu/fs-read-unchunked", &st) != 0;
        if (ps4_boot_trace) {
            ps4_boot_trace(on ? "fs: 0.5.0 fs-read-chunked on (default; off: fs-read-unchunked; IStorage/IFile reads "
                                "of 8 MiB or more go to guest memory in 4 MiB pieces, no whole-size host buffer)"
                              : "fs: 0.5.0 fs-read-chunked off (fs-read-unchunked)");
        }
        return on;
#else
        return false;
#endif
    }();
    return enabled;
}

IStorage::IStorage(Core::System& system_, FileSys::VirtualFile backend_)
    : ServiceFramework{system_, "IStorage"}, backend(std::move(backend_)) {
    static const FunctionInfo functions[] = {
        {0, FsReadChunkedEnabled() ? &IStorage::ReadChunked : D<&IStorage::Read>, "Read"},
        {1, nullptr, "Write"},
        {2, nullptr, "Flush"},
        {3, nullptr, "SetSize"},
        {4, D<&IStorage::GetSize>, "GetSize"},
        {5, nullptr, "OperateRange"},
    };
    RegisterHandlers(functions);
}

Result IStorage::Read(
    OutBuffer<BufferAttr_HipcMapAlias | BufferAttr_HipcMapTransferAllowsNonSecure> out_bytes,
    s64 offset, s64 length) {
    LOG_DEBUG(Service_FS, "called, offset={:#x}, length={}", offset, length);

    R_UNLESS(length >= 0, FileSys::ResultInvalidSize);
    R_UNLESS(offset >= 0, FileSys::ResultInvalidOffset);

    // Read the data from the Storage backend
    backend->Read(out_bytes.data(), length, offset);

    R_SUCCEED();
}

// fs-read-chunked: IStorage::Read by hand (cmd 0: s64 offset, s64 length; MapAlias out buffer;
// the reply is the result only). Small guest buffers take the old path's steps exactly.
void IStorage::ReadChunked(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const s64 offset = rp.Pop<s64>();
    const s64 length = rp.Pop<s64>();
    LOG_DEBUG(Service_FS, "called, offset={:#x}, length={}", offset, length);

    const auto finish = [&ctx](Result result) {
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(result);
    };
    const bool has_buffer = !ctx.BufferDescriptorB().empty() && ctx.BufferDescriptorB()[0].Size() != 0;
    const size_t buffer_size = has_buffer ? ctx.BufferDescriptorB()[0].Size() : 0;
    if (length < 0) {
        finish(FileSys::ResultInvalidSize);
        return;
    }
    if (offset < 0) {
        finish(FileSys::ResultInvalidOffset);
        return;
    }
    if (buffer_size < FsReadChunkedThreshold) {
        // As D<&IStorage::Read>: a host buffer of the guest buffer's size, read, copied back whole.
        std::vector<u8> buffer(buffer_size);
        if (buffer_size != 0) {
            backend->Read(buffer.data(), (std::min)(static_cast<size_t>(length), buffer_size),
                          static_cast<size_t>(offset));
            ctx.WriteBufferB(buffer.data(), buffer_size, 0);
        }
        finish(ResultSuccess);
        return;
    }
    // (The old path read `length` bytes into a buffer of the guest buffer's size: past it if
    // length was bigger. Capped here.)
    const size_t total = (std::min)(static_cast<size_t>(length), buffer_size);
    FsReadChunkedToGuest(ctx.GetMemory(), ctx.BufferDescriptorB()[0].Address(), total,
                         [this, offset](u8* host, size_t size, size_t pos) -> s64 {
                             return static_cast<s64>(backend->Read(host, size, static_cast<size_t>(offset) + pos));
                         });
    finish(ResultSuccess);
}

Result IStorage::GetSize(Out<u64> out_size) {
    *out_size = backend->GetSize();

    LOG_DEBUG(Service_FS, "called, size={}", *out_size);

    R_SUCCEED();
}

} // namespace Service::FileSystem
