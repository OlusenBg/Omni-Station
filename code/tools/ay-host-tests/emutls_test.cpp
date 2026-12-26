// Host stress test for emutls-fast (agent AY). This TU is built with -femulated-tls so every
// thread_local goes through emutls.c's __emutls_get_address.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <thread>
#include <vector>

#define V(n) thread_local unsigned long tv##n = 1000 + n;
#define V10(a) V(a##0) V(a##1) V(a##2) V(a##3) V(a##4) V(a##5) V(a##6) V(a##7) V(a##8) V(a##9)
V10(1) V10(2) V10(3) V10(4)  // 40 initialised thread_locals (array grows past 15 and 31)
thread_local char big[300];   // zero-initialised, larger object
thread_local int counter = 7;
static std::atomic<long> errors{0}, dtor_runs{0}, exit_accesses{0};

#define R(n) (tv##n)
static unsigned long* addr(int i) {
  static unsigned long* (*fns[40])() = {
#define F(n) []() -> unsigned long* { return &tv##n; },
#define F10(a) F(a##0) F(a##1) F(a##2) F(a##3) F(a##4) F(a##5) F(a##6) F(a##7) F(a##8) F(a##9)
    F10(1) F10(2) F10(3) F10(4)
  };
  return fns[i]();
}

struct Tracker {  // C++ thread_local with a destructor that reads other thread_locals at exit
  unsigned long id = 0;
  ~Tracker() {
    dtor_runs++;
    // At exit the values may be fresh (re-created) or the thread's own; either is what the
    // original emutls does. Must not crash, must not see ANOTHER thread's id.
    unsigned long v = tv10;
    if (v != 1010 && v != id) errors++;
    exit_accesses++;
  }
};
thread_local Tracker tracker;

static pthread_key_t user_key;
static void user_key_dtor(void* p) {  // pthread key destructor touching TLS during exit
  unsigned long id = (unsigned long)p;
  unsigned long v = tv20;
  if (v != 1020 && v != id * 3) errors++;
  counter++;
  exit_accesses++;
}

// Created after the emutls key: its destructor runs after emutls's in the same pass, so its TLS
// reads re-create the array (as the original emutls does); the cached pointer must not be stale.
static pthread_key_t late_key;
static void late_key_dtor(void* p) {
  unsigned long v = tv30;  // fresh array: initial value
  if (v != 1030) errors++;
  tv31 = (unsigned long)p;
  if (tv31 != (unsigned long)p) errors++;
  exit_accesses++;
}

static void worker(unsigned long id, int rounds, bool fresh = true) {
  // A new thread must see initial values (a reused TCB must not leak an old thread's values).
  static const int base[4] = {1010, 1020, 1030, 1040};
  for (int i = 0; fresh && i < 40; i++)
    if (*addr(i) != (unsigned long)(base[i / 10] + i % 10)) { errors++; break; }
  for (char c : big) if (c) { errors++; break; }
  if (counter != 7) errors++;
  tracker.id = id;
  pthread_setspecific(late_key, (void*)id);
  pthread_setspecific(user_key, (void*)id);
  for (int r = 0; r < rounds; r++) {
    for (int i = 0; i < 40; i++) *addr(i) = id * 1000 + i + r;
    big[r % 300] = (char)(id + r);
    for (int i = 0; i < 40; i++)
      if (*addr(i) != id * 1000 + i + r) { errors++; break; }
    if (big[r % 300] != (char)(id + r)) errors++;
  }
  tv10 = id;      // for the Tracker check
  tv20 = id * 3;  // for the key destructor check
}

extern "C" int ps4_emutls_fast(void);
__attribute__((noinline)) unsigned long read_tls(int i) {  // 3 emutls lookups per call
  asm volatile("" ::: "memory");
  unsigned long v = tv11 + tv37;
  tv23 = v + i;
  return v;
}

int main(int argc, char** argv) {
  pthread_key_create(&user_key, user_key_dtor);
  const int waves = argc > 1 ? atoi(argv[1]) : 200;
  const int per_wave = argc > 2 ? atoi(argv[2]) : 32;
  printf("emutls-fast %s\n", ps4_emutls_fast() ? "on" : "off");
  { volatile unsigned long force = read_tls(0); (void)force; }  // creates the emutls key first
  pthread_key_create(&late_key, late_key_dtor);
  unsigned long id = 1;
  for (int w = 0; w < waves; w++) {
    std::vector<std::thread> ts;
    for (int t = 0; t < per_wave; t++) ts.emplace_back(worker, id++, 200 + (t % 7) * 50, true);
    for (auto& t : ts) t.join();
  }
  // Main thread too.
  worker(999999, 1000, false);  // main: tv23 was written by the key-order read
  // Benchmark: thread_local reads per second, 4 threads.
  auto bench = [] {
    unsigned long s = 0;
    for (int i = 0; i < 20000000; i++) s += read_tls(i);
    if (s == 42) printf("!");
  };
  auto t0 = std::chrono::steady_clock::now();
  { std::thread a(bench), b(bench), c(bench), d(bench); a.join(); b.join(); c.join(); d.join(); }
  double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  printf("threads %lu, errors %ld, exit dtor runs %ld, exit TLS accesses %ld, bench 4x60M TLS accesses %.0f ms (%.2f ns each)\n",
         id - 1, errors.load(), dtor_runs.load(), exit_accesses.load(), ms, ms * 1e6 / 60e6);
  return errors ? 1 : 0;
}
