// Loops that Clang vectorizes: the image filters of the LLVM test suite, and
// the examples that GCC's vectorizer started with.
//
//   bench         measures every loop
//   bench test    prints a checksum for every loop, for several inputs
//   bench NAME    runs the main function of one of the other tests

#include "bench.h"
#include <cstring>
#include <iterator>

extern "C" {
void boxBlurKernel(int, int, int *, int *);
void dilateKernel(int, int, int *, int *, int *);
void floydDitherKernel(int, int, int *, int *);
void orderedDitherKernel(int, int, int *, int *, int *, int, int);
void bilinearKernel(int, int, int *, int *);
}

// From gcc-loops.cpp.
constexpr int N = 1024, M = 32;
extern unsigned short usa[N];
extern short sa[N], sb[N], sc[N];
extern unsigned ua[N], ub[N], uc[N];
extern int ia[N], ib[N], ic[N], dj[N];
extern float fa[N], fb[N], da[N], db[N], dc[N], dd[N];
extern int a[N * 2], b[N * 2], c[N * 2], d[N * 2];
void example1();
void example2b(int, int);
void example4b(int, int *, int *);
void example4c(int, int *, int *);
void example7(int);
void example9(unsigned *);
void example10a(short *, short *, short *, int *, int *, int *);
void example10b(short *, short *, short *, int *, int *, int *);
void example13(int **, int **, int *);
void example11();
void example23(unsigned short *, unsigned *);
void example24(short, short);
void example25();

// The main functions, renamed by run.py.
int main_gcc_loops(int, char **);
int main_any_of();
int main_argmin_argmax_int();
int main_recurrences();

static constexpr int Size = 1024; // of an image in the largest header
static int Image[Size * Size], Result[16 * 256 * 256], Temporary[Size * Size];
static int Sums[M];
static unsigned Difference;
static int *RowsA[M], *RowsB[M];

struct Case {
  const char *Name;
  bench_function Run;
};

// The kernels fix the width of their images at compile time.
static const Case Cases[] = {
    {"Box blur, 1024x64",
     [](void *) { boxBlurKernel(64, 1024, Image, Result); }},
    {"Dilate, 1024x64",
     [](void *) { dilateKernel(64, 1024, Image, Result, Temporary); }},
    {"Floyd dither, 512x64",
     [](void *) { floydDitherKernel(64, 512, Image, Result); }},
    {"Ordered dither, 512x64",
     [](void *) {
       orderedDitherKernel(64, 512, Image, Result, Temporary, 16, 4);
     }},
    {"Bilinear zoom, 256x32",
     [](void *) { bilinearKernel(32, 256, Image, Result); }},
    {"a[i] = b[i] + c[i]", [](void *) { example1(); }},
    {"a[i] = b[i] & c[i]", [](void *) { example2b(N, 2); }},
    {"a[i] = b[i + 1] + c[i + 3]", [](void *) { example4b(N - 10, ia, ib); }},
    {"b[i] = a[i] > 4 ? 4 : 0", [](void *) { example4c(N, ia, ib); }},
    {"a[i] = b[i + x]", [](void *) { example7(4); }},
    {"sum of differences", [](void *) { example9(&Difference); }},
    {"int and short additions",
     [](void *) { example10a(sa, sb, sc, ia, ib, ic); }},
    {"short to int", [](void *) { example10b(sa, sb, sc, ia, ib, ic); }},
    {"complex multiplication", [](void *) { example11(); }},
    {"every 8th element", [](void *) { example13(RowsA, RowsB, Sums); }},
    {"choice by floats", [](void *) { example24(2, 4); }},
    {"unsigned short << 7", [](void *) { example23(usa, ua); }},
    {"two conditions on floats", [](void *) { example25(); }},
};

/// Fills everything that the loops read. With \p Seed 0, all pixels are like
/// those of an image. Others also have extreme numbers.
static void fill(uint64_t Seed) {
  uint64_t State = Seed * 2 + 1;
  auto Fill = [&](auto &Array) {
    for (auto &Element : Array) {
      const uint64_t Number = bench_random(&State);
      static constexpr int Limits[] = {0, 1, -1, 4, 5, 0x7fff, -0x8000};
      // Additions of signed numbers must not overflow.
      Element = Number % 4 == 0 ? Limits[Number / 4 % std::size(Limits)]
                                : int(Number >> 40 & 0xffff) - 0x8000;
    }
  };
  Fill(usa), Fill(sa), Fill(sb), Fill(sc);
  Fill(ua), Fill(ub), Fill(uc), Fill(ia), Fill(ib), Fill(ic);
  Fill(fa), Fill(fb), Fill(da), Fill(db), Fill(dc), Fill(dd);
  Fill(a), Fill(b), Fill(c), Fill(d);
  // The products of complex numbers.
  for (int *Array : {b, c})
    for (int I = 0; I != N * 2; ++I)
      Array[I] /= 2;
  for (int &Pixel : Image)
    Pixel = bench_random(&State) >> 20 & 0xff;
  for (int I = 0; I != M; ++I) {
    RowsA[I] = Image + I * N;
    RowsB[I] = Image + (I + M) * N;
  }
  std::memset(Result, 0, sizeof(Result));
}

static uint64_t checksum() {
  uint64_t Hash = 0;
  auto Add = [&](auto &Array) {
    Hash = bench_hash(Hash, &Array, sizeof(Array));
  };
  Add(Result), Add(Temporary), Add(Sums), Add(Difference);
  Add(sa), Add(ua), Add(ia), Add(ib), Add(ic), Add(dj);
  Add(a), Add(b), Add(d);
  return Hash;
}

int main(int NumArguments, char **Arguments) {
  const char *Mode = NumArguments > 1 ? Arguments[1] : "";
  if (!std::strcmp(Mode, "gcc-loops"))
    return main_gcc_loops(1, Arguments);
  if (!std::strcmp(Mode, "any-of"))
    return main_any_of();
  if (!std::strcmp(Mode, "argmin-argmax-int"))
    return main_argmin_argmax_int();
  if (!std::strcmp(Mode, "recurrences"))
    return main_recurrences();

  const bool IsTest = !std::strcmp(Mode, "test");
  for (const Case &C : Cases) {
    for (uint64_t Seed = 0; Seed != (IsTest ? 5 : 1); ++Seed) {
      fill(Seed);
      C.Run(nullptr);
      if (IsTest)
        std::printf("%s, input %d: %016llx\n", C.Name, int(Seed),
                    (unsigned long long)checksum());
    }
    if (!IsTest)
      bench_run(C.Name, C.Run, nullptr, checksum());
  }
  return 0;
}
