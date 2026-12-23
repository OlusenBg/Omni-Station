// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "video_core/vulkan_common/vulkan.h"

#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1

#ifdef __OPENORBIS__
// PS4 0.8.2 vma-block-mb (opt-in; vulkan_device.cpp): VMA gives heaps of up to this size blocks of
// 1/8 of the heap (128 MiB for RADV's 1 GiB GTT heap) instead of the preferred block size. Read
// at run time so the flag can apply one block size to every heap; 1 GiB (VMA's own value) unless
// the flag is set. Only VmaAllocator_T::CalcPreferredBlockSize uses it.
extern "C" unsigned long long ps4_vma_small_heap_max(void);
#define VMA_SMALL_HEAP_MAX_SIZE (ps4_vma_small_heap_max())
#endif

#ifdef _MSC_VER
#pragma warning( push )
#pragma warning( disable : 4189 )
#endif
#include "vk_mem_alloc.h"

#ifdef _MSC_VER
#pragma warning( pop )
#endif
