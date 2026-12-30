// Shared by the benchmark drivers. Every case prints a line with its name, the
// time for one call in nanoseconds and a checksum of what it computed.
#ifndef SUPEROPT_BENCH_H
#define SUPEROPT_BENCH_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

static inline double bench_now(void) {
  struct timespec T;
  clock_gettime(CLOCK_MONOTONIC, &T);
  return T.tv_sec * 1e9 + T.tv_nsec;
}

static inline uint64_t bench_random(uint64_t *State) {
  *State ^= *State << 13;
  *State ^= *State >> 7;
  *State ^= *State << 17;
  return *State;
}

static inline uint64_t bench_hash(uint64_t Hash, const void *Data,
                                  size_t Size) {
  const unsigned char *Bytes = (const unsigned char *)Data;
  for (size_t I = 0; I != Size; ++I)
    Hash = (Hash ^ Bytes[I]) * 0x100000001b3u;
  return Hash;
}

typedef void (*bench_function)(void *Context);

// Measures about 25 ms and keeps the fastest part, which was disturbed least.
static inline void bench_run(const char *Name, bench_function Function,
                             void *Context, uint64_t Checksum) {
  const double Target = 5e6;
  size_t Calls = 1;
  double Best;
  while (1) {
    const double Start = bench_now();
    for (size_t I = 0; I != Calls; ++I)
      Function(Context);
    Best = bench_now() - Start;
    if (Best >= Target / 2)
      break;
    Calls *= 2;
  }
  for (int Part = 0; Part != 4; ++Part) {
    const double Start = bench_now();
    for (size_t I = 0; I != Calls; ++I)
      Function(Context);
    const double Time = bench_now() - Start;
    Best = Time < Best ? Time : Best;
  }
  printf("%s\t%.3f\t%016llx\n", Name, Best / Calls,
         (unsigned long long)Checksum);
}

#endif
