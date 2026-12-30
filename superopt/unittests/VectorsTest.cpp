#include "Vectors.h"
#include "X86Shuffles.h"
#include "gtest/gtest.h"
#include <cstring>
#include <random>

using namespace llvm;
using namespace superopt;

namespace {

constexpr unsigned Register = 32, NumSamples = 8, Bytes = Register * NumSamples;
using Values = std::array<uint8_t, Bytes>;

/// Every kind of operation, with operands 0, 1 and 2.
std::vector<Node> operations() {
  std::vector<Node> Result;
  for (Op O : {Op::And, Op::Or, Op::Xor, Op::AndN, Op::ShuffleBytes})
    Result.push_back({O, 256, 0, 1});
  for (const ElementForm &Form : elementForms()) {
    Node N{Form.Opcode, 256, 0, 1, Form.ElementBytes};
    if (isShift(Form.Opcode)) {
      N.Rhs = 0;
      for (unsigned Amount : {1, 5, Form.ElementBytes * 8 - 1}) {
        N.Amount = Amount;
        Result.push_back(N);
      }
    } else {
      N.Rhs = Form.Opcode != Op::Absolute;
      Result.push_back(N);
    }
  }
  Result.push_back({Op::PermuteElements, 256, 0, 1, 4});
  for (uint8_t ElementBytes : {1, 2, 4, 8}) {
    Result.push_back({Op::CompareGreaterUnsigned, 256, 0, 1, ElementBytes});
    Node N{Op::PermuteTwo, 256, 0, 1, ElementBytes};
    N.Third = 2;
    Result.push_back(N);
  }
  for (uint8_t Table : {0x01, 0x96, 0xe8, 0xca}) {
    Node N{Op::Ternary, 256, 0, 1};
    N.Third = 2;
    N.Amount = Table;
    Result.push_back(N);
  }
  for (uint8_t ElementBytes : {1, 4, 8}) {
    Node N{Op::Blend, 256, 0, 1, ElementBytes};
    N.Third = 2;
    Result.push_back(N);
  }
  for (const auto &[I, N] : enumerate(allShuffles()))
    if (N.Width == 256 && I % 50 == 0) {
      Result.push_back(N);
      Result.back().Lhs = 0;
      Result.back().Rhs = any_of(N.Mask, [](uint8_t Source) {
        return Source >= FromRhs && Source != ZeroByte;
      });
    }
  return Result;
}

unsigned numOperands(const Node &N) {
  return hasThird(N.Opcode) ? 3 : N.Lhs == N.Rhs ? 1 : 2;
}

struct VectorsTest : testing::Test {
  std::mt19937_64 Random{1};

  /// Random numbers, small ones, and those next to a limit.
  void fill(Values &V) {
    static constexpr uint8_t Limits[] = {0, 1, 0x7f, 0x80, 0xff};
    const unsigned Kind = Random() % 4;
    for (auto [I, Byte] : enumerate(V))
      Byte = Kind == 0   ? Random()
             : Kind == 1 ? Random() % 8
             : Kind == 2 ? Limits[Random() % 5]
             : I % 8     ? 0 // small also as a large element
                         : Random() % 64;
  }
  void fill(Values (&In)[3]) {
    for (Values &V : In)
      fill(V);
    // Large numbers are never equal by chance.
    for (unsigned I = 0; I != Bytes; I += 8)
      if (Random() % 4 == 0)
        std::memcpy(&In[1][I], &In[0][I], 8);
  }
  void apply(const Node &N, const Values (&In)[3], Values &Out) {
    const uint8_t *Operands[] = {In[0].data(), In[1].data(), In[2].data()};
    applyOperation(N, ArrayRef(Operands).take_front(numOperands(N)), Out.data(),
                   Bytes);
  }
};

TEST_F(VectorsTest, SameResultsAsTheDag) {
  for (const Node &N : operations()) {
    Dag D;
    for (unsigned I = 0; I != 3; ++I)
      D.input(I, 256);
    const NodeId Root = D.withOperands(N, [](NodeId Id) { return Id; });
    for (unsigned Test = 0; Test != 20; ++Test) {
      Values In[3], Out;
      fill(In);
      apply(N, In, Out);
      for (unsigned First = 0; First != Bytes; First += Register) {
        const auto Expected =
            evaluate(D, Root, Register / 8, [&](uint32_t Key, unsigned I) {
              uint64_t Word;
              std::memcpy(&Word, &In[Key][First + I * 8], 8);
              return Word;
            });
        ASSERT_EQ(0, std::memcmp(Expected.data(), &Out[First], Register))
            << "opcode " << unsigned(N.Opcode) << ", "
            << unsigned(N.ElementBytes) << " bytes";
      }
    }
  }
}

TEST_F(VectorsTest, InversesAreNecessary) {
  for (const Node &N : operations())
    for (unsigned Slot = 0; Slot != numOperands(N); ++Slot) {
      if (hasThird(N.Opcode) && N.Opcode != Op::Blend)
        break; // other solvers find these
      unsigned KnownBits = 0;
      for (unsigned Test = 0; Test != 300; ++Test) {
        Values In[3], Out, Care, OtherCare, OtherValue;
        fill(In);
        apply(N, In, Out);
        for (uint8_t &Byte : Care)
          Byte = Test % 3 == 0 ? 0xff : Test % 3 == 1 ? Random() : 0x80;
        for (unsigned I = 0; I != Bytes; ++I)
          Out[I] &= Care[I];
        const uint8_t *Operands[] = {In[0].data(), In[1].data(), In[2].data()};
        const uint8_t *Hidden = std::exchange(Operands[Slot], nullptr);
        // The operand that we used is one of those that are possible.
        ASSERT_TRUE(invertOperation(
            N, Slot, ArrayRef(Operands).take_front(numOperands(N)),
            {Care.data(), Out.data()}, OtherCare.data(), OtherValue.data(),
            Bytes))
            << "opcode " << unsigned(N.Opcode) << ", "
            << unsigned(N.ElementBytes) << " bytes, operand " << Slot;
        for (unsigned I = 0; I != Bytes; ++I) {
          ASSERT_EQ(Hidden[I] & OtherCare[I], OtherValue[I])
              << "opcode " << unsigned(N.Opcode) << ", "
              << unsigned(N.ElementBytes) << " bytes, operand " << Slot;
          KnownBits += OtherCare[I] != 0;
        }
      }
      if (N.Opcode != Op::MultiplyHighSigned)
        EXPECT_GT(KnownBits, 0u) << "opcode " << unsigned(N.Opcode);
    }
}

TEST_F(VectorsTest, SolvesForConstants) {
  for (Node N : operations()) {
    if (hasThird(N.Opcode) || N.Opcode == Op::Shuffle ||
        N.Opcode == Op::Absolute || N.Opcode == Op::SumOfDifferences ||
        N.Opcode == Op::RotateLeft) // the solver tries all amounts
      continue;
    for (bool KnownIsLhs : {true, false}) {
      if (isShift(N.Opcode) && !KnownIsLhs)
        continue;
      for (unsigned Test = 0; Test != 100; ++Test) {
        // The same constant for all samples, in elements of 8 bytes.
        Values In[3], Out, Care;
        fill(In);
        const unsigned Slot = KnownIsLhs;
        for (unsigned I = 8; I != Bytes; ++I)
          In[Slot][I] = In[Slot][I - 8];
        apply(N, In, Out);
        Care.fill(0xff);
        SmallVector<ByteValue> Constants;
        solveConstant(N, KnownIsLhs, In[1 - Slot].data(),
                      {Care.data(), Out.data()}, Bytes, Constants);
        const bool IsRight = any_of(Constants, [&](const ByteValue &Constant) {
          Values Again[3] = {In[0], In[1], In[2]}, Result;
          Node M = N;
          if (isShift(N.Opcode))
            M.Amount = Constant[0];
          else
            for (unsigned I = 0; I != Bytes; ++I)
              Again[Slot][I] = Constant[I % Register];
          apply(M, Again, Result);
          return Result == Out;
        });
        // Pairs of factors are only guessed.
        if (N.Opcode != Op::MultiplyAddWords &&
            N.Opcode != Op::MultiplyAddBytes)
          ASSERT_TRUE(IsRight) << "opcode " << unsigned(N.Opcode) << ", "
                               << unsigned(N.ElementBytes) << " bytes, test "
                               << Test << (KnownIsLhs ? ", Rhs" : ", Lhs");
      }
    }
  }
}

} // namespace
