#include "superopt/Check.h"
#include "superopt/Optimize.h"
#include "llvm/ADT/DenseSet.h"
#include "gtest/gtest.h"

using namespace llvm;
using namespace superopt;

namespace {

struct FactsTest : testing::Test {
  Dag D;
  NodeId A = D.input(1, 128), B = D.input(2, 128);
  NodeId Zero = D.constant(Op::Zero, 128);

  NodeId splat(uint8_t Byte, unsigned Every = 1) {
    ByteValue Value;
    Value.fill(0);
    for (unsigned I = 0; I < 16; I += Every)
      Value[I] = Byte;
    return D.constant(128, Value);
  }
  BitFacts factsOf(NodeId Id) {
    auto Facts = bitFacts(D, {Id});
    return Facts.contains(Id) ? Facts.find(Id)->second : BitFacts();
  }
  NodeId compare(unsigned Bytes, NodeId L, NodeId R) {
    return D.arithmetic(Op::CompareGreater, Bytes, L, R);
  }
};

TEST_F(FactsTest, CombinesAndIntersects) {
  const BitFacts Words = factsOf(compare(2, A, B));
  const BitFacts Large = factsOf(compare(4, A, B));
  const BitFacts LowBytes = factsOf(D.binary(Op::And, A, splat(0xff, 2)));
  EXPECT_TRUE(Words.areSame(16, 16));
  EXPECT_FALSE(Words.areSame(0, 32));
  EXPECT_TRUE(Large.areSame(0, 32));
  EXPECT_TRUE(LowBytes.areZero(8, 8));
  EXPECT_FALSE(LowBytes.areZero(0, 8));

  // What is true for the larger elements is so for the small ones, too.
  EXPECT_EQ(Words, commonFacts(Words, Large));
  EXPECT_EQ(Large, combineFacts(Words, Large));
  EXPECT_TRUE(commonFacts(Words, LowBytes).areSame(8, 8));
  EXPECT_FALSE(commonFacts(Words, LowBytes).areZero(8, 8));
  EXPECT_FALSE(commonFacts(Words, LowBytes).areSame(0, 16));
  EXPECT_TRUE(commonFacts(Words, BitFacts()).isNothing());
  // All bits of an element are the same, and some are zero.
  EXPECT_TRUE(combineFacts(Words, LowBytes).areZero(0, 128));
}

TEST_F(FactsTest, ProofsUseThem) {
  const NodeId Shifted = D.shift(Op::ShiftRightSigned, 2, 15, A);
  const NodeId AsWords = compare(2, Zero, A);
  EXPECT_EQ(Verdict::Different, checkEquivalent(D, A, Shifted));
  D.assume(1, factsOf(compare(2, A, B)));
  EXPECT_EQ(Verdict::Equal, checkEquivalent(D, A, Shifted));
  EXPECT_EQ(Verdict::Equal, checkEquivalent(D, A, AsWords));
  // Nothing is known about larger elements, or the other value.
  EXPECT_EQ(Verdict::Different, checkEquivalent(D, A, compare(4, Zero, A)));
  EXPECT_EQ(Verdict::Different, checkEquivalent(D, B, compare(2, Zero, B)));
}

TEST_F(FactsTest, KnowsWhichComparesAreSigned) {
  const NodeId Large = D.binary(Op::Or, A, splat(0x80));
  const NodeId Small = D.binary(Op::And, B, splat(0x7f));
  EXPECT_TRUE(factsOf(compare(1, Large, Small)).areZero(0, 128));
  const BitFacts Unsigned =
      factsOf(D.arithmetic(Op::CompareGreaterUnsigned, 1, Large, Small));
  EXPECT_FALSE(Unsigned.areZero(0, 1));
  EXPECT_TRUE(Unsigned.areSame(0, 128));
}

TEST_F(FactsTest, ExpandsDefinitions) {
  const NodeId Sum = D.arithmetic(Op::Add, 1, A, B);
  const NodeId Other = D.input(3, 128);
  D.define(3, Sum);
  const NodeId Difference = D.arithmetic(Op::Subtract, 1, Other, B);
  EXPECT_EQ(Verdict::Different, checkEquivalent(D, Difference, A));
  EXPECT_EQ(Verdict::Equal,
            checkEquivalent(D, D.expandInputs({Difference}).front(), A));
  EXPECT_EQ(A, D.expandInputs({A}).front());
}

struct NarrowTest : FactsTest {
  SmallVector<std::pair<NodeId, NodeId>> Equalities;

  /// A quarter of a value as 32-bit numbers.
  NodeId quarter(NodeId Value, unsigned Index) {
    ByteMask Mask;
    Mask.fill(0);
    for (unsigned Byte = 0; Byte != 16; ++Byte)
      Mask[Byte] = Byte % 4 ? unsigned(ZeroByte) : Index * 4 + Byte / 4;
    return D.shuffle(128, Mask, Value, Value);
  }
  /// \p Calculate for each element with 32 bits, packed again.
  NodeId widened(function_ref<NodeId(NodeId, NodeId)> Calculate) {
    NodeId Parts[4];
    for (unsigned I = 0; I != 4; ++I)
      Parts[I] = Calculate(quarter(A, I), quarter(B, I));
    return D.arithmetic(Op::PackSigned, 2,
                        D.arithmetic(Op::PackSigned, 4, Parts[0], Parts[1]),
                        D.arithmetic(Op::PackSigned, 4, Parts[2], Parts[3]));
  }
  void narrow(NodeId Root) {
    OptimizeOptions Options{[](const Node &) { return true; }};
    DenseSet<NodeId> Tried;
    DenseSet<uint64_t> NotNarrower;
    narrowElements(D, {Root}, Options, Tried, NotNarrower, Equalities);
    // What is remembered does not change the result.
    SmallVector<std::pair<NodeId, NodeId>> Again;
    Tried.clear();
    narrowElements(D, {Root}, Options, Tried, NotNarrower, Again);
    EXPECT_EQ(Equalities, Again);
  }
};

TEST_F(NarrowTest, FindsSmallComparisons) {
  const NodeId Old =
      widened([&](NodeId L, NodeId R) { return compare(4, L, R); });
  narrow(Old);
  ASSERT_FALSE(Equalities.empty());
  for (auto [L, R] : Equalities)
    EXPECT_EQ(Verdict::Equal, checkEquivalent(D, L, R));
  const NodeId New = Equalities.front().second;
  EXPECT_EQ(Verdict::Equal, checkBlocks(D, {Old}, {New}).front());
}

TEST_F(NarrowTest, KeepsWhatNeedsLargeElements) {
  // The low bytes of products, packed with saturation, depend on all bits.
  narrow(widened([&](NodeId L, NodeId R) {
    return D.arithmetic(Op::Add, 4, D.arithmetic(Op::MultiplyLow, 2, L, R), L);
  }));
  EXPECT_TRUE(Equalities.empty());
}

TEST_F(NarrowTest, KeepsWhatMovesElements) {
  // Every element depends on the one next to it.
  narrow(widened([&](NodeId L, NodeId R) {
    return compare(4, L, D.shift(Op::ShiftRight, 8, 32, R));
  }));
  EXPECT_TRUE(Equalities.empty());
}

} // namespace
