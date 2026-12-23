// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.1.9 (PS4 build): force-included into every dynarmic C++ file (see src/dynarmic/CMakeLists.txt).
// common/assert.h wraps every ASSERT in a noinline lambda that is *always* called, so even an
// assert that passes costs a call and keeps the compiler's hot loops (register allocator, IR
// passes, emitters) from being inlined. Here the condition is tested inline and the lambda
// (logging + AssertFailSoftImpl, exactly as before) is only called when it fails. Same checks,
// same failure behaviour, no cost on success.

#pragma once

#include "common/assert.h"

#if !defined(_MSC_VER)

#undef ASSERT_MSG
#undef ASSERT

#define ASSERT_MSG(_a_, ...)                                                                       \
    (__builtin_expect(!!(_a_), 1)                                                                  \
         ? void(0)                                                                                 \
         : [&]() YUZU_NO_INLINE __attribute__((cold)) {                                            \
               LOG_CRITICAL(Debug, __FILE__ ": assert " __VA_ARGS__);                              \
               AssertFailSoftImpl();                                                               \
           }())
#define ASSERT(_a_) ASSERT_MSG(_a_, "{}", #_a_)

#endif
