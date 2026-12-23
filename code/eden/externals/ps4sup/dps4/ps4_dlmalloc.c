/* dlmalloc 2.8.6 (Doug Lea, MIT-0) configured as the PS4 app heap: only the mspace API (no
 * global malloc symbols, so nothing clashes with the OpenOrbis libc), over a memory block we
 * map ourselves (no mmap/sbrk), with locks and footers. Corruption and bad frees are reported
 * through ps4_heap_error() in ps4_runtime.cpp with the operation and caller that hit them.
 *
 * Replaces Sony's sceLibcMspace, which stopped returning memory after ~800 small allocations
 * in Dolphin's static initialisation with 49 KB in use on a 1 GiB heap. */

#define ONLY_MSPACES 1
#define MSPACES 1
#define USE_LOCKS 1
/* Blocking mutexes, not dlmalloc's spin locks: those spin and sched_yield(), which on the PS4 only
 * hands the core to threads of the same or higher priority. A lower-priority thread holding a heap
 * lock, its core taken by higher-priority waiters, never got to release it: the whole app stopped
 * with the waiters at 100% CPU (a 3D game: VulkanWorker and HostTiming in mspace_malloc /
 * mspace_free for minutes, seen by the hang watchdog; sleeping every 8th yield didn't help). A
 * mutex waiter sleeps in the kernel until the holder - whatever its priority - releases it. The
 * mutex objects come from libkernel's own memory, not from this heap. */
#define USE_SPIN_LOCKS 0
#define HAVE_MMAP 0
#define HAVE_MREMAP 0
#define HAVE_MORECORE 0
#define FOOTERS 1
#define INSECURE 0
#define USE_DEV_RANDOM 0
#define NO_MALLINFO 1
#define NO_MALLOC_STATS 1
#define LACKS_SCHED_H 0
/* The PS4 page size; sysconf numbering differs between headers, so don't ask. */
#define malloc_getpagesize ((size_t)16384U)
#define DEFAULT_GRANULARITY ((size_t)64U * (size_t)1024U)

void ps4_heap_error(void* mspace, void* chunk, int corruption);
#define CORRUPTION_ERROR_ACTION(m) ps4_heap_error((m), 0, 1)
#define USAGE_ERROR_ACTION(m, p) ps4_heap_error((m), (p), 0)


#include "third_party/dlmalloc/malloc.c"

/* Integrity check for diagnostics: is the mspace's state still intact? */
int ps4_heap_ok(void* msp) {
  mstate ms = (mstate)msp;
  return ok_magic(ms);
}

/* 0.8.2 heap-trim (agent O). The overflow heaps (create_mspace_with_base over direct memory) never
 * give memory back: their one segment is "extern", which sys_trim leaves alone. These two shrink
 * and re-grow the END of that segment, exactly as sys_trim does for an mmapped segment (sp->size,
 * footprint, init_top), under the mspace's own lock. Only the top chunk - the free space at the
 * end, where freed chunks next to it are merged by free() - is ever taken off; no live chunk
 * moves, no bin is touched. The caller unmaps / maps the memory past the new end itself, and must
 * serialise trim and extend of one mspace (ps4_runtime.cpp: under g_growLock). */

/* Takes whole `unit`s (absolute address alignment) off the end of the segment while at least
 * `keep` bytes stay free in the top chunk; nothing unless `min_release` bytes or more would go.
 * Returns the bytes taken off: [old end - result, old end) is no longer part of the heap. */
size_t ps4_mspace_trim_tail(void* msp, size_t keep, size_t unit, size_t min_release) {
  mstate m = (mstate)msp;
  size_t released = 0;
  if (unit == 0 || (unit & (unit - 1)) != 0 || !ok_magic(m))
    return 0;
  if (!PREACTION(m)) {
    msegmentptr sp = &m->seg;
    char* top = (char*)m->top;
    if (is_initialized(m) && sp->next == 0 && is_extern_segment(sp) && segment_holds(sp, top) &&
        top + m->topsize + TOP_FOOT_SIZE == sp->base + sp->size && keep < MAX_REQUEST) {
      char* end = sp->base + sp->size;
      /* The top chunk keeps keep + a minimal chunk, then the fencepost (TOP_FOOT_SIZE). */
      size_t lowest = (size_t)top + keep + MIN_CHUNK_SIZE + TOP_FOOT_SIZE;
      size_t new_end = (lowest + (unit - 1)) & ~(unit - 1);
      if (new_end > (size_t)top && new_end < (size_t)end &&
          (size_t)end - new_end >= min_release) {
        released = (size_t)end - new_end;
        sp->size -= released;
        m->footprint -= released;
        init_top(m, m->top, m->topsize - released);
        check_top_chunk(m, m->top);
      }
    }
    POSTACTION(m);
  }
  return released;
}

/* Adds `add` bytes (already mapped by the caller) at the end of the segment, which must end at
 * `expected_end`. Returns 1 when done, 0 when the segment doesn't end there (nothing changed). */
int ps4_mspace_extend_tail(void* msp, void* expected_end, size_t add) {
  mstate m = (mstate)msp;
  int done = 0;
  if (!ok_magic(m) || add == 0 || (add & CHUNK_ALIGN_MASK) != 0)
    return 0;
  if (!PREACTION(m)) {
    msegmentptr sp = &m->seg;
    char* top = (char*)m->top;
    if (is_initialized(m) && sp->next == 0 && is_extern_segment(sp) &&
        sp->base + sp->size == (char*)expected_end && top + m->topsize + TOP_FOOT_SIZE == (char*)expected_end &&
        m->topsize + add < MAX_SIZE_T / 2) {
      sp->size += add;
      m->footprint += add;
      if (m->footprint > m->max_footprint)
        m->max_footprint = m->footprint;
      init_top(m, m->top, m->topsize + add);
      check_top_chunk(m, m->top);
      done = 1;
    }
    POSTACTION(m);
  }
  return done;
}

/* Free bytes in the top chunk and the segment's end (for logs; a snapshot under the lock). */
size_t ps4_mspace_top_free(void* msp, void** end_out) {
  mstate m = (mstate)msp;
  size_t top = 0;
  if (end_out)
    *end_out = 0;
  if (!ok_magic(m))
    return 0;
  if (!PREACTION(m)) {
    if (is_initialized(m)) {
      top = m->topsize;
      if (end_out)
        *end_out = m->seg.base + m->seg.size;
    }
    POSTACTION(m);
  }
  return top;
}
