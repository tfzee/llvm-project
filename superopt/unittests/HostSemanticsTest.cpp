// Runs the real instructions and compares them with our semantics.

#include "superopt/Dag.h"
#include "gtest/gtest.h"
#include <array>
#include <random>

#if defined(__x86_64__) && defined(__GNUC__)
#include <immintrin.h>

using namespace superopt;

namespace {

using Words = std::array<uint64_t, 4>;

// Inline assembly, so the compiler cannot substitute another instruction.
#define HOST_OP(NAME, MNEMONIC)                                                \
  __attribute__((target("avx2"))) Words NAME(const Words &A, const Words &B) { \
    __m256i L = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(&A));     \
    __m256i R = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(&B));     \
    __m256i Out;                                                               \
    /* AT&T order: last source first. */                                       \
    __asm__(MNEMONIC " %2, %1, %0" : "=x"(Out) : "x"(L), "x"(R));              \
    Words Result;                                                              \
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(&Result), Out);            \
    return Result;                                                             \
  }
HOST_OP(hostAnd, "vpand")
HOST_OP(hostOr, "vpor")
HOST_OP(hostXor, "vpxor")
HOST_OP(hostAndN, "vpandn")
#undef HOST_OP

TEST(HostSemanticsTest, Logic256) {
  if (!__builtin_cpu_supports("avx2"))
    GTEST_SKIP() << "host has no AVX2";

  std::pair<Op, Words (*)(const Words &, const Words &)> Cases[] = {
      {Op::And, hostAnd},
      {Op::Or, hostOr},
      {Op::Xor, hostXor},
      {Op::AndN, hostAndN}};
  std::mt19937_64 Random(1);
  for (auto [Opcode, Host] : Cases) {
    Dag D;
    NodeId Root = D.binary(Opcode, D.input(0, 256), D.input(1, 256));
    for (unsigned Test = 0; Test != 1000; ++Test) {
      Words In[2];
      for (Words &W : In)
        for (uint64_t &Word : W)
          Word = Random();
      Words Expected = Host(In[0], In[1]);
      auto Actual = evaluate(
          D, Root, 4, [&](uint32_t Key, unsigned I) { return In[Key][I]; });
      ASSERT_TRUE(std::equal(Actual.begin(), Actual.end(), Expected.begin()))
          << "opcode " << unsigned(Opcode);
    }
  }
}

using Half = std::array<uint64_t, 2>;

#define HOST_INSERT(NAME, INSN, ELEMENT, CONSTRAINT)                           \
  template <unsigned Imm>                                                      \
  __attribute__((target("avx"))) Half NAME(const Half &A, const Half &B) {     \
    __m128i L = _mm_loadu_si128(reinterpret_cast<const __m128i *>(&A));        \
    ELEMENT;                                                                   \
    __m128i Out;                                                               \
    __asm__(INSN ", %1, %0" : "=x"(Out) : "x"(L), CONSTRAINT(R), "i"(Imm));    \
    Half Result;                                                               \
    _mm_storeu_si128(reinterpret_cast<__m128i *>(&Result), Out);               \
    return Result;                                                             \
  }
#define SCALAR uint64_t R = B[0]
#define VECTOR                                                                 \
  __m128i R = _mm_loadu_si128(reinterpret_cast<const __m128i *>(&B))
HOST_INSERT(hostInsertB, "vpinsrb %3, %k2", SCALAR, "r")
HOST_INSERT(hostInsertW, "vpinsrw %3, %k2", SCALAR, "r")
HOST_INSERT(hostInsertD, "vpinsrd %3, %k2", SCALAR, "r")
HOST_INSERT(hostInsertQ, "vpinsrq %3, %q2", SCALAR, "r")
HOST_INSERT(hostInsertPS, "vinsertps %3, %2", VECTOR, "x")
#undef HOST_INSERT
#undef SCALAR
#undef VECTOR

template <unsigned Lane>
__attribute__((target("avx2"))) Words hostInsert128(const Words &A,
                                                    const Words &B) {
  __m256i L = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(&A));
  __m128i R = _mm_loadu_si128(reinterpret_cast<const __m128i *>(&B));
  __m256i Out;
  __asm__("vinserti128 %3, %2, %1, %0" : "=x"(Out) : "x"(L), "x"(R), "i"(Lane));
  Words Result;
  _mm256_storeu_si256(reinterpret_cast<__m256i *>(&Result), Out);
  return Result;
}

template <typename Register>
void checkInsert(Op Opcode, unsigned Bytes, unsigned Lane,
                 Register (*Host)(const Register &, const Register &)) {
  constexpr unsigned NumWords = std::tuple_size<Register>::value;
  std::mt19937_64 Random(1);
  Dag D;
  NodeId Root =
      D.insert(Opcode, D.input(0, NumWords * 64),
               D.input(1, Opcode == Op::InsertScalar ? 64 : 128), Bytes, Lane);
  for (unsigned Test = 0; Test != 100; ++Test) {
    Register In[2];
    for (Register &R : In)
      for (uint64_t &Word : R)
        Word = Random();
    Register Expected = Host(In[0], In[1]);
    auto Actual = evaluate(D, Root, NumWords, [&](uint32_t Key, unsigned I) {
      return In[Key][I];
    });
    ASSERT_TRUE(std::equal(Actual.begin(), Actual.end(), Expected.begin()))
        << Bytes << " bytes, lane " << Lane;
  }
}

TEST(HostSemanticsTest, Inserts) {
  if (!__builtin_cpu_supports("avx2"))
    GTEST_SKIP() << "host has no AVX2";
  checkInsert(Op::InsertScalar, 1, 0, hostInsertB<0>);
  checkInsert(Op::InsertScalar, 1, 7, hostInsertB<7>);
  checkInsert(Op::InsertScalar, 1, 8, hostInsertB<8>);
  checkInsert(Op::InsertScalar, 1, 15, hostInsertB<15>);
  checkInsert(Op::InsertScalar, 2, 0, hostInsertW<0>);
  checkInsert(Op::InsertScalar, 2, 3, hostInsertW<3>);
  checkInsert(Op::InsertScalar, 2, 7, hostInsertW<7>);
  checkInsert(Op::InsertScalar, 4, 0, hostInsertD<0>);
  checkInsert(Op::InsertScalar, 4, 1, hostInsertD<1>);
  checkInsert(Op::InsertScalar, 4, 2, hostInsertD<2>);
  checkInsert(Op::InsertScalar, 4, 3, hostInsertD<3>);
  checkInsert(Op::InsertScalar, 8, 0, hostInsertQ<0>);
  checkInsert(Op::InsertScalar, 8, 1, hostInsertQ<1>);
  // The lane is in bits 4-5.
  checkInsert(Op::InsertVector, 4, 0, hostInsertPS<0x00>);
  checkInsert(Op::InsertVector, 4, 1, hostInsertPS<0x10>);
  checkInsert(Op::InsertVector, 4, 2, hostInsertPS<0x20>);
  checkInsert(Op::InsertVector, 4, 3, hostInsertPS<0x30>);
  checkInsert(Op::InsertVector, 16, 0, hostInsert128<0>);
  checkInsert(Op::InsertVector, 16, 1, hostInsert128<1>);
}

#define HOST_MOVE_MASK(NAME, MNEMONIC)                                         \
  __attribute__((target("avx2"))) uint32_t NAME(const Words &A) {              \
    __m256i Value = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(&A)); \
    uint32_t Out;                                                              \
    __asm__(MNEMONIC : "=r"(Out) : "x"(Value));                                \
    return Out;                                                                \
  }
HOST_MOVE_MASK(hostMoveMask8, "vpmovmskb %1, %0")
HOST_MOVE_MASK(hostMoveMask32, "vmovmskps %1, %0")
HOST_MOVE_MASK(hostMoveMask64, "vmovmskpd %1, %0")
HOST_MOVE_MASK(hostMoveMask8Half, "vpmovmskb %x1, %0")
HOST_MOVE_MASK(hostMoveMask32Half, "vmovmskps %x1, %0")
HOST_MOVE_MASK(hostMoveMask64Half, "vmovmskpd %x1, %0")
#undef HOST_MOVE_MASK

#define HOST_EXTRACT(NAME, INSN, SIZE)                                         \
  template <unsigned Lane>                                                     \
  __attribute__((target("avx"))) uint64_t NAME(const Half &A) {                \
    __m128i Value = _mm_loadu_si128(reinterpret_cast<const __m128i *>(&A));    \
    uint64_t Out;                                                              \
    __asm__(INSN " %2, %1, %" SIZE "0" : "=r"(Out) : "x"(Value), "i"(Lane));   \
    return Out;                                                                \
  }
HOST_EXTRACT(hostExtractB, "vpextrb", "k")
HOST_EXTRACT(hostExtractW, "vpextrw", "k")
HOST_EXTRACT(hostExtractD, "vpextrd", "k")
HOST_EXTRACT(hostExtractQ, "vpextrq", "q")
#undef HOST_EXTRACT

template <bool Is64>
__attribute__((target("avx"))) uint64_t hostMoveToScalar(const Half &A) {
  __m128i Value = _mm_loadu_si128(reinterpret_cast<const __m128i *>(&A));
  uint64_t Out;
  if (Is64)
    __asm__("vmovq %1, %0" : "=r"(Out) : "x"(Value));
  else
    __asm__("vmovd %1, %k0" : "=r"(Out) : "x"(Value));
  return Out;
}

template <bool Is64>
__attribute__((target("avx"))) Half hostMoveToVector(uint64_t Value) {
  __m128i Out;
  if (Is64)
    __asm__("vmovq %1, %0" : "=x"(Out) : "r"(Value));
  else
    __asm__("vmovd %k1, %0" : "=x"(Out) : "r"(Value));
  Half Result;
  _mm_storeu_si128(reinterpret_cast<__m128i *>(&Result), Out);
  return Result;
}

TEST(HostSemanticsTest, ScalarMoves) {
  if (!__builtin_cpu_supports("avx"))
    GTEST_SKIP() << "host has no AVX";
  const std::tuple<unsigned, unsigned, uint64_t (*)(const Half &)> Cases[] = {
      {1, 0, hostExtractB<0>},         {1, 7, hostExtractB<7>},
      {1, 8, hostExtractB<8>},         {1, 15, hostExtractB<15>},
      {2, 0, hostExtractW<0>},         {2, 3, hostExtractW<3>},
      {2, 7, hostExtractW<7>},         {4, 0, hostExtractD<0>},
      {4, 1, hostExtractD<1>},         {4, 3, hostExtractD<3>},
      {8, 0, hostExtractQ<0>},         {8, 1, hostExtractQ<1>},
      {4, 0, hostMoveToScalar<false>}, {8, 0, hostMoveToScalar<true>}};
  std::mt19937_64 Random(1);
  for (unsigned Test = 0; Test != 100; ++Test) {
    const Half In = {Random(), Random()};
    auto Input = [&](uint32_t, unsigned I) { return I < 2 ? In[I] : 0; };
    for (auto [Bytes, Lane, Host] : Cases) {
      Dag D;
      // The instructions clear the upper half of a 64-bit register, too.
      ASSERT_EQ(Host(In), evaluate(D, D.extract(Bytes, Lane, D.input(0, 128)),
                                   4, Input)[0])
          << Bytes << " bytes, lane " << Lane;
    }
    for (bool Is64 : {false, true}) {
      Dag D;
      const Half Expected =
          Is64 ? hostMoveToVector<true>(In[0]) : hostMoveToVector<false>(In[0]);
      const auto Actual =
          evaluate(D, D.scalarToVector(D.input(0, Is64 ? 64 : 32)), 4, Input);
      ASSERT_TRUE(std::equal(Expected.begin(), Expected.end(), Actual.begin()));
    }
  }
}

#define HOST_EXTEND(NAME, MNEMONIC)                                            \
  __attribute__((target("avx2"))) Words NAME(const Half &In) {                 \
    __m128i Source = _mm_loadu_si128(reinterpret_cast<const __m128i *>(&In));  \
    __m256i Out;                                                               \
    __asm__(MNEMONIC " %1, %0" : "=x"(Out) : "x"(Source));                     \
    Words Result;                                                              \
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(&Result), Out);            \
    return Result;                                                             \
  }
HOST_EXTEND(hostExtendBW, "vpmovsxbw")
HOST_EXTEND(hostExtendBD, "vpmovsxbd")
HOST_EXTEND(hostExtendBQ, "vpmovsxbq")
HOST_EXTEND(hostExtendWD, "vpmovsxwd")
HOST_EXTEND(hostExtendWQ, "vpmovsxwq")
HOST_EXTEND(hostExtendDQ, "vpmovsxdq")
#undef HOST_EXTEND

TEST(HostSemanticsTest, SignExtensions) {
  if (!__builtin_cpu_supports("avx2"))
    GTEST_SKIP() << "host has no AVX2";
  const std::tuple<unsigned, unsigned, Words (*)(const Half &)> Cases[] = {
      {2, 8, hostExtendBW},  {4, 8, hostExtendBD},  {8, 8, hostExtendBQ},
      {4, 16, hostExtendWD}, {8, 16, hostExtendWQ}, {8, 32, hostExtendDQ}};
  std::mt19937_64 Random(1);
  for (auto [Bytes, FromBits, Host] : Cases)
    for (unsigned Test = 0; Test != 100; ++Test) {
      Dag D;
      const Half In = {Random(), Random()};
      const Words Expected = Host(In);
      for (unsigned Width : {128, 256}) { // the lower half is the same
        const auto Actual = evaluate(
            D, D.signExtend(Width, Bytes, FromBits, D.input(0, 128)), 4,
            [&](uint32_t, unsigned I) { return I < 2 ? In[I] : 0; });
        ASSERT_TRUE(std::equal(Expected.begin(), Expected.begin() + Width / 64,
                               Actual.begin()))
            << Bytes << " bytes from " << FromBits << " bits";
      }
    }
}

TEST(HostSemanticsTest, MoveMasks) {
  if (!__builtin_cpu_supports("avx2"))
    GTEST_SKIP() << "host has no AVX2";
  const std::tuple<unsigned, unsigned, uint32_t (*)(const Words &)> Cases[] = {
      {1, 256, hostMoveMask8},      {4, 256, hostMoveMask32},
      {8, 256, hostMoveMask64},     {1, 128, hostMoveMask8Half},
      {4, 128, hostMoveMask32Half}, {8, 128, hostMoveMask64Half}};
  std::mt19937_64 Random(1);
  for (auto [Bytes, Width, Host] : Cases) {
    Dag D;
    const NodeId Root = D.moveMask(Bytes, D.input(0, Width));
    for (unsigned Test = 0; Test != 100; ++Test) {
      Words In;
      for (uint64_t &Word : In)
        Word = Random();
      auto Actual =
          evaluate(D, Root, 4, [&](uint32_t, unsigned I) { return In[I]; });
      ASSERT_EQ(Host(In), Actual[0]) << Bytes << " bytes, " << Width << " bits";
    }
  }
}

/// Returns ZF, and CF as the second bit.
#define HOST_TEST(NAME, MNEMONIC)                                              \
  __attribute__((target("avx2"))) unsigned NAME(const Words &A,                \
                                                const Words &B) {              \
    __m256i L = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(&A));     \
    __m256i R = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(&B));     \
    bool Zero, Carry;                                                          \
    __asm__(MNEMONIC : "=@ccz"(Zero), "=@ccc"(Carry) : "x"(L), "x"(R));        \
    return Zero | Carry << 1;                                                  \
  }
HOST_TEST(hostTest, "vptest %3, %2")
HOST_TEST(hostTest32, "vtestps %3, %2")
HOST_TEST(hostTest64, "vtestpd %3, %2")
HOST_TEST(hostTestHalf, "vptest %x3, %x2")
HOST_TEST(hostTest32Half, "vtestps %x3, %x2")
HOST_TEST(hostTest64Half, "vtestpd %x3, %x2")
#undef HOST_TEST

TEST(HostSemanticsTest, Tests) {
  if (!__builtin_cpu_supports("avx2"))
    GTEST_SKIP() << "host has no AVX2";
  const std::tuple<unsigned, unsigned,
                   unsigned (*)(const Words &, const Words &)>
      Cases[] = {{0, 256, hostTest},       {4, 256, hostTest32},
                 {8, 256, hostTest64},     {0, 128, hostTestHalf},
                 {4, 128, hostTest32Half}, {8, 128, hostTest64Half}};
  std::mt19937_64 Random(1);
  for (auto [Bytes, Width, Host] : Cases) {
    Dag D;
    const NodeId A = D.input(0, Width), B = D.input(1, Width);
    const NodeId Zero = D.test(Op::TestZero, Bytes, A, B);
    const NodeId Carry = D.test(Op::TestCarry, Bytes, A, B);
    unsigned Seen = 0;
    for (unsigned Test = 0; Test != 1000; ++Test) {
      // At most one bit differs from the cases in which a flag is set.
      Words In[2] = {};
      for (unsigned I = 0; I != 4; ++I) {
        In[0][I] = Test % 4 ? Random() : ~uint64_t(0);
        In[1][I] = Test % 4 == 3 ? 0 : Test % 2 ? ~In[0][I] : In[0][I];
      }
      if (Random() % 2)
        In[1][Random() % (Width / 64)] ^= uint64_t(1) << Random() % 64;
      auto Input = [&](uint32_t Key, unsigned I) { return In[Key][I]; };
      const unsigned Expected = Host(In[0], In[1]);
      ASSERT_EQ(Expected, evaluate(D, Zero, 4, Input)[0] |
                              evaluate(D, Carry, 4, Input)[0] << 1)
          << Bytes << " bytes, " << Width << " bits";
      Seen |= 1 << Expected;
    }
    EXPECT_EQ(15u, Seen); // every combination of flags
  }
}

} // namespace

#endif
