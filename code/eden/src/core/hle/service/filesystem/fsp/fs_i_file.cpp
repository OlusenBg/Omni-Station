// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/file_sys/errors.h"
#include "core/hle/service/cmif_serialization.h"
#include "core/hle/service/filesystem/fsp/fs_i_file.h"
#include "core/hle/service/filesystem/fsp/fs_i_storage.h"
#include "core/hle/service/ipc_helpers.h"

namespace Service::FileSystem {

IFile::IFile(Core::System& system_, FileSys::VirtualFile file_)
    : ServiceFramework{system_, "IFile"}, backend{std::make_unique<FileSys::Fsa::IFile>(file_)} {
    // clang-format off
    static const FunctionInfo functions[] = {
        {0, FsReadChunkedEnabled() ? &IFile::ReadChunked : D<&IFile::Read>, "Read"},
        {1, D<&IFile::Write>, "Write"},
        {2, D<&IFile::Flush>, "Flush"},
        {3, D<&IFile::SetSize>, "SetSize"},
        {4, D<&IFile::GetSize>, "GetSize"},
        {5, nullptr, "OperateRange"},
        {6, nullptr, "OperateRangeWithBuffer"},
    };
    // clang-format on
    RegisterHandlers(functions);
}

Result IFile::Read(
    FileSys::ReadOption option, Out<s64> out_size, s64 offset,
    const OutBuffer<BufferAttr_HipcMapAlias | BufferAttr_HipcMapTransferAllowsNonSecure> out_buffer,
    s64 size) {
    LOG_DEBUG(Service_FS, "called, option={}, offset={:#x}, length={}", option.value, offset,
              size);

    // Read the data from the Storage backend
    R_RETURN(
        backend->Read(reinterpret_cast<size_t*>(out_size.Get()), offset, out_buffer.data(), size));
}

// fs-read-chunked: IFile::Read by hand (cmd 0: ReadOption (u32, padded to 8), s64 offset, s64 size;
// MapAlias out buffer; the reply is the result and an s64 out_size). Small guest buffers take the
// old path's steps exactly; big ones are read through the same backend->Read, piece by piece.
void IFile::ReadChunked(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const FileSys::ReadOption option{static_cast<u32>(rp.Pop<u64>())};
    const s64 offset = rp.Pop<s64>();
    const s64 size = rp.Pop<s64>();
    LOG_DEBUG(Service_FS, "called, option={}, offset={:#x}, length={}", option.value, offset, size);

    s64 out_size = 0;
    const auto finish = [&ctx, &out_size](Result result) {
        IPC::ResponseBuilder rb{ctx, 4};
        rb.Push(result);
        rb.Push(out_size);
    };
    const bool has_buffer = !ctx.BufferDescriptorB().empty() && ctx.BufferDescriptorB()[0].Size() != 0;
    const size_t buffer_size = has_buffer ? ctx.BufferDescriptorB()[0].Size() : 0;
    if (buffer_size < FsReadChunkedThreshold) {
        // As D<&IFile::Read>: a host buffer of the guest buffer's size, read, copied back whole
        // (whatever the result).
        std::vector<u8> buffer(buffer_size);
        size_t read = 0;
        const Result result = backend->Read(&read, offset, buffer_size != 0 ? buffer.data() : nullptr,
                                            buffer_size != 0 ? (std::min)(static_cast<size_t>(size), buffer_size)
                                                             : static_cast<size_t>(size),
                                            option);
        if (result.IsSuccess()) {
            out_size = static_cast<s64>(read);
        }
        if (buffer_size != 0) {
            ctx.WriteBufferB(buffer.data(), buffer_size, 0);
        }
        finish(result);
        return;
    }
    // The checks Fsa::IFile::Read makes on the whole request, then the pieces (each read checks
    // its own range the same way, and can't fail them).
    const size_t total = (std::min)(static_cast<size_t>(size), buffer_size);
    if (total == 0) {
        finish(ResultSuccess);
        return;
    }
    if (offset < 0 || !Common::CanAddWithoutOverflow<s64>(offset, static_cast<s64>(total))) {
        finish(FileSys::ResultOutOfRange);
        return;
    }
    Result error = ResultSuccess;
    const s64 done = FsReadChunkedToGuest(
        ctx.GetMemory(), ctx.BufferDescriptorB()[0].Address(), total,
        [this, offset, &option, &error](u8* host, size_t piece, size_t pos) -> s64 {
            size_t read = 0;
            const Result result = backend->Read(&read, offset + static_cast<s64>(pos), host, piece, option);
            if (result.IsError()) {
                error = result;
                return -1;
            }
            return static_cast<s64>(read);
        });
    if (error.IsError()) {
        finish(error);
        return;
    }
    out_size = done;
    finish(ResultSuccess);
}

Result IFile::Write(
    const InBuffer<BufferAttr_HipcMapAlias | BufferAttr_HipcMapTransferAllowsNonSecure> buffer,
    FileSys::WriteOption option, s64 offset, s64 size) {
    LOG_DEBUG(Service_FS, "called, option={}, offset={:#x}, length={}", option.value, offset,
              size);

    R_RETURN(backend->Write(offset, buffer.data(), size, option));
}

Result IFile::Flush() {
    LOG_DEBUG(Service_FS, "called");

    R_RETURN(backend->Flush());
}

Result IFile::SetSize(s64 size) {
    LOG_DEBUG(Service_FS, "called, size={}", size);

    R_RETURN(backend->SetSize(size));
}

Result IFile::GetSize(Out<s64> out_size) {
    LOG_DEBUG(Service_FS, "called");

    R_RETURN(backend->GetSize(out_size));
}

} // namespace Service::FileSystem
