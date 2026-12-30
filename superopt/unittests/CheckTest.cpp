#include "superopt/Check.h"
#include "llvm/ADT/StringRef.h"
#include "gtest/gtest.h"
#include <random>

using llvm::SmallVector;
using namespace superopt;

namespace {

struct CheckTest : testing::Test {
  Dag D;
  NodeId A = D.input(1, 128), B = D.input(2, 128), C = D.input(3, 128);
  NodeId Ones = D.constant(Op::Ones, 128), Zero = D.constant(Op::Zero, 128);
};

TEST_F(CheckTest, ProvesIdentities) {
  // ~a & b
  EXPECT_EQ(Verdict::Equal,
            checkEquivalent(D, D.binary(Op::And, D.binary(Op::Xor, A, Ones), B),
                            D.binary(Op::AndN, A, B)));
  // a & (b | c) == (a & b) | (a & c)
  EXPECT_EQ(Verdict::Equal,
            checkEquivalent(D, D.binary(Op::And, A, D.binary(Op::Or, B, C)),
                            D.binary(Op::Or, D.binary(Op::And, A, B),
                                     D.binary(Op::And, A, C))));
  // An input that does not matter.
  EXPECT_EQ(Verdict::Equal, checkEquivalent(D, D.binary(Op::AndN, B, B), Zero));
}

TEST_F(CheckTest, RejectsWrongRewrites) {
  EXPECT_EQ(Verdict::Different, checkEquivalent(D, D.binary(Op::AndN, A, B),
                                                D.binary(Op::AndN, B, A)));
  EXPECT_EQ(Verdict::Different, checkEquivalent(D, D.binary(Op::Or, A, B),
                                                D.binary(Op::Xor, A, B)));
  EXPECT_EQ(Verdict::Different, checkEquivalent(D, A, B));
  EXPECT_EQ(Verdict::Different, checkEquivalent(D, Zero, Ones));
}

TEST_F(CheckTest, FindsSingleDifferingRowAcrossWords) {
  // The AND of N inputs differs from zero in exactly one of 2^N rows.
  NodeId All = A;
  for (unsigned N = 2; N <= 16; ++N) {
    All = D.binary(Op::And, All, D.input(100 + N, 128));
    EXPECT_EQ(Verdict::Different, checkEquivalent(D, All, Zero)) << N;
  }
}

TEST_F(CheckTest, GivesUpOnComplexExpressions) {
  NodeId L = D.binary(Op::And, D.binary(Op::And, A, B), C);
  NodeId R = D.binary(Op::And, A, D.binary(Op::And, B, C));
  EXPECT_EQ(Verdict::Equal, checkEquivalent(D, L, R));
  EXPECT_EQ(Verdict::Unknown, checkEquivalent(D, L, R, /*MaxNodes=*/4, nullptr,
                                              /*MaxConflicts=*/0));
}

TEST_F(CheckTest, ProvesAdditions) {
  for (unsigned Bytes : {1, 2, 4, 8}) {
    auto Add = [&](NodeId L, NodeId R) {
      return D.arithmetic(Op::Add, Bytes, L, R);
    };
    auto Sub = [&](NodeId L, NodeId R) {
      return D.arithmetic(Op::Subtract, Bytes, L, R);
    };
    EXPECT_EQ(Verdict::Equal,
              checkEquivalent(D, Add(Add(A, B), C), Add(A, Add(C, B))));
    EXPECT_EQ(Verdict::Equal,
              checkEquivalent(D, Sub(A, Sub(B, C)), Add(Sub(A, B), C)));
    EXPECT_EQ(Verdict::Different, checkEquivalent(D, Sub(A, B), Sub(B, A)));
    // -a is ~a + 1.
    EXPECT_EQ(Verdict::Equal,
              checkEquivalent(D, Sub(Zero, A),
                              Sub(D.binary(Op::Xor, A, Ones), Ones)));
    // With and without a carry.
    NodeId Both = D.binary(Op::And, A, B), One = D.binary(Op::Xor, A, B);
    EXPECT_EQ(Verdict::Equal,
              checkEquivalent(D, Add(One, Both), D.binary(Op::Or, A, B)));
    EXPECT_EQ(Verdict::Different,
              checkEquivalent(D, Add(One, A), D.binary(Op::Or, One, A)));
    // Carries stay within an element.
    EXPECT_EQ(Verdict::Different,
              checkEquivalent(D, Add(A, B),
                              D.arithmetic(Op::Add, Bytes == 1 ? 2 : 1, A, B)));
  }
}

TEST_F(CheckTest, ProvesLongSums) {
  auto Sum = [&](unsigned Bytes, bool Reverse, NodeId Last) {
    NodeId Result = Last;
    for (unsigned I = 0; I != 20; ++I) {
      const NodeId Term = D.input(200 + (Reverse ? 19 - I : I), 128);
      Result = D.arithmetic((Reverse ? 19 - I : I) % 3 ? Op::Add : Op::Subtract,
                            Bytes, Result, Term);
    }
    return Result;
  };
  for (unsigned Bytes : {1, 2, 4, 8}) {
    EXPECT_EQ(Verdict::Equal,
              checkEquivalent(D, Sum(Bytes, false, A), Sum(Bytes, true, A)));
    EXPECT_NE(Verdict::Equal,
              checkEquivalent(D, Sum(Bytes, false, A), Sum(Bytes, true, B)));
  }
  // 256 times a byte is 0, but not 256 times a larger element.
  auto Times256 = [&](unsigned Bytes) {
    NodeId Result = A;
    for (unsigned I = 0; I != 8; ++I)
      Result = D.arithmetic(Op::Add, Bytes, Result, Result);
    return D.arithmetic(Op::Add, Bytes, Result, B);
  };
  EXPECT_EQ(Verdict::Equal,
            checkEquivalent(D, Times256(1), D.arithmetic(Op::Add, 1, B, Zero)));
  EXPECT_EQ(Verdict::Different,
            checkEquivalent(D, Times256(2), D.arithmetic(Op::Add, 2, B, Zero)));
}

TEST_F(CheckTest, ProvesLargeBlocksPieceByPiece) {
  // A hash function with a change in every round. Nothing could prove the end
  // result from the inputs.
  auto Rotate = [&](NodeId V, unsigned Amount) {
    return D.binary(Op::Or, D.shift(Op::ShiftRight, 4, Amount, V),
                    D.shift(Op::ShiftLeft, 4, 32 - Amount, V));
  };
  auto Add = [&](NodeId L, NodeId R) { return D.arithmetic(Op::Add, 4, L, R); };
  auto Hash = [&](bool AddFirst, unsigned WrongRound) {
    NodeId X = A, Y = B;
    for (unsigned Round = 0; Round != 30; ++Round) {
      const NodeId Message = D.input(100 + Round, 128);
      X = AddFirst ? Add(Add(X, Message), Y) : Add(Add(X, Y), Message);
      Y = Rotate(D.binary(Op::Xor, Y, X), Round == WrongRound ? 13 : 12);
    }
    return SmallVector<NodeId>{X, Y};
  };
  const auto Old = Hash(false, ~0u), New = Hash(true, ~0u);
  EXPECT_EQ(SmallVector<Verdict>(2, Verdict::Equal), checkBlocks(D, Old, New));
  EXPECT_EQ(SmallVector<Verdict>(2, Verdict::Different),
            checkBlocks(D, Old, Hash(true, 0)));
  // One result can be fine if another one is not.
  EXPECT_EQ((SmallVector<Verdict>{Verdict::Equal, Verdict::Different}),
            checkBlocks(D, Old, Hash(true, 29)));
}

TEST_F(CheckTest, ProvesInserts) {
  NodeId X = D.input(10, 64), Y = D.input(11, 64);
  auto Insert = [&](NodeId V, NodeId E, unsigned Bytes, unsigned Lane) {
    return D.insert(Op::InsertScalar, V, E, Bytes, Lane);
  };
  // Different lanes can be written in any order, the same lane cannot.
  EXPECT_EQ(Verdict::Equal,
            checkEquivalent(D, Insert(Insert(A, X, 4, 0), Y, 4, 1),
                            Insert(Insert(A, Y, 4, 1), X, 4, 0)));
  EXPECT_EQ(Verdict::Different,
            checkEquivalent(D, Insert(Insert(A, X, 4, 1), Y, 4, 1),
                            Insert(Insert(A, Y, 4, 1), X, 4, 1)));
  // Lanes of different sizes that overlap in one byte.
  EXPECT_EQ(Verdict::Different,
            checkEquivalent(D, Insert(Insert(A, X, 4, 0), Y, 1, 3),
                            Insert(Insert(A, Y, 1, 3), X, 4, 0)));
  EXPECT_EQ(Verdict::Different,
            checkEquivalent(D, Insert(A, X, 1, 15), Insert(A, X, 1, 14)));
  EXPECT_EQ(Verdict::Different,
            checkEquivalent(D, Insert(A, X, 4, 0), Insert(A, X, 8, 0)));
  // An overwritten element does not matter.
  EXPECT_EQ(Verdict::Equal,
            checkEquivalent(D, Insert(Insert(A, X, 2, 1), Y, 4, 0),
                            Insert(A, Y, 4, 0)));
}

// The proof splits values into bytes, evaluate() works on whole registers.
TEST_F(CheckTest, ByteProofsAgreeWithEvaluation) {
  std::mt19937_64 Random(1);
  unsigned Equal = 0, Different = 0;
  for (unsigned Test = 0; Test != 100; ++Test) {
    Dag D;
    NodeId Scalars[] = {D.input(0, 64), D.input(1, 64)};
    llvm::SmallVector<NodeId> Values = {D.input(2, 128), D.input(3, 128),
                                        D.constant(Op::Zero, 128)};
    for (unsigned I = 0; I != 12; ++I) {
      NodeId L = Values[Random() % Values.size()];
      NodeId R = Values[Random() % Values.size()];
      unsigned Bytes = 1u << Random() % 4;
      // Few different lanes, so that inserts often overlap.
      unsigned Lane = Random() % std::min(16 / Bytes, 3u);
      switch (Random() % 4) {
      case 3: {
        // Whole elements, so that equal results are not too rare.
        ByteMask Mask = {};
        for (unsigned First = 0; First != 16; First += 8) {
          unsigned Source = Random() % 5;
          for (unsigned I = 0; I != 8; ++I)
            Mask[First + I] = Source == 4
                                  ? ZeroByte
                                  : Source / 2 * FromRhs + Source % 2 * 8 + I;
        }
        Values.push_back(D.shuffle(128, Mask, L, R));
        break;
      }
      case 0:
        Values.push_back(D.binary(Op(unsigned(Op::And) + Random() % 4), L, R));
        break;
      case 1:
        Values.push_back(
            D.insert(Op::InsertScalar, L, Scalars[Random() % 2], Bytes, Lane));
        break;
      case 2:
        Values.push_back(D.insert(Op::InsertVector, L, R, Bytes, Lane));
        break;
      }
    }
    llvm::SmallVector<llvm::SmallVector<uint64_t>> Results(Values.size());
    for (unsigned Sample = 0; Sample != 50; ++Sample) {
      uint64_t In[4][2];
      for (auto &Register : In)
        for (uint64_t &Word : Register)
          Word = Random();
      for (unsigned I = 0; I != Values.size(); ++I)
        Results[I].append(
            evaluate(D, Values[I], 2,
                     [&](uint32_t Key, unsigned W) { return In[Key][W]; }));
    }
    for (unsigned I = 0; I != Values.size(); ++I) {
      for (unsigned J = 0; J != I; ++J) {
        if (Values[I] == Values[J])
          continue;
        bool Same = Results[I] == Results[J];
        (Same ? Equal : Different)++;
        EXPECT_EQ(Same ? Verdict::Equal : Verdict::Different,
                  checkEquivalent(D, Values[I], Values[J]));
      }
    }
  }
  EXPECT_GT(Equal, 100u);
  EXPECT_GT(Different, 100u);
}

ByteMask mask(std::initializer_list<int> Elements, unsigned Size) {
  // Element numbers continue in the second operand; -1 is zero.
  ByteMask Mask = {};
  unsigned Byte = 0;
  for (int Element : Elements)
    for (unsigned I = 0; I != Size; ++I)
      Mask[Byte++] = Element < 0           ? ZeroByte
                     : Element * Size < 16 ? Element * Size + I
                                           : FromRhs + Element * Size - 16 + I;
  return Mask;
}

TEST_F(CheckTest, NormalizesShuffles) {
  auto Shuffle = [&](std::initializer_list<int> M, NodeId L, NodeId R) {
    return D.shuffle(128, mask(M, 4), L, R);
  };
  EXPECT_EQ(A, Shuffle({0, 1, 2, 3}, A, B));
  EXPECT_EQ(B, Shuffle({4, 5, 6, 7}, A, B));
  EXPECT_EQ(Zero, Shuffle({-1, -1, -1, -1}, A, B));
  EXPECT_EQ(Shuffle({4, 0, 5, 1}, A, B), Shuffle({0, 4, 1, 5}, B, A));
  EXPECT_EQ(Shuffle({3, 4, 6, 1}, A, A), Shuffle({3, 0, 2, 1}, A, B));
  EXPECT_NE(Shuffle({0, 4, 1, 5}, A, B), Shuffle({0, 4, 1, 5}, B, A));
  // The lower half of a wider value is not the value.
  NodeId Wide = D.input(20, 256);
  NodeId Low = Shuffle({0, 1, 2, 3}, Wide, Wide);
  EXPECT_NE(Wide, Low);
  EXPECT_FALSE(isInstruction(D[Low]));
}

TEST_F(CheckTest, ProvesShuffles) {
  auto Shuffle = [&](std::initializer_list<int> M, NodeId L, NodeId R) {
    return D.shuffle(128, mask(M, 4), L, R);
  };
  NodeId Twice = Shuffle({1, 2, 3, 0}, Shuffle({3, 2, 1, 0}, A, A), A);
  EXPECT_EQ(Verdict::Equal,
            checkEquivalent(D, Twice, Shuffle({2, 1, 0, 3}, A, A)));
  EXPECT_EQ(Verdict::Different,
            checkEquivalent(D, Twice, Shuffle({2, 1, 3, 0}, A, A)));
  // The same bytes of another operand.
  EXPECT_EQ(Verdict::Different, checkEquivalent(D, Shuffle({0, 5, 2, 3}, A, B),
                                                Shuffle({0, 5, 2, 3}, A, C)));
  // Zero is not the byte that was there.
  EXPECT_EQ(Verdict::Different,
            checkEquivalent(D, Shuffle({0, 1, 2, -1}, A, A), A));
  EXPECT_EQ(Verdict::Equal, checkEquivalent(D, Shuffle({0, 4, 1, 5}, A, Zero),
                                            Shuffle({0, -1, 1, -1}, A, A)));
}

TEST_F(CheckTest, NormalizesConstants) {
  ByteValue Value = {};
  EXPECT_EQ(Zero, D.constant(128, Value));
  Value.fill(0xff);
  EXPECT_EQ(Ones, D.constant(128, Value));
  // Bytes beyond the width do not matter.
  Value[0] = 1;
  ByteValue Other = Value;
  Other[16] = 1;
  EXPECT_EQ(D.constant(128, Value), D.constant(128, Other));
  EXPECT_NE(D.constant(256, Value), D.constant(256, Other));
}

ByteValue splat(uint8_t Byte) {
  ByteValue Value;
  Value.fill(Byte);
  return Value;
}

TEST_F(CheckTest, ProvesShiftsAndConstants) {
  auto Shift = [&](Op O, unsigned Bytes, unsigned Amount, NodeId V) {
    return D.shift(O, Bytes, Amount, V);
  };
  auto And = [&](NodeId V, uint8_t Byte) {
    return D.binary(Op::And, V, D.constant(128, splat(Byte)));
  };
  // The size of the elements does not matter if the mask removes the
  // difference.
  EXPECT_EQ(Verdict::Equal,
            checkEquivalent(D, And(Shift(Op::ShiftRight, 2, 4, A), 0x0f),
                            And(Shift(Op::ShiftRight, 8, 4, A), 0x0f)));
  EXPECT_EQ(Verdict::Different,
            checkEquivalent(D, And(Shift(Op::ShiftRight, 2, 4, A), 0x1f),
                            And(Shift(Op::ShiftRight, 8, 4, A), 0x1f)));
  // One bit of the mask is wrong.
  EXPECT_EQ(Verdict::Equal,
            checkEquivalent(D, Shift(Op::ShiftRight, 2, 4, And(A, 0xf0)),
                            And(Shift(Op::ShiftRight, 2, 4, A), 0x0f)));
  EXPECT_EQ(Verdict::Different,
            checkEquivalent(D, Shift(Op::ShiftRight, 2, 4, And(A, 0xf0)),
                            And(Shift(Op::ShiftRight, 2, 4, A), 0x0e)));
  // Only the sign differs.
  EXPECT_EQ(Verdict::Different,
            checkEquivalent(D, Shift(Op::ShiftRight, 4, 3, A),
                            Shift(Op::ShiftRightSigned, 4, 3, A)));
  EXPECT_EQ(Verdict::Equal,
            checkEquivalent(D, Shift(Op::ShiftRight, 4, 31, A),
                            Shift(Op::ShiftRight, 4, 31,
                                  Shift(Op::ShiftRightSigned, 4, 7, A))));
  // Whole bytes are shuffles, and too large amounts are allowed.
  EXPECT_EQ(Op::Shuffle, D[Shift(Op::ShiftLeft, 4, 16, A)].Opcode);
  EXPECT_EQ(A, Shift(Op::ShiftLeft, 4, 0, A));
  EXPECT_EQ(Zero, Shift(Op::ShiftLeft, 4, 32, A));
  EXPECT_EQ(Shift(Op::ShiftRightSigned, 4, 31, A),
            Shift(Op::ShiftRightSigned, 4, 200, A));
}

TEST_F(CheckTest, ProvesByteShuffles) {
  ByteValue Reverse = {};
  ByteMask Mask = {};
  for (unsigned I = 0; I != 15; ++I)
    Reverse[I] = Mask[I] = 15 - I;
  Reverse[15] = 0x80;
  Mask[15] = ZeroByte;
  NodeId Positions = D.constant(128, Reverse);
  EXPECT_EQ(Verdict::Equal, checkEquivalent(D, D.shuffleBytes(A, Positions),
                                            D.shuffle(128, Mask, A, A)));
  // Bits 4-6 of a position do not matter, bit 7 does.
  Reverse[0] |= 0x70;
  EXPECT_EQ(Verdict::Equal,
            checkEquivalent(D, D.shuffleBytes(A, Positions),
                            D.shuffleBytes(A, D.constant(128, Reverse))));
  Reverse[0] |= 0x80;
  EXPECT_EQ(Verdict::Different,
            checkEquivalent(D, D.shuffleBytes(A, Positions),
                            D.shuffleBytes(A, D.constant(128, Reverse))));
  // Computed positions work, too.
  EXPECT_EQ(
      Verdict::Equal,
      checkEquivalent(D, D.shuffleBytes(A, Positions),
                      D.shuffleBytes(A, D.binary(Op::Or, Positions, Zero))));
}

TEST_F(CheckTest, ProvesUnknownPositions) {
  auto Splat = [&](unsigned Width, uint8_t Byte) {
    ByteValue Value = {};
    std::fill_n(Value.begin(), Width / 8, Byte);
    return D.constant(Width, Value);
  };
  EXPECT_EQ(Verdict::Different,
            checkEquivalent(D, D.shuffleBytes(A, B), D.shuffleBytes(A, C)));
  for (unsigned Width : {128, 256}) {
    const NodeId X = D.input(10, Width), Y = D.input(11, Width),
                 P = D.input(12, Width);
    const NodeId Lookup = D.shuffleBytes(X, P);
    auto Masked = [&](uint8_t Mask) {
      return D.shuffleBytes(X, D.binary(Op::And, P, Splat(Width, Mask)));
    };
    EXPECT_EQ(Verdict::Equal, checkEquivalent(D, Lookup, Masked(0x8f)));
    EXPECT_EQ(Verdict::Different, checkEquivalent(D, Lookup, Masked(0x0f)));
    EXPECT_EQ(Verdict::Different, checkEquivalent(D, Lookup, Masked(0x87)));
    EXPECT_EQ(Verdict::Equal,
              checkEquivalent(D,
                              D.binary(Op::Xor, Lookup, D.shuffleBytes(Y, P)),
                              D.shuffleBytes(D.binary(Op::Xor, X, Y), P)));
  }
  // Every half has its own table.
  const NodeId X = D.input(10, 256), P = D.input(12, 256);
  ByteMask Swap = {}, LowTwice = {};
  for (unsigned I = 0; I != 32; ++I) {
    Swap[I] = I ^ 16;
    LowTwice[I] = I % 16;
  }
  const NodeId Low = D.shuffle(256, LowTwice, X, X);
  EXPECT_EQ(Verdict::Different,
            checkEquivalent(D, D.shuffleBytes(X, P), D.shuffleBytes(Low, P)));
  EXPECT_EQ(Verdict::Equal,
            checkEquivalent(D, D.shuffleBytes(Low, P),
                            D.shuffleBytes(D.shuffle(256, Swap, Low, Low), P)));

  // VPERMD ignores all but three bits of every position, and never clears.
  const NodeId Permuted = D.permuteElements(X, P);
  ByteValue Bits = {};
  for (unsigned I = 0; I != 32; I += 4)
    Bits[I] = 7;
  EXPECT_EQ(
      Verdict::Equal,
      checkEquivalent(
          D, Permuted,
          D.permuteElements(X, D.binary(Op::And, P, D.constant(256, Bits)))));
  Bits[4] = 3;
  EXPECT_EQ(
      Verdict::Different,
      checkEquivalent(
          D, Permuted,
          D.permuteElements(X, D.binary(Op::And, P, D.constant(256, Bits)))));
}

TEST_F(CheckTest, ProvesComparisons) {
  for (unsigned Bytes : {1, 2, 4, 8}) {
    auto Equal = [&](NodeId L, NodeId R) {
      return D.arithmetic(Op::CompareEqual, Bytes, L, R);
    };
    auto Greater = [&](NodeId L, NodeId R) {
      return D.arithmetic(Op::CompareGreater, Bytes, L, R);
    };
    EXPECT_EQ(
        Verdict::Equal,
        checkEquivalent(D, Equal(D.binary(Op::Xor, A, B), Zero), Equal(B, A)));
    // Exactly one of a < b, a == b and a > b.
    EXPECT_EQ(
        Verdict::Equal,
        checkEquivalent(D,
                        D.binary(Op::Xor, Greater(A, B),
                                 D.binary(Op::Xor, Greater(B, A), Equal(A, B))),
                        Ones));
    EXPECT_EQ(Verdict::Different,
              checkEquivalent(D, Greater(A, B), Greater(B, A)));
    // Signed: -1 is not greater than 0.
    EXPECT_EQ(Verdict::Equal, checkEquivalent(D, Greater(Ones, Zero), Zero));
    EXPECT_EQ(Verdict::Different,
              checkEquivalent(
                  D, Equal(A, B),
                  D.arithmetic(Op::CompareEqual, Bytes == 1 ? 2 : 1, A, B)));
  }
}

TEST_F(CheckTest, ProvesMasksAndTests) {
  auto Splat = [&](uint8_t Byte) {
    ByteValue Value = {};
    std::fill_n(Value.begin(), 16, Byte);
    return D.constant(128, Value);
  };
  auto Masked = [&](unsigned Bytes, uint8_t Byte) {
    return D.moveMask(Bytes, D.binary(Op::And, A, Splat(Byte)));
  };
  for (unsigned Bytes : {1, 4, 8}) {
    EXPECT_EQ(Verdict::Equal,
              checkEquivalent(D, D.moveMask(Bytes, A), Masked(Bytes, 0x80)));
    EXPECT_EQ(Verdict::Different,
              checkEquivalent(D, D.moveMask(Bytes, A), Masked(Bytes, 0x7f)));
  }
  // One wrong byte is enough.
  ByteValue AllButOne = {};
  std::fill_n(AllButOne.begin(), 15, 0x80);
  const NodeId Partly = D.binary(Op::And, A, D.constant(128, AllButOne));
  EXPECT_EQ(Verdict::Different,
            checkEquivalent(D, D.moveMask(1, A), D.moveMask(1, Partly)));

  const NodeId Both = D.binary(Op::And, A, B);
  for (unsigned Bytes : {0, 4, 8}) {
    EXPECT_EQ(Verdict::Equal,
              checkEquivalent(D, D.test(Op::TestZero, Bytes, Both, Both),
                              D.test(Op::TestZero, Bytes, B, A)));
    // Not for the other flag.
    EXPECT_EQ(Verdict::Different,
              checkEquivalent(D, D.test(Op::TestCarry, Bytes, Both, Both),
                              D.test(Op::TestCarry, Bytes, A, B)));
  }
  EXPECT_EQ(Verdict::Different,
            checkEquivalent(D, D.test(Op::TestZero, 0, A, B),
                            D.test(Op::TestZero, 4, A, B)));
}

TEST_F(CheckTest, TellsRareComparisonsApart) {
  // These are false for nearly all inputs, but not equal.
  auto Equal = [&](NodeId L, NodeId R) {
    return D.arithmetic(Op::CompareEqual, 8, L, R);
  };
  SmallVector<NodeId> Old, New;
  for (unsigned I = 0; I != 12; ++I) {
    const NodeId X = D.input(100 + I, 128), Y = D.input(200 + I, 128);
    Old.push_back(D.binary(Op::Or, D.binary(Op::Xor, Equal(X, Y), Ones),
                           D.binary(Op::Xor, Equal(X, A), Ones)));
    New.push_back(
        D.binary(Op::Xor, D.binary(Op::And, Equal(X, Y), Equal(X, A)), Ones));
  }
  EXPECT_EQ(SmallVector<Verdict>(12, Verdict::Equal), checkBlocks(D, Old, New));
  std::swap(New[3], New[7]);
  EXPECT_NE(Verdict::Equal, checkBlocks(D, Old, New)[3]);
}

struct ProductTest : CheckTest {
  /// Repeats two 16-bit numbers.
  NodeId words(uint16_t Low, uint16_t High) {
    ByteValue Value = {};
    for (unsigned Byte = 0; Byte != 16; ++Byte)
      Value[Byte] = (Byte % 4 < 2 ? Low : High) >> Byte % 2 * 8;
    return D.constant(128, Value);
  }
  NodeId multiply(Op O, NodeId L, NodeId R) {
    return D.arithmetic(O, O == Op::MultiplyAddWords ? 4 : 2, L, R);
  }
  NodeId shift(Op O, unsigned Bytes, unsigned Amount, NodeId X) {
    return D.shift(O, Bytes, Amount, X);
  }
  NodeId add(unsigned Bytes, NodeId L, NodeId R) {
    return D.arithmetic(Op::Add, Bytes, L, R);
  }
};

TEST_F(ProductTest, ProvesShifts) {
  // PBLENDW of two shifts.
  auto Blend = [&](NodeId Low, NodeId High) {
    return D.binary(Op::Or, D.binary(Op::And, Low, words(0xffff, 0)),
                    D.binary(Op::And, High, words(0, 0xffff)));
  };
  EXPECT_EQ(Verdict::Equal,
            checkEquivalent(D,
                            multiply(Op::MultiplyLow, A, words(1 << 3, 1 << 8)),
                            Blend(shift(Op::ShiftLeft, 2, 3, A),
                                  shift(Op::ShiftLeft, 2, 8, A))));
  const NodeId Right =
      Blend(shift(Op::ShiftRight, 2, 10, A), shift(Op::ShiftRight, 2, 6, A));
  EXPECT_EQ(
      Verdict::Equal,
      checkEquivalent(D, multiply(Op::MultiplyHigh, words(1 << 6, 1 << 10), A),
                      Right));
  EXPECT_EQ(
      Verdict::Different,
      checkEquivalent(D, multiply(Op::MultiplyHigh, words(1 << 6, 1 << 9), A),
                      Right));
  EXPECT_EQ(
      Verdict::Different,
      checkEquivalent(D, multiply(Op::MultiplyLow, words(1 << 6, 1 << 10), A),
                      Right));
}

TEST_F(ProductTest, ProvesSums) {
  const NodeId Low = D.binary(Op::And, A, words(0xff, 0xff));
  const NodeId High = shift(Op::ShiftRight, 2, 8, A);
  // 0x0105 has three bits.
  EXPECT_EQ(Verdict::Equal,
            checkEquivalent(D,
                            multiply(Op::MultiplyLow, A, words(0x105, 0x105)),
                            add(2, add(2, A, shift(Op::ShiftLeft, 2, 2, A)),
                                shift(Op::ShiftLeft, 2, 8, A))));
  // The signed low half of every element.
  const NodeId Extended =
      shift(Op::ShiftRightSigned, 4, 16, shift(Op::ShiftLeft, 4, 16, A));
  EXPECT_EQ(Verdict::Equal,
            checkEquivalent(D, multiply(Op::MultiplyAddWords, A, words(1, 0)),
                            Extended));
  EXPECT_EQ(Verdict::Different,
            checkEquivalent(D, multiply(Op::MultiplyAddWords, A, words(1, 0)),
                            D.binary(Op::And, A, words(0xffff, 0))));
  // Bytes of the first operand have no sign.
  EXPECT_EQ(
      Verdict::Equal,
      checkEquivalent(D, multiply(Op::MultiplyAddBytes, A, words(0x101, 0x101)),
                      add(2, Low, High)));
  EXPECT_EQ(Verdict::Equal,
            checkEquivalent(
                D, multiply(Op::MultiplyAddBytes, A, words(0xff01, 0xff01)),
                D.arithmetic(Op::Subtract, 2, Low, High)));
  // 255 * 127 fits, twice that does not.
  const NodeId Factor = words(127, 127);
  EXPECT_EQ(Verdict::Equal,
            checkEquivalent(D, multiply(Op::MultiplyAddBytes, A, Factor),
                            multiply(Op::MultiplyLow, Low, Factor)));
  EXPECT_EQ(Verdict::Different,
            checkEquivalent(
                D, multiply(Op::MultiplyAddBytes, A, words(0x7f7f, 0x7f7f)),
                add(2, multiply(Op::MultiplyLow, Low, Factor),
                    multiply(Op::MultiplyLow, High, Factor))));
}

TEST_F(ProductTest, ComparesProductsOfVariables) {
  const NodeId Mask = D.binary(Op::And, D.binary(Op::Xor, A, Ones), B);
  const NodeId Same = D.binary(Op::AndN, A, B);
  for (Op O : {Op::MultiplyLow, Op::MultiplyHigh, Op::MultiplyAddWords,
               Op::MultiplyAddBytes}) {
    EXPECT_EQ(Verdict::Equal,
              checkEquivalent(D, multiply(O, Mask, C), multiply(O, Same, C)));
    const NodeId Swapped = multiply(O, C, Same);
    EXPECT_EQ(isCommutative(O) ? Verdict::Equal : Verdict::Different,
              checkEquivalent(D, multiply(O, Mask, C), Swapped));
    EXPECT_EQ(Verdict::Different,
              checkEquivalent(D, multiply(O, A, B), multiply(O, A, C)));
  }
  EXPECT_EQ(Verdict::Different,
            checkEquivalent(D, multiply(Op::MultiplyLow, A, B),
                            multiply(Op::MultiplyHigh, A, B)));
}

TEST_F(ProductTest, ProvesSignedShifts) {
  auto Blend = [&](NodeId Low, NodeId High) {
    return D.binary(Op::Or, D.binary(Op::And, Low, words(0xffff, 0)),
                    D.binary(Op::And, High, words(0, 0xffff)));
  };
  const NodeId Shifts = Blend(shift(Op::ShiftRightSigned, 2, 3, A),
                              shift(Op::ShiftRightSigned, 2, 14, A));
  const NodeId Factors = words(1 << 13, 1 << 2);
  EXPECT_EQ(
      Verdict::Equal,
      checkEquivalent(D, multiply(Op::MultiplyHighSigned, A, Factors), Shifts));
  EXPECT_EQ(Verdict::Different,
            checkEquivalent(D, multiply(Op::MultiplyHigh, A, Factors), Shifts));
  // As a signed number, this factor is negative.
  EXPECT_FALSE(productMovesBits(Op::MultiplyHighSigned, 0x8000));
  EXPECT_EQ(Verdict::Different,
            checkEquivalent(
                D, multiply(Op::MultiplyHighSigned, A, words(0x8000, 0x8000)),
                shift(Op::ShiftRightSigned, 2, 1, A)));
}

TEST_F(CheckTest, ProvesUnsignedOperations) {
  auto Make = [&](Op O, unsigned Bytes, NodeId L, NodeId R) {
    return D.arithmetic(O, Bytes, L, R);
  };
  for (unsigned Bytes : {1, 2, 4}) {
    const NodeId Min = Make(Op::MinUnsigned, Bytes, A, B);
    const NodeId Max = Make(Op::MaxUnsigned, Bytes, A, B);
    EXPECT_EQ(Verdict::Equal, checkEquivalent(D, Make(Op::Add, Bytes, Min, Max),
                                              Make(Op::Add, Bytes, A, B)));
    EXPECT_EQ(Verdict::Different, checkEquivalent(D, Min, Max));
    if (Bytes == 4)
      continue;
    EXPECT_EQ(Verdict::Equal,
              checkEquivalent(D,
                              Make(Op::Add, Bytes,
                                   Make(Op::SubtractSaturated, Bytes, A, B), B),
                              Max));
    EXPECT_EQ(Verdict::Equal,
              checkEquivalent(D, Make(Op::AddSaturated, Bytes, A, B),
                              Make(Op::Add, Bytes, A,
                                   Make(Op::MinUnsigned, Bytes, B,
                                        D.binary(Op::Xor, A, Ones)))));
    EXPECT_EQ(Verdict::Different,
              checkEquivalent(D, Make(Op::AddSaturated, Bytes, A, B),
                              Make(Op::Add, Bytes, A, B)));
  }
}

TEST_F(CheckTest, ProvesSignedMinimaAndAverages) {
  auto Make = [&](Op O, unsigned Bytes, NodeId L, NodeId R) {
    return D.arithmetic(O, Bytes, L, R);
  };
  for (unsigned Bytes : {1, 2, 4}) {
    const NodeId Min = Make(Op::MinSigned, Bytes, A, B);
    const NodeId Max = Make(Op::MaxSigned, Bytes, A, B);
    const NodeId IsGreater = Make(Op::CompareGreater, Bytes, A, B);
    auto Choose = [&](NodeId IfSet, NodeId IfClear) {
      return D.binary(Op::Or, D.binary(Op::And, IsGreater, IfSet),
                      D.binary(Op::AndN, IsGreater, IfClear));
    };
    EXPECT_EQ(Verdict::Equal, checkEquivalent(D, Min, Choose(B, A)));
    EXPECT_EQ(Verdict::Equal, checkEquivalent(D, Max, Choose(A, B)));
    EXPECT_EQ(Verdict::Different, checkEquivalent(D, Min, Max));
    EXPECT_EQ(Verdict::Different,
              checkEquivalent(D, Min, Make(Op::MinUnsigned, Bytes, A, B)));
  }
  const NodeId Average = Make(Op::Average, 2, A, B);
  auto AverageFrom = [&](Op Start, Op Combine) {
    return Make(Combine, 2, D.binary(Start, A, B),
                D.shift(Op::ShiftRight, 2, 1, D.binary(Op::Xor, A, B)));
  };
  EXPECT_EQ(Verdict::Equal,
            checkEquivalent(D, Average, AverageFrom(Op::Or, Op::Subtract)));
  // This one rounds down.
  EXPECT_EQ(Verdict::Different,
            checkEquivalent(D, Average, AverageFrom(Op::And, Op::Add)));
}

TEST_F(CheckTest, ProvesSignedSaturation) {
  auto Make = [&](Op O, unsigned Bytes, NodeId L, NodeId R) {
    return D.arithmetic(O, Bytes, L, R);
  };
  // With twice the size, sums are exact, and a pack limits them.
  auto Halves = [&](NodeId Value, bool IsHigh) {
    ByteMask Mask;
    Mask.fill(0);
    for (unsigned Byte = 0; Byte != 16; ++Byte)
      Mask[Byte] = Byte % 2 ? Byte / 2 + IsHigh * 8 : unsigned(ZeroByte);
    return D.shift(Op::ShiftRightSigned, 2, 8,
                   D.shuffle(128, Mask, Value, Value));
  };
  for (auto [Saturated, Exact] :
       {std::pair(Op::AddSaturatedSigned, Op::Add),
        {Op::SubtractSaturatedSigned, Op::Subtract}}) {
    const NodeId Low = Make(Exact, 2, Halves(A, false), Halves(B, false));
    const NodeId High = Make(Exact, 2, Halves(A, true), Halves(B, true));
    EXPECT_EQ(Verdict::Equal,
              checkEquivalent(D, Make(Saturated, 1, A, B),
                              Make(Op::PackSigned, 2, Low, High)));
    EXPECT_EQ(Verdict::Different,
              checkEquivalent(D, Make(Saturated, 1, A, B),
                              Make(Op::PackUnsigned, 2, Low, High)));
    EXPECT_EQ(Verdict::Different, checkEquivalent(D, Make(Saturated, 1, A, B),
                                                  Make(Exact, 1, A, B)));
  }
}

TEST_F(CheckTest, ProvesAbsoluteValues) {
  for (unsigned Bytes : {1, 2, 4}) {
    const NodeId Value = D.arithmetic(Op::Absolute, Bytes, A, A);
    const NodeId Negated = D.arithmetic(Op::Subtract, Bytes, Zero, A);
    EXPECT_EQ(Verdict::Equal,
              checkEquivalent(D, Value,
                              D.arithmetic(Op::MaxSigned, Bytes, A, Negated)));
    EXPECT_EQ(Verdict::Equal,
              checkEquivalent(D, Value,
                              D.arithmetic(Op::Absolute, Bytes, Negated, A)));
    EXPECT_EQ(Verdict::Different, checkEquivalent(D, Value, A));
  }
}

TEST_F(CheckTest, ProvesSumsOfDifferences) {
  auto Sum = [&](NodeId L, NodeId R) {
    return D.arithmetic(Op::SumOfDifferences, 8, L, R);
  };
  auto Byte = [&](NodeId Value, unsigned Shift) {
    return D.shift(Op::ShiftRight, 8, Shift, Value);
  };
  EXPECT_EQ(Verdict::Equal, checkEquivalent(D, Sum(A, B), Sum(B, A)));
  EXPECT_EQ(Verdict::Equal, checkEquivalent(D, Sum(A, A), Zero));
  // One or two bytes are exact.
  EXPECT_EQ(Verdict::Equal,
            checkEquivalent(D, Sum(Byte(A, 56), Zero), Byte(A, 56)));
  EXPECT_EQ(Verdict::Different,
            checkEquivalent(D, Sum(Byte(A, 48), Zero), Byte(A, 48)));
  // The order of the bytes does not matter.
  ByteMask Reversed = {};
  for (unsigned I = 0; I != 16; ++I)
    Reversed[I] = I / 8 * 8 + 7 - I % 8;
  EXPECT_EQ(Verdict::Equal,
            checkEquivalent(D, Sum(A, B),
                            Sum(D.shuffle(128, Reversed, A, A),
                                D.shuffle(128, Reversed, B, B))));
  EXPECT_NE(Verdict::Equal, checkEquivalent(D, Sum(A, B), Sum(A, Zero)));
}

TEST_F(CheckTest, ProvesProductsOfLargeElements) {
  auto Splat = [&](uint32_t Factor) {
    ByteValue Value = {};
    for (unsigned Byte = 0; Byte != 16; ++Byte)
      Value[Byte] = Factor >> Byte % 4 * 8;
    return D.constant(128, Value);
  };
  auto Product = [&](NodeId L, NodeId R) {
    return D.arithmetic(Op::MultiplyLow, 4, L, R);
  };
  EXPECT_EQ(Verdict::Equal, checkEquivalent(D, Product(A, Splat(1u << 20)),
                                            D.shift(Op::ShiftLeft, 4, 20, A)));
  EXPECT_EQ(Verdict::Equal,
            checkEquivalent(
                D, Product(A, Splat(0x10001)),
                D.arithmetic(Op::Add, 4, A, D.shift(Op::ShiftLeft, 4, 16, A))));
  EXPECT_EQ(Verdict::Equal, checkEquivalent(D, Product(A, B), Product(B, A)));
  EXPECT_NE(Verdict::Equal,
            checkEquivalent(D, Product(A, B),
                            D.arithmetic(Op::MultiplyLow, 2, A, B)));
}

TEST_F(CheckTest, ProvesPacks) {
  for (unsigned Bytes : {2, 4}) {
    const unsigned Half = Bytes / 2;
    auto Pack = [&](Op O, NodeId L, NodeId R) {
      return D.arithmetic(O, Bytes, L, R);
    };
    // The lower or upper halves of all elements.
    auto Halves = [&](bool IsUpper, NodeId L, NodeId R) {
      ByteMask Mask = {};
      for (unsigned Byte = 0; Byte != 16; ++Byte)
        Mask[Byte] = Byte / Half * Bytes % 16 + Byte % Half +
                     (IsUpper ? Half : 0) + (Byte < 8 ? 0 : FromRhs);
      return D.shuffle(128, Mask, L, R);
    };
    const NodeId Equal = D.arithmetic(Op::CompareEqual, Bytes, A, B);
    const NodeId Small = D.shift(Op::ShiftRight, Bytes, Bytes * 4, A);
    EXPECT_EQ(Verdict::Equal,
              checkEquivalent(D, Pack(Op::PackSigned, Equal, Zero),
                              Halves(false, Equal, Zero)));
    // All ones is -1, and not the largest number.
    EXPECT_EQ(Verdict::Equal,
              checkEquivalent(D, Pack(Op::PackUnsigned, Equal, Equal), Zero));
    EXPECT_EQ(Verdict::Equal,
              checkEquivalent(D, Pack(Op::PackUnsigned, Small, Small),
                              Halves(false, Small, Small)));
    EXPECT_EQ(Verdict::Different,
              checkEquivalent(D, Pack(Op::PackSigned, Small, Small),
                              Halves(false, Small, Small)));
    EXPECT_EQ(Verdict::Different,
              checkEquivalent(D, Pack(Op::PackSigned, A, B),
                              Pack(Op::PackUnsigned, A, B)));
    // The sign never changes.
    EXPECT_EQ(Verdict::Equal,
              checkEquivalent(D, D.moveMask(1, Pack(Op::PackSigned, A, B)),
                              D.moveMask(1, Bytes == 2
                                                ? Halves(true, A, B)
                                                : Pack(Op::PackSigned, A, B))));
  }
}

TEST_F(CheckTest, ProvesVariableShifts) {
  auto Splat = [&](unsigned Bytes, uint8_t Low) {
    ByteValue Value = {};
    for (unsigned Byte = 0; Byte != 16; Byte += Bytes)
      Value[Byte] = Low;
    return D.constant(128, Value);
  };
  for (unsigned Bytes : {4, 8})
    for (bool IsLeft : {false, true}) {
      const Op Variable =
          IsLeft ? Op::ShiftLeftVariable : Op::ShiftRightVariable;
      const Op Fixed = IsLeft ? Op::ShiftLeft : Op::ShiftRight;
      for (unsigned Amount : {0u, 5u, Bytes * 8 - 1, Bytes * 8, 200u})
        EXPECT_EQ(Verdict::Equal,
                  checkEquivalent(
                      D, D.arithmetic(Variable, Bytes, A, Splat(Bytes, Amount)),
                      D.shift(Fixed, Bytes, Amount, A)));
      // The instruction does not wrap the distance around.
      EXPECT_EQ(
          Verdict::Different,
          checkEquivalent(
              D, D.arithmetic(Variable, Bytes, A, B),
              D.arithmetic(Variable, Bytes, A,
                           D.binary(Op::And, B, Splat(Bytes, Bytes * 8 - 1)))));
    }
}

TEST_F(CheckTest, FindsCounterexamples) {
  auto Splat = [&](uint8_t Byte) {
    ByteValue Value = {};
    std::fill_n(Value.begin(), 16, Byte);
    return D.constant(128, Value);
  };
  auto Make = [&](Op O, unsigned Bytes, NodeId L, NodeId R) {
    return D.arithmetic(O, Bytes, L, R);
  };
  const NodeId Greater = Make(Op::CompareGreater, 1, A, Splat(17));
  const std::pair<NodeId, NodeId> Cases[] = {
      {Greater, Make(Op::CompareGreater, 1, A, Splat(18))},
      {D.moveMask(1, Greater), D.moveMask(1, D.binary(Op::And, Greater, B))},
      {D.test(Op::TestZero, 0, A, B), D.test(Op::TestZero, 4, A, B)},
      {Make(Op::Add, 8, A, B), Make(Op::Add, 4, A, B)},
      {Make(Op::MinUnsigned, 4, A, B), Make(Op::MinUnsigned, 2, A, B)},
      {Make(Op::ShiftLeftVariable, 8, A, B),
       Make(Op::ShiftLeftVariable, 4, A, B)},
      {D.blend(8, A, B, C), D.blend(4, A, B, C)},
  };
  for (auto [Old, New] : Cases) {
    llvm::DenseMap<uint32_t, ByteValue> Inputs;
    ASSERT_EQ(Verdict::Different,
              checkEquivalent(D, Old, New, 1 << 16, &Inputs));
    auto Input = [&](uint32_t Key, unsigned I) {
      uint64_t Word = 0;
      const ByteValue Value = Inputs.lookup(Key);
      for (unsigned Byte = 0; Byte != 8; ++Byte)
        Word |= uint64_t(Value[I * 8 + Byte]) << Byte * 8;
      return Word;
    };
    EXPECT_NE(evaluate(D, Old, 2, Input), evaluate(D, New, 2, Input))
        << "case " << Old;
  }
}

TEST_F(ProductTest, ProvesBlends) {
  const NodeId Mask = D.arithmetic(Op::CompareGreater, 1, Zero, C);
  const NodeId Logic =
      D.binary(Op::Or, D.binary(Op::And, Mask, A), D.binary(Op::AndN, Mask, B));
  EXPECT_EQ(Verdict::Equal, checkEquivalent(D, Logic, D.blend(1, B, A, C)));
  EXPECT_EQ(Verdict::Different, checkEquivalent(D, Logic, D.blend(1, A, B, C)));
  // Only the signs of bytes count, not those of larger elements.
  EXPECT_EQ(
      Verdict::Different,
      checkEquivalent(
          D, D.blend(1, B, A, C),
          D.blend(1, B, A, D.arithmetic(Op::CompareGreater, 2, Zero, C))));
}

/// Parses both formulas and compares them. Checks counterexamples.
Verdict compare(llvm::StringRef L, llvm::StringRef R,
                uint64_t MaxConflicts = DefaultMaxConflicts) {
  Dag D;
  const std::optional<NodeId> A = parse(D, L, 128), B = parse(D, R, 128);
  if (!A || !B) {
    ADD_FAILURE() << "cannot read " << L.str() << " or " << R.str();
    return Verdict::Unknown;
  }
  llvm::DenseMap<uint32_t, ByteValue> Example;
  const Verdict V =
      checkEquivalent(D, *A, *B, DefaultMaxNodes, &Example, MaxConflicts);
  if (V == Verdict::Different) {
    auto Input = [&](uint32_t Key, unsigned I) {
      uint64_t Word = 0;
      for (unsigned Byte = 0; Byte != 8; ++Byte)
        Word |= uint64_t(Example.lookup(Key)[I * 8 + Byte]) << Byte * 8;
      return Word;
    };
    EXPECT_NE(evaluate(D, *A, 2, Input), evaluate(D, *B, 2, Input))
        << L.str() << " and " << R.str();
  }
  return V;
}

TEST_F(CheckTest, SmallProofsInAnyOrder) {
  // The operands of the first comparison are not next to each other in the
  // other formula.
  EXPECT_EQ(Verdict::Equal,
            compare("lshrv64(0, shuffle32<0 z 1 z>(gt32(a, b)))", "a & 0"));
  EXPECT_EQ(Verdict::Different, compare("eq32(c, b) & eq32(a, ashr32(b, 31))",
                                        "eq32(umin32(a, c), ones)"));
  // The same number is shifted and the distance.
  EXPECT_EQ(Verdict::Equal, compare("lshrv32(a, a)", "lshrv32(a, a | a)"));
  EXPECT_EQ(Verdict::Equal, compare("lshrv64(a, a)", "0"));
  EXPECT_EQ(Verdict::Different, compare("shlv64(a, a)", "0"));
}

TEST_F(CheckTest, SumsAreProducts) {
  // Without a search.
  for (auto [L, R] :
       {std::pair("sub16(a, shl16(a, 5))", "mullo16(a, splat16(0xFFE1))"),
        std::pair("mullo16(a, add16(b, c))",
                  "add16(mullo16(c, a), mullo16(a, b))"),
        std::pair("mullo16(add16(a, b), sub16(a, b))",
                  "sub16(mullo16(a, a), mullo16(b, b))"),
        std::pair("mullo16(shl16(a, 3), b)", "shl16(mullo16(b, a), 3)"),
        std::pair("mullo16(a, splat32(0x00030002))",
                  "add16(shl16(a, 1), mullo16(a, splat32(0x00010000)))")})
    EXPECT_EQ(Verdict::Equal, compare(L, R, /*MaxConflicts=*/0)) << L;
  EXPECT_EQ(Verdict::Different,
            compare("sub16(a, shl16(a, 5))", "mullo16(a, splat16(0xFFE0))"));
  EXPECT_EQ(Verdict::Different,
            compare("add8(a, a)", "mullo16(a, splat16(0x0002))"));
}

TEST_F(CheckTest, SumsOfBytes) {
  // Bytes of a are added one by one, or in pairs.
  const char *Single =
      "add32(add32(a & splat32(0x000000FF), "
      "pshufb(a, splat128(0x8080800D808080098080800580808001))), "
      "add32(pshufb(a, splat128(0x8080800E8080800A8080800680808002)), "
      "add32(b, lshr32(a, 24))))";
  EXPECT_EQ(Verdict::Equal,
            compare(Single,
                    "add32(b, add32(maddubsw(a, splat32(0x00000101)), "
                    "lshr32(maddubsw(a, splat32(0x01010000)), 16)))",
                    /*MaxConflicts=*/0));
  EXPECT_EQ(Verdict::Equal, compare("maddubsw(a, splat16(0xFF01))",
                                    "sub16(a & splat16(0x00FF), lshr16(a, 8))",
                                    /*MaxConflicts=*/0));
  // These sums can be out of range, or negative in a part of an element.
  EXPECT_EQ(Verdict::Different,
            compare("maddubsw(a, splat8(0x7F))",
                    "add16(mullo16(a & splat16(0x00FF), splat16(0x007F)), "
                    "mullo16(lshr16(a, 8), splat16(0x007F)))"));
  EXPECT_EQ(Verdict::Different,
            compare("add32(b, maddubsw(a, splat32(0x000000FF)))",
                    "sub32(b, a & splat32(0x000000FF))"));
}

TEST_F(CheckTest, SharedValuesCanBeAnything) {
  EXPECT_EQ(
      Verdict::Equal,
      compare("add8(shuffle8<z 0 z 2 z 4 z 6 z 8 z 10 z 12 z 14>(add8(b, a)), "
              "add8(b, a))",
              "mullo16(add8(b, a), splat8(0x01))"));
}

TEST_F(CheckTest, ProductsOfHalves) {
  // The upper halves of the factors do not matter.
  EXPECT_EQ(Verdict::Equal,
            compare("muludq(a, b)",
                    "muludq(b, a & splat64(0x00000000FFFFFFFF))",
                    /*MaxConflicts=*/0));
  EXPECT_EQ(Verdict::Different, compare("muludq(a, b)", "muludq(a, c)"));
  EXPECT_EQ(Verdict::Different,
            compare("muludq(a, b)", "muludq(a, lshr64(b, 32))"));
  // Twice a number has one bit more, which another product can add.
  const char *Twice =
      "add64(muludq(shl64(b, 1), a), "
      "shl64(muludq(lshr64(b, 31) & splat64(0x0000000000000001), a), 32))";
  EXPECT_EQ(Verdict::Equal, compare(Twice, "shl64(muludq(a, b), 1)",
                                    /*MaxConflicts=*/0));
  EXPECT_EQ(Verdict::Different, compare(Twice, "muludq(a, shl64(b, 1))"));
  // The lower half of a product of whole elements.
  EXPECT_EQ(
      Verdict::Equal,
      compare("add64(muludq(a, b), add64(shl64(muludq(lshr64(a, 32), b), 32), "
              "shl64(muludq(a, lshr64(b, 32)), 32)))",
              "add64(shl64(add64(muludq(b, lshr64(a, 32)), "
              "muludq(lshr64(b, 32), a)), 32), muludq(b, a))",
              /*MaxConflicts=*/0));
  EXPECT_EQ(Verdict::Equal,
            compare("muludq(a, splat64(0x0000000000000009))",
                    "add64(shl64(a & splat64(0x00000000FFFFFFFF), 3), "
                    "a & splat64(0x00000000FFFFFFFF))"));
}

TEST_F(CheckTest, ProductsOfVariables) {
  EXPECT_EQ(Verdict::Different, compare("mullo16(a, b)", "mulhi16(a, b)"));
  EXPECT_EQ(Verdict::Different, compare("mulhi16(a, b)", "mulhis16(a, b)"));
  EXPECT_EQ(Verdict::Different,
            compare("mullo16(a, b)", "mullo16(a, b | splat16(0x8000))"));
  // Without the SAT solver, nobody knows what a product is.
  EXPECT_EQ(Verdict::Unknown,
            compare("mullo16(a, b)", "mulhi16(a, b)", /*MaxConflicts=*/0));
  // A limit is not an answer.
  EXPECT_EQ(Verdict::Unknown,
            compare("sub16(mulhi16(a, b), mulhis16(a, b))",
                    "add16(ashr16(a, 15) & b, ashr16(b, 15) & a)",
                    /*MaxConflicts=*/100));
}

} // namespace
