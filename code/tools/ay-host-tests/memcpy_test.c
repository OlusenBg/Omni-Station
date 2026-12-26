// Host test for memcpy-128 (agent AY): ps4_string.c's memcpy/memmove renamed to t_*.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
void* t_memcpy(void* d, const void* s, size_t n);
void* t_memmove(void* d, const void* s, size_t n);
int ps4_memcpy128(void);

static unsigned char src[4096 + 256], dst[4096 + 256], ref[4096 + 256], buf[3 * 4096 + 512], rbuf[3 * 4096 + 512];
static unsigned x = 12345;
static unsigned char rnd(void) { x = x * 1103515245u + 12345u; return (unsigned char)(x >> 16); }

int main(int argc, char** argv) {
  printf("memcpy-128 %s\n", ps4_memcpy128() ? "on" : "off");
  long errors = 0, cases = 0;
  for (size_t i = 0; i < sizeof(src); i++) src[i] = rnd();
  // memcpy: every size 0..4096, src and dst offsets 0..63 (sizes > 512: offsets 0..31 step 1 for dst, 0..15 src).
  for (size_t n = 0; n <= 4096; n++) {
    const int so_max = n <= 512 ? 64 : 16, do_max = n <= 512 ? 64 : 32;
    for (int so = 0; so < so_max; so++)
      for (int dof = 0; dof < do_max; dof++) {
        for (size_t i = 0; i < n + 128; i++) dst[i] = ref[i] = (unsigned char)(i * 7 + n);
        for (size_t i = 0; i < n; i++) ref[dof + 64 + i - 64 + 0] = src[so + i];
        void* r = t_memcpy(dst + dof, src + so, n);
        cases++;
        if (r != dst + dof) errors++;
        for (size_t i = 0; i < n + 128; i++) if (dst[i] != ref[i]) { if (errors < 5) printf("memcpy n=%zu so=%d do=%d byte %zu\n", n, so, dof, i); errors++; break; }
      }
  }
  // memmove: overlapping and not, both directions, sizes 0..1100 and some to 4096.
  for (size_t n = 0; n <= 4096; n += (n < 1100 ? 1 : 61)) {
    for (int delta = -80; delta <= 80; delta += (n < 300 ? 1 : 3)) {
      for (int base = 0; base < 16; base += 5) {
        for (size_t i = 0; i < sizeof(buf); i++) buf[i] = rbuf[i] = (unsigned char)(i * 13 + n);
        const size_t so = 4096 + base, dof = (size_t)((long)so + delta);
        for (size_t i = 0; i < n; i++) rbuf[dof + i] = buf[so + i];  // reference: copy via temp semantics
        // Reference must use original src bytes: rebuild from a pristine copy.
        for (size_t i = 0; i < sizeof(buf); i++) rbuf[i] = (unsigned char)(i * 13 + n);
        for (size_t i = 0; i < n; i++) rbuf[dof + i] = (unsigned char)((so + i) * 13 + n);
        void* r = t_memmove(buf + dof, buf + so, n);
        cases++;
        if (r != buf + dof) errors++;
        for (size_t i = 0; i < sizeof(buf); i++) if (buf[i] != rbuf[i]) { if (errors < 5) printf("memmove n=%zu delta=%d byte %zu\n", n, delta, i); errors++; break; }
      }
    }
  }
  printf("cases %ld, errors %ld\n", cases, errors);
  // Benchmark (in cache): bytes/ns for a few sizes.
  static unsigned char a[16384 + 64] __attribute__((aligned(64))), b[16384 + 64] __attribute__((aligned(64)));
  size_t sizes[] = {48, 100, 256, 1000, 4096, 16384};
  for (int k = 0; k < 6; k++) {
    size_t n = sizes[k]; long iters = 200000000 / (long)(n + 32);
    struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
    for (long it = 0; it < iters; it++) { t_memcpy(b + (it & 15), a + 3, n); __asm__ volatile("" ::: "memory"); }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double ns = (t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec);
    printf("  n=%5zu: %6.2f ns/copy\n", n, ns / iters);
  }
  return errors ? 1 : 0;
}
