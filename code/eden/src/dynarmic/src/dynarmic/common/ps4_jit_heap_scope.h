// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// 1.1.0 jit-arena (PS4; /data/switch-emu/jit-arena-off turns it off): while a block is translated,
// optimised and emitted, the heap (externals/ps4sup/dps4/ps4_runtime.cpp, ps4_heap_jit_scope) keeps
// the small blocks this thread frees and hands them back to its next mallocs, without dlmalloc's
// lock. The compiler's temporaries (Xbyak label nodes, the slow-path std::functions, EmitContext
// vectors, IR) are freed and allocated again for every block. Only the allocator changes, never
// what is emitted. Elsewhere (host builds) the scope does nothing.

#ifdef __OPENORBIS__
extern "C" __attribute__((weak)) void ps4_heap_jit_scope(int enter);
#endif

namespace Dynarmic {

struct PS4JitHeapScope {
    PS4JitHeapScope() noexcept {
#ifdef __OPENORBIS__
        if (ps4_heap_jit_scope)
            ps4_heap_jit_scope(1);
#endif
    }
    ~PS4JitHeapScope() {
#ifdef __OPENORBIS__
        if (ps4_heap_jit_scope)
            ps4_heap_jit_scope(0);
#endif
    }
    PS4JitHeapScope(const PS4JitHeapScope&) = delete;
    PS4JitHeapScope& operator=(const PS4JitHeapScope&) = delete;
};

}  // namespace Dynarmic
