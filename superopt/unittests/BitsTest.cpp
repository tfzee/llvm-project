// Constants, shifts and byte shuffles in whole blocks.

#include "superopt/Check.h"
#include "superopt/Optimize.h"
#include "superopt/Window.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/Sequence.h"
#include "gtest/gtest.h"
#include <random>

using namespace llvm;
using namespace superopt;

namespace {

struct BitsTest : testing::Test {
  Dag D;
  OptimizeOptions Options{[](const Node &) { return true; }};
  NodeId A = D.input(1, 128), B = D.input(2, 128);

  NodeId splat(uint8_t Byte) {
    ByteValue Value;
    Value.fill(Byte);
    return D.constant(128, Value);
  }
  NodeId andOp(NodeId L, NodeId R) { return D.binary(Op::And, L, R); }
  NodeId orOp(NodeId L, NodeId R) { return D.binary(Op::Or, L, R); }
  NodeId shl(NodeId V, unsigned Amount, unsigned Bytes = 2) {
    return D.shift(Op::ShiftLeft, Bytes, Amount, V);
  }
  NodeId lshr(NodeId V, unsigned Amount, unsigned Bytes = 2) {
    return D.shift(Op::ShiftRight, Bytes, Amount, V);
  }
  NodeId ashr(NodeId V, unsigned Amount, unsigned Bytes = 2) {
    return D.shift(Op::ShiftRightSigned, Bytes, Amount, V);
  }
  /// PSHUFB with the positions 0 to 15 from \p Position.
  NodeId pshufb(NodeId V, function_ref<uint8_t(unsigned)> Position) {
    ByteValue Value = {};
    for (unsigned I = 0; I != 16; ++I)
      Value[I] = Position(I);
    return D.shuffleBytes(V, D.constant(128, Value));
  }

  void expectBest(NodeId Root, NodeId Best) {
    auto New = optimize(D, {Root}, Options);
    ASSERT_TRUE(New);
    EXPECT_EQ(Best, New->front());
  }
};

TEST_F(BitsTest, CombinesConstants) {
  expectBest(andOp(andOp(A, splat(0x3c)), splat(0x0f)), andOp(A, splat(0x0c)));
  expectBest(D.binary(Op::Xor, D.binary(Op::Xor, A, splat(0x3c)), splat(0x0f)),
             D.binary(Op::Xor, A, splat(0x33)));
  // The two masks have no bit in common.
  expectBest(andOp(andOp(A, splat(0xf0)), splat(0x0f)),
             D.constant(Op::Zero, 128));
  expectBest(andOp(orOp(A, splat(0xf0)), splat(0x0f)), andOp(A, splat(0x0f)));
  expectBest(orOp(andOp(A, splat(0xf0)), splat(0x0f)), orOp(A, splat(0x0f)));
  expectBest(andOp(splat(0x3c), splat(0x0f)), splat(0x0c));
}

TEST_F(BitsTest, CombinesShifts) {
  expectBest(shl(shl(A, 3), 2), shl(A, 5));
  expectBest(lshr(lshr(A, 9), 9), D.constant(Op::Zero, 128));
  expectBest(ashr(ashr(A, 9), 9), ashr(A, 15));
  // The sign is all that is left.
  expectBest(lshr(ashr(A, 3), 15), lshr(A, 15));
  // Bytes and bits.
  expectBest(lshr(lshr(A, 8, 4), 3, 4), lshr(A, 11, 4));
  // Two shifts by the same amount.
  expectBest(orOp(shl(A, 3), shl(B, 3)), shl(orOp(A, B), 3));
  expectBest(D.binary(Op::AndN, ashr(A, 3), ashr(B, 3)),
             ashr(D.binary(Op::AndN, A, B), 3));
  EXPECT_FALSE(optimize(D, {orOp(shl(A, 3), shl(B, 4))}, Options));
  EXPECT_FALSE(optimize(D, {orOp(shl(A, 3), lshr(B, 3))}, Options));
}

TEST_F(BitsTest, DropsUselessMasks) {
  // The mask only clears bits that are shifted out.
  ByteValue HighBits = {};
  for (unsigned I = 0; I != 16; I += 2) {
    HighBits[I] = 0xf0;
    HighBits[I + 1] = 0xff;
  }
  expectBest(lshr(andOp(A, D.constant(128, HighBits)), 4), lshr(A, 4));
  // It is needed if one more bit is shifted in, but can wait for the shift.
  auto New =
      optimize(D, {lshr(andOp(A, D.constant(128, HighBits)), 3)}, Options);
  ASSERT_TRUE(New);
  EXPECT_EQ(3u, cost(D, *New).Ops);
  EXPECT_EQ(2u, cost(D, *New).Ready[0]);
}

TEST_F(BitsTest, SharesMasks) {
  // (a & 0xf0) >> 4 can use the mask that is there for the lower half.
  SmallVector<NodeId> Roots = {andOp(A, splat(0x0f)),
                               lshr(andOp(A, splat(0xf0)), 4)};
  ASSERT_EQ(5u, cost(D, Roots).Ops);
  auto New = optimize(D, Roots, Options);
  ASSERT_TRUE(New);
  EXPECT_EQ(4u, cost(D, *New).Ops);
  EXPECT_EQ(1u, cost(D, *New).Constants);
}

TEST_F(BitsTest, NeedsNoNewConstants) {
  // A mask would be faster than two shifts, but it has to be loaded.
  NodeId Root = lshr(shl(A, 4), 4);
  Options.Costs.Latency = [](const Node &N) {
    return N.Opcode == Op::Const ? 0u : 2u;
  };
  EXPECT_FALSE(optimize(D, {Root}, Options));
  ByteValue LowBits = {};
  for (unsigned I = 0; I != 16; ++I)
    LowBits[I] = I % 2 ? 0x0f : 0xff;
  // It is free if it is in a register already.
  NodeId Mask = D.constant(128, LowBits);
  Options.Costs.Available.insert(D[Mask]);
  auto New = optimize(D, {Root}, Options);
  ASSERT_TRUE(New);
  EXPECT_EQ(1u, cost(D, *New, Options.Costs).Ops);
  EXPECT_EQ(Verdict::Equal, checkEquivalent(D, andOp(A, Mask), New->front()));
}

TEST_F(BitsTest, CombinesByteShuffles) {
  auto Reverse = [](unsigned I) { return 15 - I; };
  expectBest(pshufb(pshufb(A, Reverse), Reverse), A);
  // Only one constant is left.
  auto New = optimize(
      D, {pshufb(pshufb(A, Reverse), [](unsigned I) { return I * 7 % 16; })},
      Options);
  ASSERT_TRUE(New);
  EXPECT_LE(cost(D, *New).Ops, 2u);
  EXPECT_LE(cost(D, *New).Constants, 1u);
  // A mask of whole bytes in front.
  ByteValue EvenBytes = {};
  for (unsigned I = 0; I != 16; I += 2)
    EvenBytes[I] = 0xff;
  // Without this, one fixed shuffle would do.
  Options.IsSupported = [](const Node &N) { return N.Opcode != Op::Shuffle; };
  New = optimize(D, {pshufb(andOp(A, D.constant(128, EvenBytes)), Reverse)},
                 Options);
  ASSERT_TRUE(New);
  EXPECT_EQ(pshufb(A, [](unsigned I) { return I % 2 ? 15 - I : 0x80; }),
            New->front());
}

TEST_F(BitsTest, UsesFixedShuffles) {
  ByteMask Mask = {};
  for (unsigned I = 0; I != 16; ++I)
    Mask[I] = I ^ 4;
  expectBest(pshufb(A, [](unsigned I) { return I ^ 4; }),
             D.shuffle(128, Mask, A, A));
}

TEST_F(BitsTest, LeavesUnknownPositionsAlone) {
  EXPECT_FALSE(optimize(D, {D.shuffleBytes(A, B)}, Options));
  EXPECT_FALSE(optimize(D, {D.shuffleBytes(splat(0x0f), B)}, Options));
}

TEST_F(BitsTest, MasksAndFlipsBitsThatAreAlwaysOne) {
  // In every byte of a: bit 0 is one, and the result needs it to be zero.
  BitFacts Facts;
  for (unsigned I = 0; I != 128; I += 8)
    Facts.Same[I] = BitFacts::One;
  D.assume(1, Facts);
  const NodeId Root =
      D.binary(Op::Or, D.binary(Op::Xor, A, splat(0x0d)), splat(0x42));
  optimize(D, {D.binary(Op::Xor, Root, B)},
           Options); // stops if a rule is wrong
}

struct LookupTest : BitsTest {
  NodeId table(function_ref<uint8_t(unsigned)> Entry) {
    ByteValue Value = {};
    for (unsigned I = 0; I != 16; ++I)
      Value[I] = Entry(I);
    return D.constant(128, Value);
  }
  static uint8_t entry(unsigned I) { return I * 37 + 11; }
  NodeId Table = table(entry);
  NodeId Lookup = D.shuffleBytes(Table, A);
};

TEST_F(LookupTest, ChangesTheTable) {
  expectBest(
      andOp(Lookup, splat(0x33)),
      D.shuffleBytes(table([](unsigned I) { return entry(I) & 0x33; }), A));
  // The shift alone moves bits from one byte to the next.
  expectBest(andOp(lshr(Lookup, 2), splat(0x33)),
             D.shuffleBytes(
                 table([](unsigned I) { return entry(I) >> 2 & 0x33; }), A));
  EXPECT_FALSE(optimize(D, {lshr(Lookup, 2)}, Options));
  // Two tables with the same positions.
  const NodeId Other = D.shuffleBytes(table([](unsigned I) { return I; }), A);
  expectBest(D.arithmetic(Op::Add, 1, Lookup, Other),
             D.shuffleBytes(table([](unsigned I) { return entry(I) + I; }), A));
  EXPECT_FALSE(optimize(
      D,
      {D.binary(Op::Xor, Lookup,
                D.shuffleBytes(table([](unsigned I) { return I; }), B))},
      Options));
}

TEST_F(LookupTest, ChangesThePositions) {
  expectBest(D.shuffleBytes(Table, D.binary(Op::Xor, A, splat(0x05))),
             D.shuffleBytes(table([](unsigned I) { return entry(I ^ 5); }), A));
  // Bits 4 to 6 do not matter.
  expectBest(D.shuffleBytes(Table, andOp(A, splat(0x8f))), Lookup);
  // Bit 7 does: without the mask, some results would be zero.
  EXPECT_FALSE(
      optimize(D, {D.shuffleBytes(Table, andOp(A, splat(0x0f)))}, Options));
  EXPECT_FALSE(optimize(
      D, {D.shuffleBytes(Table, D.binary(Op::Xor, A, splat(0x80)))}, Options));
  // The result is not zero where the table is not used.
  EXPECT_FALSE(optimize(D, {D.binary(Op::Xor, Lookup, splat(0x01))}, Options));
}

TEST_F(LookupTest, DropsUnusedParts) {
  // No entry has one of the low bits.
  const NodeId High =
      D.shuffleBytes(table([](unsigned I) { return entry(I) & 0xf0; }), A);
  expectBest(andOp(High, orOp(B, splat(0xf0))), High);
}

struct SumTest : BitsTest {
  NodeId C = D.input(3, 128), Zero = D.constant(Op::Zero, 128);

  NodeId sum(NodeId L, NodeId R, unsigned Bytes = 4) {
    return D.arithmetic(Op::Add, Bytes, L, R);
  }
  NodeId sub(NodeId L, NodeId R, unsigned Bytes = 4) {
    return D.arithmetic(Op::Subtract, Bytes, L, R);
  }
  /// A constant of 4-byte elements.
  NodeId splat32(uint32_t Value) {
    ByteValue Bytes = {};
    for (unsigned I = 0; I != 16; ++I)
      Bytes[I] = Value >> I % 4 * 8;
    return D.constant(128, Bytes);
  }
};

TEST_F(SumTest, CancelsTerms) {
  for (unsigned Bytes : {1, 2, 4, 8}) {
    expectBest(sub(sum(A, B, Bytes), A, Bytes), B);
    expectBest(sub(A, sub(A, B, Bytes), Bytes), B);
    expectBest(sub(sum(A, B, Bytes), sum(C, A, Bytes), Bytes),
               sub(B, C, Bytes));
    // Terms of another size do not cancel.
    EXPECT_FALSE(
        optimize(D, {sub(sum(A, B, Bytes), A, Bytes == 1 ? 2 : 1)}, Options));
  }
}

TEST_F(SumTest, AddsUpConstants) {
  // The carry goes into the next byte.
  expectBest(sum(sum(A, splat32(0xff)), splat32(1)), sum(A, splat32(0x100)));
  expectBest(sub(sum(A, splat32(5)), splat32(5)), A);
  expectBest(sub(splat32(7), sub(splat32(5), A)), sum(A, splat32(2)));
  // Two sums with a constant each.
  auto New =
      optimize(D, {sum(sum(A, splat32(3)), sub(B, splat32(1)))}, Options);
  ASSERT_TRUE(New);
  EXPECT_EQ(3u, cost(D, *New).Ops);
  EXPECT_EQ(1u, cost(D, *New).Constants);
  // Subtracting one constant is adding another one.
  New = optimize(D, {sum(A, splat32(3)), sub(B, splat32(-3u))}, Options);
  ASSERT_TRUE(New);
  EXPECT_EQ(1u, cost(D, *New).Constants);
}

TEST_F(SumTest, KnowsAdditionsWithoutCarry) {
  auto Low = [&](NodeId V) { return andOp(V, splat32(0xffff)); };
  auto High = [&](NodeId V) { return andOp(V, splat32(0xffff0000)); };
  // This is a blend.
  auto New = optimize(D, {sum(Low(A), High(B))}, Options);
  ASSERT_TRUE(New);
  EXPECT_EQ(1u, cost(D, *New).Ops);
  // Bits in common have a carry.
  New = optimize(D, {sum(Low(A), andOp(B, splat32(0xffff8000)))}, Options);
  ASSERT_TRUE(New); // one of the masks is a shuffle
  EXPECT_EQ(Op::Add, D[New->front()].Opcode);
}

TEST_F(SumTest, MovesShufflesAndShiftsBehindSums) {
  ByteMask Swap = {}, Rotate = {};
  for (unsigned I = 0; I != 16; ++I) {
    Swap[I] = I ^ 4;                     // elements of 4 bytes
    Rotate[I] = I / 4 * 4 + (I + 1) % 4; // bytes in elements
  }
  auto Shuffle = [&](const ByteMask &Mask, NodeId V) {
    return D.shuffle(128, Mask, V, V);
  };
  expectBest(sum(Shuffle(Swap, A), Shuffle(Swap, B)), Shuffle(Swap, sum(A, B)));
  expectBest(sub(Shuffle(Swap, A), Shuffle(Swap, B), 2),
             Shuffle(Swap, sub(A, B, 2)));
  EXPECT_FALSE(
      optimize(D, {sum(Shuffle(Swap, A), Shuffle(Swap, B), 8)}, Options));
  EXPECT_FALSE(
      optimize(D, {sum(Shuffle(Rotate, A), Shuffle(Rotate, B))}, Options));
  // Only to the left, and only in the same elements.
  expectBest(sum(shl(A, 3, 4), shl(B, 3, 4)), shl(sum(A, B), 3, 4));
  EXPECT_FALSE(optimize(D, {sum(lshr(A, 3, 4), lshr(B, 3, 4))}, Options));
  EXPECT_FALSE(optimize(D, {sum(shl(A, 3, 2), shl(B, 3, 2))}, Options));
}

TEST_F(SumTest, AddsSlowValuesLast) {
  Options.Costs.InputReady[1] = 20; // a
  NodeId Root = sub(sum(sum(A, B), C), D.input(4, 128));
  EXPECT_EQ(23u, cost(D, {Root}, Options.Costs).Ready[0]);
  auto New = optimize(D, {Root}, Options);
  ASSERT_TRUE(New);
  EXPECT_EQ(3u, cost(D, *New, Options.Costs).Ops);
  EXPECT_EQ(21u, cost(D, *New, Options.Costs).Ready[0]);
  // Also if it is subtracted.
  Root = sum(sub(B, A), C);
  New = optimize(D, {Root}, Options);
  ASSERT_TRUE(New);
  EXPECT_EQ(21u, cost(D, *New, Options.Costs).Ready[0]);
  // Something else needs a part of the sum.
  NodeId Part = sum(A, B);
  EXPECT_FALSE(optimize(D, {sum(Part, C), Part}, Options));
}

TEST_F(BitsTest, RandomBlocksStayEquivalentAndGetCheaper) {
  std::mt19937 Random(1);
  std::unique_ptr<WindowSolver> Solver = createBruteForceSolver();
  Options.Solvers = {Solver.get()};
  unsigned Improved = 0, Unproved = 0;
  for (unsigned Test = 0; Test != 400; ++Test) {
    const unsigned Width = Test % 2 ? 256 : 128;
    Dag D;
    SmallVector<NodeId> Values = {D.input(0, Width), D.input(1, Width)};
    auto Constant = [&] {
      ByteValue Value;
      const unsigned Kind = Random() % 4;
      const uint8_t Splat = Random();
      for (unsigned I = 0; I != MaxBytes; ++I)
        Value[I] = Kind == 0   ? Random() // any
                   : Kind == 1 ? Splat
                   : Kind == 2 ? -(Random() % 2)       // whole bytes
                               : 0x0f << Random() % 5; // often positions
      return D.constant(Width, Value);
    };
    const NodeId Constants[] = {Constant(), Constant(), Constant()};
    const unsigned ElementSize = Random() % 4; // most additions have the same
    auto Pick = [&] {
      return Values[Values.size() - 1 -
                    Random() % std::min<size_t>(Values.size(), 4)];
    };
    for (unsigned I = 0; I != 8; ++I) {
      const NodeId L = Pick();
      const NodeId K = Constants[Random() % 3];
      switch (Random() % 7) {
      case 0:
        Values.push_back(
            D.binary(Op(unsigned(Op::And) + Random() % 4), L, Pick()));
        break;
      case 1:
      case 2: {
        const Op O = Op(unsigned(Op::And) + Random() % 4);
        Values.push_back(Random() % 2 ? D.binary(O, L, K) : D.binary(O, K, L));
        break;
      }
      case 3:
        // Positions, or a table.
        Values.push_back(Random() % 2
                             ? D.shuffleBytes(L, K)
                             : D.shuffleBytes(Random() % 4 ? K : L, Pick()));
        break;
      case 5:
      case 6: {
        const NodeId R = Random() % 3 ? Pick() : K;
        const Op O = Random() % 2 ? Op::Add : Op::Subtract;
        const unsigned Bytes = 1u << ElementSize;
        Values.push_back(Random() % 4 ? D.arithmetic(O, Bytes, L, R)
                                      : D.arithmetic(O, Bytes, R, L));
        break;
      }
      case 4: {
        const Op O = Op(unsigned(Op::ShiftLeft) + Random() % 3);
        const unsigned Bytes =
            2u << Random() % (O == Op::ShiftRightSigned ? 2 : 3);
        Values.push_back(D.shift(O, Bytes, Random() % (Bytes * 8 + 2), L));
        break;
      }
      }
    }
    const SmallVector<NodeId> Roots = {Values.back(), Pick()};
    auto New = optimize(D, Roots, Options);
    if (!New)
      continue;
    ++Improved;
    const Cost Before = cost(D, Roots), After = cost(D, *New);
    EXPECT_TRUE(After < Before) << Test;
    EXPECT_LE(After.Constants, Before.Constants) << Test;
    for (Verdict V : checkBlocks(D, Roots, *New)) {
      EXPECT_NE(Verdict::Different, V) << Test;
      Unproved += V == Verdict::Unknown;
    }
    for (auto [Old, Now] : zip_equal(Roots, *New)) {
      // Independent of the proof.
      for (unsigned Sample = 0; Sample != 10; ++Sample) {
        uint64_t In[2][4];
        for (auto &Register : In)
          for (uint64_t &Word : Register)
            Word = uint64_t(Random()) << 32 | Random();
        auto Input = [&](uint32_t Key, unsigned I) { return In[Key][I]; };
        EXPECT_EQ(ArrayRef(evaluate(D, Old, 4, Input)).take_front(Width / 64),
                  ArrayRef(evaluate(D, Now, 4, Input)).take_front(Width / 64))
            << Test;
      }
    }
  }
  EXPECT_GT(Improved, 200u);
  EXPECT_LT(Unproved, 5u); // those would be dropped
}

} // namespace
