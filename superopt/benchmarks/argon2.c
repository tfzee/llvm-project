// Hashes a password with as much memory as fits into the caches, and with more.

#include "argon2.h"
#include "bench.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
  argon2_type Type;
  uint32_t Memory; // in KB
} Case;

static uint8_t Output[32];

static void hash(void *Context) {
  static const char Password[] = "correct horse battery staple";
  static const char Salt[] = "0123456789abcdef";
  const Case *C = (const Case *)Context;
  if (argon2_hash(/*t_cost=*/3, C->Memory, /*parallelism=*/1, Password,
                  strlen(Password), Salt, strlen(Salt), Output, sizeof(Output),
                  NULL, 0, C->Type, ARGON2_VERSION_NUMBER) != ARGON2_OK)
    abort();
}

static void run(const char *Name, argon2_type Type, uint32_t Memory) {
  Case C = {Type, Memory};
  hash(&C);
  bench_run(Name, hash, &C, bench_hash(0, Output, sizeof(Output)));
}

int main(void) {
  run("Argon2id, 256 KB", Argon2_id, 256);
  run("Argon2id, 4 MB", Argon2_id, 4096);
  run("Argon2d, 256 KB", Argon2_d, 256);
  run("Argon2i, 256 KB", Argon2_i, 256);
  return 0;
}
