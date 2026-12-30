// Hashes inputs of typical sizes, and runs each SIMD version on its own.

#include "blake3.h"
#include "bench.h"
#include "blake3_impl.h"
#include <string.h>

enum { MaxSize = 1 << 20 };
static uint8_t Input[MaxSize];
static uint8_t Output[64 * BLAKE3_OUT_LEN];

static void hash(void *Context) {
  blake3_hasher Hasher;
  blake3_hasher_init(&Hasher);
  blake3_hasher_update(&Hasher, Input, *(const size_t *)Context);
  blake3_hasher_finalize(&Hasher, Output, BLAKE3_OUT_LEN);
}

typedef void (*hash_many)(const uint8_t *const *Inputs, size_t NumInputs,
                          size_t Blocks, const uint32_t Key[8],
                          uint64_t Counter, bool IncrementCounter,
                          uint8_t Flags, uint8_t FlagsStart, uint8_t FlagsEnd,
                          uint8_t *Out);

static void hash_chunks(void *Context) {
  static const uint32_t Key[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  const uint8_t *Chunks[64];
  for (int I = 0; I != 64; ++I)
    Chunks[I] = Input + I * BLAKE3_CHUNK_LEN;
  (*(const hash_many *)Context)(Chunks, 64, 16, Key, 0, true, 0, CHUNK_START,
                                CHUNK_END, Output);
}

static void run(const char *Name, bench_function Function, void *Context) {
  memset(Output, 0, sizeof(Output));
  Function(Context);
  bench_run(Name, Function, Context, bench_hash(0, Output, sizeof(Output)));
}

int main(void) {
  uint64_t State = 1;
  for (size_t I = 0; I != MaxSize; ++I)
    Input[I] = (uint8_t)(bench_random(&State) >> 32);

  size_t Sizes[] = {64, 1024, 16384, MaxSize};
  run("hash 64 B", hash, &Sizes[0]);
  run("hash 1 KB", hash, &Sizes[1]);
  run("hash 16 KB", hash, &Sizes[2]);
  run("hash 1 MB", hash, &Sizes[3]);
  hash_many Versions[] = {blake3_hash_many_sse2, blake3_hash_many_sse41,
                          blake3_hash_many_avx2};
  run("64 chunks, SSE2", hash_chunks, &Versions[0]);
  run("64 chunks, SSE4.1", hash_chunks, &Versions[1]);
  run("64 chunks, AVX2", hash_chunks, &Versions[2]);
  return 0;
}
