// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* ===---------- emutls.c - Implements __emutls_get_address ---------------===
 *
 *                     The LLVM Compiler Infrastructure
 *
 * This file is dual licensed under the MIT and the University of Illinois Open
 * Source Licenses. See LICENSE.TXT for details.
 *
 * ===----------------------------------------------------------------------===
 */
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* 1.1.0 emutls-fast (agent AY; default on, flag file /data/switch-emu/emutls-fast-off; host builds:
 * EDEN_EMUTLS_FAST_OFF=1). Every thread_local read in Eden (-femulated-tls) comes here, and the
 * lookup below asks libkernel's pthread_getspecific for the thread's array on every call: ~0.7% of
 * the emulated cores' samples in TotK (callers: KernelCore's tls_data - GetCurrentHostThreadID on
 * every rasterizer-tracked guest read, GetCurrentEmuThread, CurrentPhysicalCore -, dynarmic's
 * Jit::Impl::Run, libc++). With the flag the array pointer is also kept in a NATIVE thread-local
 * (this file is compiled with -fno-emulated-tls, externals/CMakeLists.txt, like ps4_runtime.cpp
 * whose malloc wrappers have used native initial-exec TLS on hardware since 1.0.0), so a lookup is
 * a few loads. A native thread-local starts at zero in every new thread, so a reused thread
 * control block can never see an old thread's array. The cached pointer is only ever the value
 * pthread_getspecific would return: it is set wherever the key's value is set, and cleared when
 * libthr hands the array to the key's destructor at thread exit. Everything else (allocation,
 * indices, destructor order, re-creation during thread exit) is unchanged. */
typedef struct emutls_address_array emutls_address_array_fwd;
static __thread emutls_address_array_fwd* t_emutls_array __attribute__((tls_model("initial-exec")));
static int g_emutls_fast = -1; /* -1 not read yet, 0 off, 1 on (atomic accesses) */

static int emutls_fast_resolve(void) {
    int on = __atomic_load_n(&g_emutls_fast, __ATOMIC_ACQUIRE);
    if (on >= 0)
        return on;
    /* Nested calls while the flag file is read (stat should not touch thread_locals) use the old path. */
    static int resolving = 0;
    if (__atomic_exchange_n(&resolving, 1, __ATOMIC_ACQ_REL))
        return 0;
#ifdef __OPENORBIS__
    struct stat st;
    on = stat("/data/switch-emu/emutls-fast-off", &st) == 0 ? 0 : 1;
#else
    const char* e = getenv("EDEN_EMUTLS_FAST_OFF");
    on = (e && e[0] == '1') ? 0 : 1;
#endif
    __atomic_store_n(&g_emutls_fast, on, __ATOMIC_RELEASE);
    return on;
}

/* For the boot trace (crashlog.cpp): 1 = on, 0 = off (reads the flag file if nothing did yet). */
int ps4_emutls_fast(void);
int ps4_emutls_fast(void) {
    return emutls_fast_resolve();
}

//#include "int_util.h"

/* Default is not to use posix_memalign, so systems like Android
 * can use thread local data without heavier POSIX memory allocators.
 */
#ifndef EMUTLS_USE_POSIX_MEMALIGN
#define EMUTLS_USE_POSIX_MEMALIGN 0
#endif

/* For every TLS variable xyz,
 * there is one __emutls_control variable named __emutls_v.xyz.
 * If xyz has non-zero initial value, __emutls_v.xyz's "value"
 * will point to __emutls_t.xyz, which has the initial value.
 */
typedef struct __emutls_control {
    size_t size;  /* size of the object in bytes */
    size_t align;  /* alignment of the object in bytes */
    union {
        uintptr_t index;  /* data[index-1] is the object address */
        void* address;  /* object address, when in single thread env */
    } object;
    void* value;  /* null or non-zero initial value for the object */
} __emutls_control;

static inline void* emutls_memalign_alloc(size_t align, size_t size) {
    void *base;
#if EMUTLS_USE_POSIX_MEMALIGN
    if (posix_memalign(&base, align, size) != 0)
        abort();
#else
    #define EXTRA_ALIGN_PTR_BYTES (align - 1 + sizeof(void*))
    char* object;
    if ((object = malloc(EXTRA_ALIGN_PTR_BYTES + size)) == NULL)
        abort();
    base = (void*)(((uintptr_t)(object + EXTRA_ALIGN_PTR_BYTES))
                    & ~(uintptr_t)(align - 1));

    ((void**)base)[-1] = object;
#endif
    return base;
}

static inline void emutls_memalign_free(void* base) {
#if EMUTLS_USE_POSIX_MEMALIGN
    free(base);
#else
    /* The mallocated address is in ((void**)base)[-1] */
    free(((void**)base)[-1]);
#endif
}

/* Emulated TLS objects are always allocated at run-time. */
static inline void* emutls_allocate_object(__emutls_control* control) {
    /* Use standard C types, check with gcc's emutls.o. */
    //typedef unsigned int gcc_word __attribute__((mode(word)));
    //typedef unsigned int gcc_pointer __attribute__((mode(pointer)));
    //COMPILE_TIME_ASSERT(sizeof(size_t) == sizeof(gcc_word));
    //COMPILE_TIME_ASSERT(sizeof(uintptr_t) == sizeof(gcc_pointer));
    //COMPILE_TIME_ASSERT(sizeof(uintptr_t) == sizeof(void*));

    size_t size = control->size;
    size_t align = control->align;
    if (align < sizeof(void*))
        align = sizeof(void*);
    /* Make sure that align is power of 2. */
    if ((align & (align - 1)) != 0)
        abort();

    void* base = emutls_memalign_alloc(align, size);
    if (control->value)
        memcpy(base, control->value, size);
    else
        memset(base, 0, size);
    return base;
}

static pthread_mutex_t emutls_mutex = PTHREAD_MUTEX_INITIALIZER;

static size_t emutls_num_object = 0;  /* number of allocated TLS objects */

typedef struct emutls_address_array {
    uintptr_t size;  /* number of elements in the 'data' array */
    void* data[];
} emutls_address_array;

static pthread_key_t emutls_pthread_key;

static void emutls_key_destructor(void* ptr) {
    emutls_address_array* array = (emutls_address_array*)ptr;
    /* emutls-fast: libthr has cleared the key's value; this thread's array is going away. */
    if (__atomic_load_n(&g_emutls_fast, __ATOMIC_RELAXED) == 1)
        t_emutls_array = NULL;
    uintptr_t i;
    for (i = 0; i < array->size; ++i) {
        if (array->data[i])
            emutls_memalign_free(array->data[i]);
    }
    free(ptr);
}

static void emutls_init(void) {
    if (pthread_key_create(&emutls_pthread_key, emutls_key_destructor) != 0)
        abort();
}

/* Returns control->object.index; set index if not allocated yet. */
static inline uintptr_t emutls_get_index(__emutls_control* control) {
    uintptr_t index = __atomic_load_n(&control->object.index, __ATOMIC_ACQUIRE);
    if (!index) {
        static pthread_once_t once = PTHREAD_ONCE_INIT;
        pthread_once(&once, emutls_init);
        pthread_mutex_lock(&emutls_mutex);
        index = control->object.index;
        if (!index) {
            index = ++emutls_num_object;
            __atomic_store_n(&control->object.index, index, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&emutls_mutex);
    }
    return index;
}

/* Updates newly allocated thread local emutls_address_array. */
static inline void emutls_check_array_set_size(emutls_address_array* array,
                                               uintptr_t size) {
    if (array == NULL)
        abort();
    array->size = size;
    pthread_setspecific(emutls_pthread_key, (void*)array);
    if (__atomic_load_n(&g_emutls_fast, __ATOMIC_RELAXED) == 1)
        t_emutls_array = array;
}

/* Returns the new 'data' array size, number of elements,
 * which must be no smaller than the given index.
 */
static inline uintptr_t emutls_new_data_array_size(uintptr_t index) {
   /* Need to allocate emutls_address_array with one extra slot
    * to store the data array size.
    * Round up the emutls_address_array size to multiple of 16.
    */
    return ((index + 1 + 15) & ~((uintptr_t)15)) - 1;
}

/* Returns the thread local emutls_address_array.
 * Extends its size if necessary to hold address at index.
 */
static inline emutls_address_array* emutls_get_address_array(uintptr_t index) {
    emutls_address_array* array = pthread_getspecific(emutls_pthread_key);
    if (array == NULL) {
        uintptr_t new_size = emutls_new_data_array_size(index);
        array = calloc(new_size + 1, sizeof(void*));
        emutls_check_array_set_size(array, new_size);
    } else if (index > array->size) {
        uintptr_t orig_size = array->size;
        uintptr_t new_size = emutls_new_data_array_size(index);
        array = realloc(array, (new_size + 1) * sizeof(void*));
        if (array)
            memset(array->data + orig_size, 0,
                   (new_size - orig_size) * sizeof(void*));
        emutls_check_array_set_size(array, new_size);
    }
    return array;
}

static __attribute__((noinline)) void* emutls_get_address_slow(__emutls_control* control) {
    const int fast = emutls_fast_resolve();
    uintptr_t index = emutls_get_index(control);
    emutls_address_array* array = emutls_get_address_array(index);
    /* emutls-fast: also for arrays created before the flag was read. */
    if (fast)
        t_emutls_array = array;
    if (array->data[index - 1] == NULL)
        array->data[index - 1] = emutls_allocate_object(control);
    return array->data[index - 1];
}

void* __emutls_get_address(__emutls_control* control) {
    /* emutls-fast: the object exists already (the common case) -> no libkernel call. */
    if (__builtin_expect(__atomic_load_n(&g_emutls_fast, __ATOMIC_RELAXED) == 1, 1)) {
        const uintptr_t index = __atomic_load_n(&control->object.index, __ATOMIC_ACQUIRE);
        emutls_address_array* const array = t_emutls_array;
        if (__builtin_expect(index != 0 && array != NULL && index <= array->size, 1)) {
            void* const object = array->data[index - 1];
            if (__builtin_expect(object != NULL, 1))
                return object;
        }
    }
    return emutls_get_address_slow(control);
}
