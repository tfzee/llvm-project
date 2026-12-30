#include "superopt/Optimize.h"
#include "superopt/Check.h"
#include "superopt/EGraph.h"
#include "superopt/Window.h"
#include "llvm/ADT/Sequence.h"
#include "gtest/gtest.h"
#include <random>

using namespace llvm;
using namespace superopt;

namespace {

bool anyOp(const Node &N) {
  return !hasThird(N.Opcode) || N.Opcode == Op::Blend;
}

struct OptimizeTest : testing::Test {
  Dag D;
  NodeId A = D.input(1, 256), B = D.input(2, 256), C = D.input(3, 256);
  NodeId Ones = D.constant(Op::Ones, 256);

  NodeId andOp(NodeId L, NodeId R) { return D.binary(Op::And, L, R); }
  NodeId orOp(NodeId L, NodeId R) { return D.binary(Op::Or, L, R); }
  NodeId xorOp(NodeId L, NodeId R) { return D.binary(Op::Xor, L, R); }
  NodeId andnOp(NodeId L, NodeId R) { return D.binary(Op::AndN, L, R); }
};

TEST_F(OptimizeTest, CommutedOperandsAreOneNode) {
  EGraph G;
  ClassId X = G.add({Op::Input, 256, 1, 0}), Y = G.add({Op::Input, 256, 2, 0});
  EXPECT_EQ(G.add({Op::And, 256, X, Y}), G.add({Op::And, 256, Y, X}));
  EXPECT_NE(G.add({Op::AndN, 256, X, Y}), G.add({Op::AndN, 256, Y, X}));
}

TEST_F(OptimizeTest, MergePropagatesToUsers) {
  EGraph G;
  ClassId X = G.add({Op::Input, 256, 1, 0}), Y = G.add({Op::Input, 256, 2, 0}),
          Z = G.add({Op::Input, 256, 3, 0});
  // Two levels up, and with an operand order that changes with the ids.
  ClassId L = G.add({Op::Xor, 256, G.add({Op::Or, 256, X, Z}), Z});
  ClassId R = G.add({Op::Xor, 256, G.add({Op::Or, 256, Y, Z}), Z});
  EXPECT_NE(G.find(L), G.find(R));
  G.merge(X, Y);
  G.rebuild();
  EXPECT_EQ(G.find(L), G.find(R));
}

TEST_F(OptimizeTest, UsesAndNot) {
  auto New = optimize(D, {andOp(xorOp(A, Ones), B)}, {anyOp});
  ASSERT_TRUE(New);
  EXPECT_EQ(andnOp(A, B), New->front());
}

TEST_F(OptimizeTest, CombinesSeveralRules) {
  // ((a & b) | (a & c)) & (b | c) is a & (b | c).
  NodeId Root = andOp(orOp(andOp(A, B), andOp(A, C)), orOp(B, C));
  auto New = optimize(D, {Root}, {anyOp});
  ASSERT_TRUE(New);
  EXPECT_EQ(2u, cost(D, *New).Ops);
  EXPECT_EQ(Verdict::Equal, checkEquivalent(D, Root, New->front()));
}

TEST_F(OptimizeTest, KeepsSharedValues) {
  // Factoring out a would save nothing: both products are needed anyway.
  NodeId AB = andOp(A, B), AC = andOp(A, C);
  EXPECT_FALSE(optimize(D, {AB, AC, orOp(AB, AC)}, {anyOp}));
}

TEST_F(OptimizeTest, LeavesOptimalCodeAlone) {
  EXPECT_FALSE(optimize(D, {orOp(andOp(A, B), andnOp(A, C))}, {anyOp}));
  EXPECT_FALSE(optimize(D, {A}, {anyOp}));
}

TEST_F(OptimizeTest, CostNeverGetsWorse) {
  CostModel Costs;
  Costs.InputReady[1] = 5; // a
  Costs.Latency = [](const Node &N) { return N.Opcode == Op::Xor ? 2u : 1u; };
  NodeId SlowFirst = xorOp(andOp(A, B), C), SlowLast = andOp(A, xorOp(B, C));
  EXPECT_EQ(8u, cost(D, {SlowFirst}, Costs).Ready[0]);
  EXPECT_EQ(6u, cost(D, {SlowLast}, Costs).Ready[0]);
  EXPECT_TRUE(cost(D, {SlowLast}, Costs) < cost(D, {SlowFirst}, Costs));
  // Fewer operations do not make up for a later result.
  Cost Small = cost(D, {andOp(A, B)}, Costs);
  Cost Fast = cost(D, {andOp(xorOp(B, C), B)}, Costs);
  EXPECT_FALSE(Small < Fast);
  EXPECT_FALSE(Fast < Small);
  EXPECT_TRUE((Cost{1, {3}} < Cost{2, {3}}));
}

TEST_F(OptimizeTest, CostDoesNotTradeRoots) {
  Cost X{2, {3, 5}}, Y{2, {4, 1}}, Z{2, {3, 4}};
  EXPECT_FALSE(X < Y);
  EXPECT_FALSE(Y < X);
  EXPECT_FALSE(X < X);
  EXPECT_TRUE(Z < X);
}

TEST_F(OptimizeTest, ReportsWhatItRejects) {
  SearchReport Report;
  OptimizeOptions Options{anyOp};
  Options.Report = &Report;
  const Cost Best{5, {3}, /*Constants=*/1};
  EXPECT_FALSE(Options.accepts({A}, {3, {4}, 1}, Best));
  EXPECT_FALSE(Options.accepts({A}, {4, {4}, 1}, Best));
  EXPECT_EQ(3u, Report.TooLate); // the best one counts
  EXPECT_FALSE(Options.accepts({A}, {2, {3}, 2}, Best));
  EXPECT_EQ(2u, Report.TooManyConstants);
  EXPECT_TRUE(Options.accepts({A}, {1, {3}, 1}, Best));
  EXPECT_EQ(SearchReport::None, Report.Invalid);
  // Spills count like operations, but only if there are more of them.
  for (unsigned Spills : {0, 1, 3, 4, 5}) {
    Options.CountSpills = [&](ArrayRef<NodeId>) { return Spills; };
    Cost Old = Best;
    EXPECT_EQ(Spills < 4, Options.accepts({A}, {1, {3}, 1}, Old)) << Spills;
    Old.Spills = 1;
    EXPECT_EQ(Spills < 5, Options.accepts({A}, {1, {3}, 1}, Old)) << Spills;
  }
  EXPECT_EQ(Report.TooManySpills, 1u);
  Options.CountSpills = nullptr;

  Options.IsValid = [](ArrayRef<NodeId>) { return false; };
  EXPECT_FALSE(Options.accepts({A}, {1, {3}, 1}, Best));
  EXPECT_EQ(1u, Report.Invalid);
  // Not shorter, so nothing is lost.
  Report = {};
  EXPECT_FALSE(Options.accepts({A}, {5, {4}, 2}, Best));
  EXPECT_EQ(SearchReport::None, Report.TooLate);
}

TEST_F(OptimizeTest, RandomBlocksStayEquivalentAndGetCheaper) {
  std::mt19937 Random(1);
  auto NoAndNot = [](const Node &N) { return N.Opcode != Op::AndN; };
  unsigned Improved = 0;
  for (unsigned Test = 0; Test != 400; ++Test) {
    bool AllowAndNot = Test % 2;
    Dag D;
    SmallVector<NodeId> Values;
    for (unsigned I = 0; I != 4; ++I)
      Values.push_back(D.input(I, 128));
    Values.push_back(D.constant(Op::Ones, 128));
    Values.push_back(D.constant(Op::Zero, 128));
    auto Pick = [&] { return Values[Random() % Values.size()]; };
    for (unsigned I = 0; I != 12; ++I) {
      Op O = Op(unsigned(Op::And) + Random() % (AllowAndNot ? 4 : 3));
      NodeId L = Pick(), R = Pick();
      Values.push_back(D.binary(O, L, R));
    }
    SmallVector<NodeId> Roots = {Values.back(), Pick(), Pick()};

    auto New = AllowAndNot ? optimize(D, Roots, {anyOp})
                           : optimize(D, Roots, {NoAndNot});
    if (!New)
      continue;
    ++Improved;
    EXPECT_TRUE(cost(D, *New) < cost(D, Roots)) << Test;
    for (unsigned I = 0; I != Roots.size(); ++I) {
      EXPECT_EQ(Verdict::Equal, checkEquivalent(D, Roots[I], (*New)[I]))
          << Test;
      if (!AllowAndNot) {
        for (NodeId Id : D.reachable((*New)[I]))
          EXPECT_TRUE(NoAndNot(D[Id])) << Test;
      }
    }
  }
  EXPECT_GT(Improved, 200u);
}

TEST_F(OptimizeTest, NodeLimitStopsGrowth) {
  EGraph G;
  std::mt19937 Random(1);
  SmallVector<ClassId> Values;
  for (unsigned I = 0; I != 8; ++I)
    Values.push_back(G.add({Op::Input, 256, I, 0}));
  for (unsigned I = 0; I != 300; ++I) {
    ClassId L = Values[Random() % Values.size()];
    ClassId R = Values[Random() % Values.size()];
    Op O = Op(unsigned(Op::And) + Random() % 4);
    Values.push_back(G.add({O, 256, L, R}));
  }
  saturate(G, 500);
  // One rule application may still add a few nodes at the limit.
  EXPECT_LE(G.numNodes(), 510u);
}

struct InsertTest : testing::Test {
  Dag D;
  OptimizeOptions Options{anyOp};
  NodeId Vector = D.input(100, 128);

  /// An element that is ready at cycle \p Ready.
  NodeId element(uint32_t Key, unsigned Ready) {
    Options.Costs.InputReady[Key] = Ready;
    return D.input(Key, 64);
  }
  NodeId insert(NodeId V, NodeId E, unsigned Bytes, unsigned Lane) {
    return D.insert(Op::InsertScalar, V, E, Bytes, Lane);
  }
  Cost costOf(ArrayRef<NodeId> Roots) { return cost(D, Roots, Options.Costs); }
};

TEST_F(InsertTest, InsertsTheSlowValueLast) {
  NodeId Slow = element(0, 10), Fast = element(1, 0);
  NodeId Root = insert(insert(Vector, Slow, 4, 0), Fast, 4, 1);
  EXPECT_EQ(12u, costOf({Root}).Ready[0]);
  auto New = optimize(D, {Root}, Options);
  ASSERT_TRUE(New);
  EXPECT_EQ(insert(insert(Vector, Fast, 4, 1), Slow, 4, 0), New->front());
  EXPECT_EQ(11u, costOf(*New).Ready[0]);
  // The good order stays as it is.
  EXPECT_FALSE(optimize(D, *New, Options));
}

TEST_F(InsertTest, SortsLongChains) {
  // Slowest first, and each one just too late for the best order to wait.
  NodeId Root = Vector;
  for (unsigned I = 0; I != 16; ++I)
    Root = insert(Root, element(I, 30 - I), 1, I);
  EXPECT_EQ(46u, costOf({Root}).Ready[0]);
  auto New = optimize(D, {Root}, Options);
  ASSERT_TRUE(New);
  EXPECT_EQ(16u, costOf(*New).Ops);
  EXPECT_EQ(31u, costOf(*New).Ready[0]);
  EXPECT_EQ(Verdict::Equal, checkEquivalent(D, Root, New->front()));
}

TEST_F(InsertTest, KeepsTheOrderOfOverlappingElements) {
  NodeId Slow = element(0, 10), Fast = element(1, 0);
  EXPECT_FALSE(
      optimize(D, {insert(insert(Vector, Slow, 4, 0), Fast, 2, 1)}, Options));
}

TEST_F(InsertTest, DropsOverwrittenElements) {
  NodeId Slow = element(0, 10), Fast = element(1, 0), Other = element(2, 0);
  NodeId Root =
      insert(insert(insert(Vector, Slow, 2, 1), Other, 4, 1), Fast, 4, 0);
  auto New = optimize(D, {Root}, Options);
  ASSERT_TRUE(New);
  EXPECT_EQ(2u, costOf(*New).Ops);
  EXPECT_EQ(Verdict::Equal, checkEquivalent(D, Root, New->front()));
}

TEST_F(InsertTest, KeepsSharedIntermediateValues) {
  // The other order would need a third insert.
  NodeId Slow = element(0, 10), Fast = element(1, 0);
  NodeId First = insert(Vector, Slow, 4, 0);
  EXPECT_FALSE(optimize(D, {First, insert(First, Fast, 4, 1)}, Options));
}

TEST_F(InsertTest, SkipsTheWayThroughAScalarRegister) {
  auto ExpectBest = [&](NodeId Root, NodeId Best) {
    auto New = optimize(D, {Root}, Options);
    ASSERT_TRUE(New);
    EXPECT_EQ(Best, New->front());
  };
  const NodeId Other = D.input(101, 128), Wide = D.input(102, 256);
  const NodeId Scalar = D.input(103, 32), Scalar64 = D.input(104, 64);
  ByteMask Mask = {};
  for (unsigned Byte = 0; Byte != 16; ++Byte)
    Mask[Byte] = Byte / 4 == 1 ? FromRhs + 8 + Byte % 4 : Byte;
  ExpectBest(insert(Vector, D.extract(4, 2, Other), 4, 1),
             D.shuffle(128, Mask, Vector, Other));
  // In the other direction, the vector is not needed.
  ExpectBest(D.extract(4, 3, insert(Vector, Scalar, 4, 3)), Scalar);
  ExpectBest(D.extract(8, 0, D.scalarToVector(Scalar64)), Scalar64);
  ExpectBest(D.extract(4, 3, insert(Vector, Scalar, 4, 2)),
             D.extract(4, 3, Vector));
  // An extract clears the upper bits, and has less than this insert reads.
  EXPECT_FALSE(
      optimize(D, {D.extract(2, 0, insert(Vector, Scalar, 2, 0))}, Options));
  // From the upper half of a wide register, one step is needed.
  ByteMask Upper = {}, Elements = {};
  for (unsigned Byte = 0; Byte != 16; ++Byte) {
    Upper[Byte] = 16 + Byte;
    Elements[Byte] = Byte ^ 4;
  }
  const NodeId Half = D.shuffle(128, Upper, Wide, Wide);
  auto New = optimize(
      D, {D.extract(4, 0, D.shuffle(128, Elements, Half, Half))}, Options);
  ASSERT_TRUE(New);
  EXPECT_EQ(2u, costOf(*New).Ops);
}

TEST_F(InsertTest, ReusesAVectorWithTheSameScalar) {
  const NodeId Scalar = D.input(103, 32);
  const NodeId Moved = D.scalarToVector(Scalar);
  ByteMask Repeat = {}, Blend = {};
  for (unsigned Byte = 0; Byte != 16; ++Byte) {
    Repeat[Byte] = Byte % 2;
    Blend[Byte] = Byte / 2 == 5 ? FromRhs + Byte : Byte;
  }
  const NodeId Repeated = D.shuffle(128, Repeat, Moved, Moved);
  // Reading a general purpose register again takes longer.
  Options.Costs.Latency = [](const Node &N) {
    return N.Opcode == Op::InsertScalar ? 5u : 1u;
  };
  // Two registers can only be blended, so the element has to be in its place.
  Options.IsSupported = [](const Node &N) {
    return N.Opcode != Op::Shuffle || N.Lhs == N.Rhs ||
           all_of(seq(16u), [&](unsigned I) { return N.Mask[I] % 32 == I; });
  };
  auto New = optimize(D, {insert(Vector, Scalar, 2, 5), Repeated}, Options);
  ASSERT_TRUE(New);
  EXPECT_EQ(D.shuffle(128, Blend, Vector, Repeated), New->front());
}

struct ShuffleTest : testing::Test {
  Dag D;
  OptimizeOptions Options{anyOp};
  NodeId A = D.input(0, 128), B = D.input(1, 128), C = D.input(2, 128);

  /// A shuffle of 32-bit elements: 0-3 from L, 4-7 from R, -1 is zero.
  NodeId shuffle(std::array<int, 4> Elements, NodeId L, NodeId R) {
    ByteMask Mask = {};
    for (unsigned Byte = 0; Byte != 16; ++Byte) {
      int E = Elements[Byte / 4];
      Mask[Byte] = E < 0 ? ZeroByte : E / 4 * FromRhs + E % 4 * 4 + Byte % 4;
    }
    return D.shuffle(128, Mask, L, R);
  }
  NodeId shuffle(std::array<int, 4> Elements, NodeId V) {
    return shuffle(Elements, V, V);
  }
  void expectBest(NodeId Root, NodeId Best) {
    auto New = optimize(D, {Root}, Options);
    ASSERT_TRUE(New);
    EXPECT_EQ(Best, New->front());
  }
};

TEST_F(ShuffleTest, ComposesShuffles) {
  expectBest(shuffle({1, 2, 3, 0}, shuffle({3, 2, 1, 0}, A)),
             shuffle({2, 1, 0, 3}, A));
  expectBest(shuffle({3, 2, 1, 0}, shuffle({3, 2, 1, 0}, A)), A);
  // Three operands in total, but two of them are the same.
  expectBest(shuffle({0, 1, 4, 5}, shuffle({0, 4, 1, 5}, A, B),
                     shuffle({2, 3, 0, 1}, A)),
             shuffle({0, 4, 2, 3}, A, B));
  expectBest(shuffle({0, 1, -1, -1}, shuffle({-1, -1, 0, 1}, A)),
             D.constant(Op::Zero, 128));
}

TEST_F(ShuffleTest, KeepsWhatNeedsThreeOperands) {
  EXPECT_FALSE(optimize(
      D, {shuffle({0, 1, 4, 5}, shuffle({0, 4, 1, 5}, A, B), C)}, Options));
}

TEST_F(ShuffleTest, KeepsSharedShuffles) {
  // Merging saves no instruction, but the second one no longer has to wait.
  NodeId First = shuffle({3, 2, 1, 0}, A);
  SmallVector<NodeId> Roots = {First, shuffle({0, 4, 1, 5}, First, B)};
  auto New = optimize(D, Roots, Options);
  ASSERT_TRUE(New);
  EXPECT_EQ(First, (*New)[0]);
  EXPECT_EQ(shuffle({3, 4, 2, 5}, A, B), (*New)[1]);
  EXPECT_EQ(2u, cost(D, *New).Ops);
}

TEST_F(ShuffleTest, UsesOnlySupportedShuffles) {
  // Nothing computes the merged shuffle, so the block stays as it is.
  NodeId Merged = shuffle({2, 1, 0, 3}, A);
  Options.IsSupported = [&](const Node &N) { return N.Mask != D[Merged].Mask; };
  EXPECT_FALSE(
      optimize(D, {shuffle({1, 2, 3, 0}, shuffle({3, 2, 1, 0}, A))}, Options));
}

TEST_F(ShuffleTest, KeepsOtherGainsIfTheSmallestVersionIsSlow) {
  // The first merged shuffle is slow, which must not prevent the second one.
  NodeId Slow = shuffle({2, 1, 0, 3}, A);
  Options.Costs.Latency = [&](const Node &N) {
    return N.Mask == D[Slow].Mask ? 5u : 1u;
  };
  NodeId First = shuffle({1, 2, 3, 0}, shuffle({3, 2, 1, 0}, A));
  EXPECT_FALSE(optimize(D, {First}, Options));
  NodeId Second = shuffle({3, 2, 1, 0}, shuffle({1, 2, 3, 0}, B));
  auto New = optimize(D, {First, Second}, Options);
  ASSERT_TRUE(New);
  EXPECT_EQ(First, (*New)[0]);
  EXPECT_EQ(shuffle({0, 3, 2, 1}, B), (*New)[1]);
}

TEST_F(ShuffleTest, IgnoresUnusedInserts) {
  NodeId Inserted = D.insert(Op::InsertScalar, A, D.input(3, 64), 4, 2);
  expectBest(shuffle({0, 1, 0, 1}, Inserted), shuffle({0, 1, 0, 1}, A));
  EXPECT_FALSE(optimize(D, {shuffle({2, 1, 0, 1}, Inserted)}, Options));
}

TEST_F(ShuffleTest, MergesWithLogic) {
  // Parts of two values.
  NodeId High = shuffle({1, 2, 3, -1}, A), Low = shuffle({-1, -1, -1, 0}, B);
  expectBest(D.binary(Op::Or, High, Low), shuffle({1, 2, 3, 4}, A, B));
  expectBest(D.binary(Op::Xor, High, Low), shuffle({1, 2, 3, 4}, A, B));
  expectBest(D.binary(Op::And, High, Low), D.constant(Op::Zero, 128));
  expectBest(D.binary(Op::AndN, Low, High), shuffle({1, 2, 3, -1}, A));
  // Overlapping parts.
  EXPECT_FALSE(optimize(D, {D.binary(Op::Or, High, shuffle({-1, -1, 1, 0}, B))},
                        Options));

  // The same shuffle twice.
  for (Op O : {Op::And, Op::Or, Op::Xor, Op::AndN}) {
    NodeId Root =
        D.binary(O, shuffle({3, 2, 1, 0}, A), shuffle({3, 2, 1, 0}, B));
    expectBest(Root, shuffle({3, 2, 1, 0}, D.binary(O, A, B)));
    Root =
        D.binary(O, shuffle({0, 4, 1, 5}, A, C), shuffle({0, 4, 1, 5}, B, C));
    auto New = optimize(D, {Root}, Options);
    ASSERT_TRUE(New);
    EXPECT_EQ(2u, cost(D, *New).Ops);
    EXPECT_EQ(Verdict::Equal, checkEquivalent(D, Root, New->front()));
  }
}

TEST_F(ShuffleTest, RandomBlocksStayEquivalentAndGetCheaper) {
  std::mt19937 Random(1);
  std::unique_ptr<WindowSolver> Solver = createBruteForceSolver();
  Options.Solvers = {Solver.get()};
  unsigned Improved = 0;
  for (unsigned Test = 0; Test != 300; ++Test) {
    Dag D;
    SmallVector<NodeId> Values[2]; // of 128 and 256 bits
    for (unsigned I = 0; I != 3; ++I)
      for (unsigned Wide : {0, 1})
        Values[Wide].push_back(D.input(2 * I + Wide, 128 << Wide));
    Values[0].push_back(D.constant(Op::Zero, 128));
    Values[1].push_back(D.constant(Op::Zero, 256));
    auto Pick = [&](unsigned Wide) {
      return Values[Wide][Random() % Values[Wide].size()];
    };
    for (unsigned I = 0; I != 10; ++I) {
      const unsigned Wide = Random() % 2;
      if (Random() % 3 == 0) {
        NodeId L = Pick(Wide), R = Pick(Wide);
        Values[Wide].push_back(
            D.binary(Op(unsigned(Op::And) + Random() % 4), L, R));
        continue;
      }
      NodeId Operands[] = {Pick(Random() % 2), Pick(Random() % 2)};
      const unsigned Size = 4u << Random() % 2;
      ByteMask Mask = {};
      for (unsigned First = 0; First != 16u << Wide; First += Size) {
        const unsigned From = Random() % 2;
        const unsigned Source =
            Random() % (D[Operands[From]].Width / 8 / Size) * Size;
        const bool IsZero = Random() % 5 == 0;
        for (unsigned Byte = 0; Byte != Size; ++Byte)
          Mask[First + Byte] =
              IsZero ? ZeroByte : From * FromRhs + Source + Byte;
      }
      Values[Wide].push_back(
          D.shuffle(128 << Wide, Mask, Operands[0], Operands[1]));
    }
    SmallVector<NodeId> Roots = {Values[0].back(), Values[1].back(), Pick(0),
                                 Pick(1)};
    auto New = optimize(D, Roots, Options);
    if (!New)
      continue;
    ++Improved;
    EXPECT_TRUE(cost(D, *New) < cost(D, Roots)) << Test;
    uint64_t In[6][4];
    for (auto &Register : In)
      for (uint64_t &Word : Register)
        Word = uint64_t(Random()) << 32 | Random();
    auto Input = [&](uint32_t Key, unsigned I) { return In[Key][I]; };
    for (auto [Old, Now] : zip_equal(Roots, *New)) {
      EXPECT_EQ(Verdict::Equal, checkEquivalent(D, Old, Now)) << Test;
      // Independent of the proof.
      const unsigned Words = D[Old].Width / 64;
      EXPECT_EQ(ArrayRef(evaluate(D, Old, 4, Input)).take_front(Words),
                ArrayRef(evaluate(D, Now, 4, Input)).take_front(Words))
          << Test;
    }
  }
  EXPECT_GT(Improved, 150u);
}

struct UnusedBitsTest : OptimizeTest {
  NodeId Zero = D.constant(Op::Zero, 256);

  NodeId splat(uint8_t Byte) {
    ByteValue Value;
    Value.fill(Byte);
    return D.constant(256, Value);
  }
  NodeId drop(NodeId Root) {
    SmallVector<std::pair<NodeId, NodeId>> Equalities;
    return dropUnusedBits(D, {Root}, {}, Equalities).front();
  }
};

TEST_F(UnusedBitsTest, KeepsOnlyWhatIsRead) {
  const NodeId SignOfA = D.moveMask(1, A);
  EXPECT_EQ(SignOfA, drop(D.moveMask(1, andOp(A, splat(0xf0)))));
  EXPECT_EQ(SignOfA, drop(D.moveMask(1, xorOp(A, splat(0x7f)))));
  EXPECT_EQ(SignOfA,
            drop(D.moveMask(1, D.arithmetic(Op::CompareGreater, 1, Zero, A))));
  EXPECT_EQ(D.constant(Op::Zero, 32),
            drop(D.moveMask(1, andOp(A, splat(0x7f)))));
  // Bits that a shift moves to where they are read.
  const NodeId Shifted = D.moveMask(1, D.shift(Op::ShiftLeft, 2, 3, A));
  EXPECT_EQ(Shifted, drop(Shifted));
  // Carries go up, not down.
  auto Sum = [&](NodeId L, uint8_t Mask) {
    return andOp(D.arithmetic(Op::Add, 1, L, B), splat(Mask));
  };
  EXPECT_EQ(Sum(A, 0x0f), drop(Sum(andOp(A, splat(0x0f)), 0x0f)));
  const NodeId High = Sum(andOp(A, splat(0xf0)), 0xf0);
  EXPECT_EQ(High, drop(High));
}

TEST_F(UnusedBitsTest, KnowsComparisons) {
  // All bits of an element are the same.
  const NodeId Equal = D.arithmetic(Op::CompareEqual, 2, A, B);
  EXPECT_EQ(Equal, drop(D.shift(Op::ShiftRightSigned, 2, 5, Equal)));
  EXPECT_EQ(Equal, drop(D.arithmetic(Op::CompareGreater, 2, Zero, Equal)));
  const NodeId Wider = D.arithmetic(Op::CompareGreater, 4, Zero, Equal);
  EXPECT_EQ(Wider, drop(Wider));
}

TEST_F(UnusedBitsTest, KnowsPacks) {
  auto Pack = [&](Op O, NodeId L, NodeId R) {
    return D.arithmetic(O, 2, L, R);
  };
  // Only the signs matter, and they stay the same.
  EXPECT_EQ(D.moveMask(1, Pack(Op::PackSigned, A, B)),
            drop(D.moveMask(1, Pack(Op::PackSigned, orOp(A, splat(0x7f)), B))));
  // That is not so for unsigned results.
  const NodeId Unsigned =
      D.moveMask(1, Pack(Op::PackUnsigned, orOp(A, splat(0x7f)), B));
  EXPECT_EQ(Unsigned, drop(Unsigned));
  // The limits depend on all bits.
  const NodeId Low =
      andOp(Pack(Op::PackSigned, andOp(A, splat(0x0f)), B), splat(0x01));
  EXPECT_EQ(Low, drop(Low));
}

TEST_F(UnusedBitsTest, KnowsSmallNumbers) {
  auto Small = [&](NodeId Value) {
    return D.shift(Op::ShiftRight, 2, 12, Value);
  };
  auto Mask = [&](NodeId Value, uint8_t High, uint8_t Low) {
    ByteValue Bytes;
    for (unsigned Byte = 0; Byte != MaxBytes; ++Byte)
      Bytes[Byte] = Byte % 2 ? High : Low;
    return andOp(Value, D.constant(256, Bytes));
  };
  // The sum and the product of two numbers below 16 fit into 5 and 8 bits.
  const NodeId Sum = D.arithmetic(Op::Add, 2, Small(A), Small(B));
  EXPECT_EQ(Sum, drop(Mask(Sum, 0, 0x1f)));
  EXPECT_NE(Sum, drop(Mask(Sum, 0, 0x0f)));
  const NodeId Product = D.arithmetic(Op::MultiplyLow, 2, Small(A), Small(B));
  EXPECT_EQ(Product, drop(Mask(Product, 0, 0xff)));
  EXPECT_NE(Product, drop(Mask(Product, 0, 0x7f)));
  const NodeId Minimum = D.arithmetic(Op::MinUnsigned, 2, A, Small(B));
  EXPECT_EQ(Minimum, drop(Mask(Minimum, 0, 0x0f)));
  const NodeId Maximum = D.arithmetic(Op::MaxUnsigned, 2, A, Small(B));
  EXPECT_NE(Maximum, drop(Mask(Maximum, 0, 0x0f)));
  // Numbers that are not negative are their own absolute value.
  EXPECT_EQ(Sum, drop(D.arithmetic(Op::Absolute, 2, Sum, Sum)));
}

TEST_F(UnusedBitsTest, KnowsSumsOfProductsThatMoveBits) {
  auto Words = [&](uint16_t Word) {
    ByteValue Value;
    for (unsigned Byte = 0; Byte != MaxBytes; ++Byte)
      Value[Byte] = Word >> Byte % 2 * 8;
    return D.constant(256, Value);
  };
  const NodeId Shifted = D.shift(Op::ShiftRight, 2, 4, A);
  auto Sum = [&](NodeId Value, uint16_t Factors, uint16_t Ones) {
    return orOp(D.arithmetic(Op::MultiplyAddBytes, 2, Value, Words(Factors)),
                Words(Ones));
  };
  // From simdutf: the two lowest bits end up where there are ones anyway.
  const NodeId Masked = andOp(Shifted, Words(0x0ffc));
  EXPECT_EQ(Sum(Shifted, 0x0140, 0xc0e0), drop(Sum(Masked, 0x0140, 0xc0e0)));
  // Here, one of them is read.
  const NodeId Needed = Sum(Masked, 0x0140, 0xc0a0);
  EXPECT_EQ(Needed, drop(Needed));
  // And here, they cause a carry.
  const NodeId Carry = Sum(Masked, 0x4040, 0xc0e0);
  EXPECT_EQ(Carry, drop(Carry));
  // Without the mask, the upper number would reach the bits of the lower one.
  const NodeId Overlap = Sum(andOp(A, Words(0x0fff)), 0x0140, 0x00c0);
  EXPECT_EQ(Overlap, drop(Overlap));
}

TEST_F(UnusedBitsTest, KeepsOneOfTwoReasons) {
  // Bits 4 to 6 are zero because of either mask. Without both they would not
  // be.
  const NodeId Root =
      andOp(andOp(A, splat(0x8f)), orOp(andOp(B, splat(0x8f)), Zero));
  const NodeId New = drop(Root);
  EXPECT_EQ(Verdict::Equal, checkEquivalent(D, Root, New));
  EXPECT_LT(cost(D, {New}).Ops, cost(D, {Root}).Ops);
}

TEST_F(UnusedBitsTest, RandomBlocksStayEquivalent) {
  std::mt19937 Random(1);
  unsigned Improved = 0;
  for (unsigned Test = 0; Test != 300; ++Test) {
    SmallVector<NodeId> Values = {A,
                                  B,
                                  C,
                                  splat(0x80),
                                  splat(0x0f),
                                  splat(0xf8),
                                  Zero,
                                  andOp(splat(0x01), splat(0x01)),
                                  D.shift(Op::ShiftLeft, 4, 20, splat(0x01)),
                                  D.shift(Op::ShiftRight, 4, 13, splat(0x80))};
    auto Pick = [&] { return Values[Random() % Values.size()]; };
    for (unsigned I = 0; I != 8; ++I) {
      const unsigned Bytes = 1 << Random() % 4;
      const unsigned Kind = Random() % 24;
      const NodeId L = Pick(), R = Pick();
      if (Kind < 4)
        Values.push_back(D.binary(Op(unsigned(Op::And) + Kind), L, R));
      else if (Kind == 4)
        Values.push_back(D.shift(Op(unsigned(Op::ShiftLeft) + Random() % 3),
                                 Random() % 2 ? 2 : 4, Random() % 16, L));
      else if (Kind == 13)
        Values.push_back(D.blend(Random() % 2 ? 1 : 4, L, R, Pick()));
      else if (Kind == 14)
        Values.push_back(D.arithmetic(Op::MultiplyHighSigned, 2, L, R));
      else if (Kind == 15)
        Values.push_back(
            D.arithmetic(Random() % 2 ? Op::MinUnsigned : Op::MaxUnsigned,
                         1 << Random() % 3, L, R));
      else if (Kind == 16)
        Values.push_back(D.arithmetic(Random() % 2 ? Op::AddSaturated
                                                   : Op::SubtractSaturated,
                                      1 << Random() % 2, L, R));
      else if (Kind == 17)
        Values.push_back(D.arithmetic(Random() % 2 ? Op::ShiftLeftVariable
                                                   : Op::ShiftRightVariable,
                                      Random() % 2 ? 4 : 8, L, R));
      else if (Kind == 18)
        Values.push_back(
            D.arithmetic(Random() % 2 ? Op::MinSigned : Op::MaxSigned,
                         1 << Random() % 3, L, R));
      else if (Kind == 19)
        Values.push_back(D.arithmetic(Op::Average, 1 << Random() % 2, L, R));
      else if (Kind == 20)
        Values.push_back(D.arithmetic(
            Random() % 2 ? Op::AddSaturatedSigned : Op::SubtractSaturatedSigned,
            1 << Random() % 2, L, R));
      else if (Kind == 21)
        Values.push_back(D.arithmetic(Op::Absolute, 1 << Random() % 3, L, L));
      else if (Kind == 22)
        Values.push_back(D.arithmetic(Op::SumOfDifferences, 8, L, R));
      else if (Kind == 23)
        Values.push_back(D.arithmetic(Op::MultiplyLow, 4, L, R));
      else if (Kind >= 9)
        Values.push_back(D.arithmetic(
            std::array{Op::MultiplyLow, Op::MultiplyHigh, Op::MultiplyAddWords,
                       Op::MultiplyAddBytes}[Kind - 9],
            Kind - 9 == 2 ? 4 : 2, L, R));
      else
        Values.push_back(
            D.arithmetic(Op(unsigned(Op::Add) + Kind - 5), Bytes, L, R));
    }
    const SmallVector<NodeId> Roots = {
        D.moveMask(Random() % 2 ? 1 : 4, Values.back()),
        D.test(Random() % 2 ? Op::TestZero : Op::TestCarry,
               Random() % 2 ? 0 : 4, Values.back(), Pick()),
        andOp(Pick(), splat(0x0f))};
    auto New = optimize(D, Roots, {anyOp});
    if (!New)
      continue;
    ++Improved;
    // Independent of the proof. Few different bytes, so that some are equal.
    for (unsigned Sample = 0; Sample != 20; ++Sample) {
      uint64_t In[4][4] = {};
      for (auto &Register : In)
        for (uint64_t &Word : Register)
          for (unsigned Byte = 0; Byte != 8; ++Byte)
            Word = Word << 8 | uint8_t(Random() % 4 * 0x55 + Random() % 2);
      auto Input = [&](uint32_t Key, unsigned I) { return In[Key][I]; };
      for (auto [Old, Now] : zip_equal(Roots, *New)) {
        auto L = evaluate(D, Old, 4, Input), R = evaluate(D, Now, 4, Input);
        for (unsigned I = 0; I != D[Old].Width; ++I)
          ASSERT_EQ(L[I / 64] >> I % 64 & 1, R[I / 64] >> I % 64 & 1)
              << Test << ", bit " << I;
      }
    }
  }
  EXPECT_GT(Improved, 150u);
}

struct ProductSearchTest : OptimizeTest {
  OptimizeOptions Options{anyOp};

  ProductSearchTest() {
    Options.Costs.Latency = [](const Node &N) {
      return isMultiply(N.Opcode) ? 3u : 1u;
    };
    Options.Costs.ConstantsBeforeLoop = true;
    Options.Costs.InLoop.emplace();
    Options.CanWait = {true};
  }

  /// Repeats two 16-bit numbers.
  NodeId words(uint16_t Low, uint16_t High) {
    ByteValue Value;
    for (unsigned Byte = 0; Byte != 32; ++Byte)
      Value[Byte] = (Byte % 4 < 2 ? Low : High) >> Byte % 2 * 8;
    return D.constant(256, Value);
  }
  /// PBLENDW with every other element from each value.
  NodeId blend(NodeId Low, NodeId High) {
    ByteMask Mask;
    for (unsigned Byte = 0; Byte != 32; ++Byte)
      Mask[Byte] = Byte + (Byte % 4 < 2 ? 0 : FromRhs);
    return D.shuffle(256, Mask, Low, High);
  }
  /// What LLVM makes of the two multiplications in a base64 encoder.
  NodeId splitIntoSixBits(NodeId X) {
    const NodeId High = andOp(X, words(0xfc00, 0x0fc0));
    const NodeId Low = andOp(X, words(0x03f0, 0x003f));
    return orOp(blend(D.shift(Op::ShiftRight, 2, 10, X),
                      D.shift(Op::ShiftRight, 2, 6, High)),
                blend(D.shift(Op::ShiftLeft, 2, 4, Low),
                      D.shift(Op::ShiftLeft, 2, 8, Low)));
  }
};

TEST_F(ProductSearchTest, FindsMultiplicationsBehindShifts) {
  const NodeId Root = splitIntoSixBits(A);
  EXPECT_EQ(9u, cost(D, {Root}, Options.Costs).Ops);
  auto New = optimize(D, {Root}, Options);
  ASSERT_TRUE(New);
  EXPECT_EQ(5u, cost(D, *New, Options.Costs).Ops);
  EXPECT_EQ(Verdict::Equal, checkEquivalent(D, Root, New->front()));
  unsigned Products = 0;
  for (NodeId Id : D.reachable(New->front()))
    Products += isMultiply(D[Id].Opcode);
  EXPECT_EQ(2u, Products);
}

TEST_F(ProductSearchTest, OnlyPaysWhereItCanAfford) {
  auto HasProducts = [&](const OptimizeOptions &Options) {
    const NodeId Root = splitIntoSixBits(A);
    auto New = optimize(D, {Root}, Options);
    return New && any_of(D.reachable(New->front()),
                         [&](NodeId Id) { return isMultiply(D[Id].Opcode); });
  };
  EXPECT_TRUE(HasProducts(Options));
  OptimizeOptions NoWaiting = Options;
  NoWaiting.CanWait = {false};
  EXPECT_FALSE(HasProducts(NoWaiting));
  OptimizeOptions NoLoop = Options;
  NoLoop.Costs.ConstantsBeforeLoop = false;
  EXPECT_FALSE(HasProducts(NoLoop));
}

TEST_F(ProductSearchTest, PrefersSingleShifts) {
  auto Best = [&](NodeId Root) {
    auto New = optimize(D, {Root}, Options);
    return New ? New->front() : Root;
  };
  EXPECT_EQ(D.shift(Op::ShiftLeft, 2, 3, A),
            Best(D.arithmetic(Op::MultiplyLow, 2, A, words(8, 8))));
  EXPECT_EQ(D.shift(Op::ShiftRight, 2, 13, A),
            Best(D.arithmetic(Op::MultiplyHigh, 2, A, words(8, 8))));
  EXPECT_EQ(A, Best(D.arithmetic(Op::MultiplyLow, 2, A, words(1, 1))));
  EXPECT_EQ(D.constant(Op::Zero, 256),
            Best(D.arithmetic(Op::MultiplyHigh, 2, A, words(1, 1))));
  // Other factors stay.
  const NodeId Product = D.arithmetic(Op::MultiplyLow, 2, A, words(8, 10));
  EXPECT_EQ(Product, Best(Product));
}

TEST_F(ProductSearchTest, TradesInOneDirectionOnly) {
  auto Make = [](unsigned Ops, unsigned Ready, unsigned Constants,
                 unsigned Time) {
    Cost C{Ops, {Ready}, Constants};
    C.Time = Time;
    return C;
  };
  const Cost Old = Make(8, 5, 2, 10);
  // Any latency is fine as long as iterations do not take longer.
  EXPECT_TRUE(Options.isCheaper(Make(7, 9, 2, 10), Old));
  EXPECT_FALSE(Options.isCheaper(Old, Make(7, 9, 2, 10)));
  EXPECT_FALSE(Options.isCheaper(Make(7, 5, 2, 11), Old));
  // Less time with as many operations, but not with more of them.
  EXPECT_TRUE(Options.isCheaper(Make(8, 6, 2, 9), Old));
  EXPECT_FALSE(Options.isCheaper(Make(8, 6, 3, 9), Old));
  EXPECT_FALSE(Options.isCheaper(Make(9, 5, 2, 9), Old));
  // If both are the same, nothing else can get worse.
  EXPECT_FALSE(Options.isCheaper(Make(8, 6, 1, 10), Old));
  EXPECT_TRUE(Options.isCheaper(Make(8, 4, 2, 10), Old));
  EXPECT_FALSE(Options.isCheaper(Make(7, 5, 4, 10), Old)); // two constants
  EXPECT_TRUE(Options.isCheaper(Make(6, 5, 4, 10), Old));
  Options.CanWait.clear();
  EXPECT_FALSE(Options.isCheaper(Make(6, 6, 2, 9), Old));
  EXPECT_TRUE(Options.isCheaper(Make(6, 5, 4, 10), Old));
  Options.Costs.ConstantsBeforeLoop = false;
  EXPECT_FALSE(Options.isCheaper(Make(6, 5, 3, 10), Old));
}

TEST_F(OptimizeTest, TimeIsThatOfTheBottleneck) {
  // Two kinds of units: one does everything else, two do logic.
  static constexpr unsigned Shift[] = {1, 6, 0}, Logic[] = {1, 0, 3};
  CostModel Costs;
  Costs.UnitsPerCycle = 6;
  Costs.Usage = [](const Node &N) -> ArrayRef<unsigned> {
    return isShift(N.Opcode) ? Shift : Logic;
  };
  Costs.OtherUsage = {0, 0, 0};
  auto X = [&](unsigned Amount) {
    return D.shift(Op::ShiftLeft, 4, Amount, A);
  };
  auto Time = [&](NodeId Root) { return cost(D, {Root}, Costs).Time; };
  const NodeId Deep = orOp(orOp(orOp(X(1), B), C), andOp(A, B));
  const NodeId Wide = orOp(orOp(X(1), X(2)), orOp(X(3), X(4)));
  // A block that runs once takes as long as its latency, or its shifts.
  EXPECT_EQ(4u * 6, Time(Deep));
  EXPECT_EQ(4u * 6, Time(Wide));
  // Iterations of a loop overlap as far as the buffer allows.
  Costs.InLoop.emplace();
  EXPECT_EQ(4u * 3, Time(Deep)); // logic
  EXPECT_EQ(4u * 6, Time(Wide)); // shifts
  Costs.InLoop->BufferSize = 8;
  EXPECT_EQ(4u * 6 * 5 / 8, Time(Deep));
  Costs.InLoop->BufferSize = 2; // less than an iteration
  EXPECT_EQ(4u * 6, Time(Deep));
  // What else runs in the loop needs units, too.
  Costs.InLoop->BufferSize = 0;
  Costs.OtherUsage = {0, 21, 0};
  EXPECT_EQ(27u, Time(Deep));
  Costs.OtherUsage = {50, 21, 0};
  EXPECT_EQ(55u, Time(Deep));
}

TEST_F(OptimizeTest, TimeCountsWhatTheNextIterationWaitsFor) {
  CostModel Costs;
  Costs.UnitsPerCycle = 2;
  Costs.InLoop.emplace();
  const uint32_t KeyA = D[A].Lhs, KeyB = D[B].Lhs;
  auto Time = [&](ArrayRef<NodeId> Roots) {
    return cost(D, Roots, Costs).Time;
  };
  const NodeId SlowA = andOp(xorOp(orOp(A, B), C), B);
  const NodeId FastA = andOp(A, xorOp(B, C));
  EXPECT_EQ(0u, Time({SlowA}));
  Costs.InLoop->Inputs = {KeyA};
  Costs.InLoop->Dependencies = {{0, 0, 0, true}};
  EXPECT_EQ(3u * 2, Time({SlowA}));
  EXPECT_EQ(1u * 2, Time({FastA}));
  EXPECT_EQ(0u, Time({xorOp(B, C)}));
  Costs.InLoop->Dependencies = {{0, 0, 4, true}}; // other code in between
  EXPECT_EQ(5u * 2, Time({FastA}));

  // Two values that swap places: 3 + 1 cycles in two iterations.
  Costs.InLoop->Inputs = {KeyA, KeyB};
  Costs.InLoop->Dependencies = {{0, 1, 0, true}, {1, 0, 0, true}};
  const NodeId ThreeFromA = xorOp(orOp(andOp(A, C), C), C);
  const NodeId OneFromB = xorOp(B, C);
  EXPECT_EQ(2u * 2, Time({ThreeFromA, OneFromB}));
  // All in the same iteration, except for one of the steps.
  Costs.InLoop->Dependencies[0].IsNextIteration = false;
  EXPECT_EQ(4u * 2, Time({ThreeFromA, OneFromB}));
}

TEST_F(ProductSearchTest, DropsConstantsEvenIfTheyAreFree) {
  // PSHUFB as a shift by one byte. Only replacing both saves the constant.
  ByteValue Positions;
  for (unsigned Byte = 0; Byte != 32; ++Byte)
    Positions[Byte] = Byte % 2 ? Byte % 16 - 1 : 0x80;
  const NodeId K = D.constant(256, Positions);
  auto New = optimize(D, {D.shuffleBytes(A, K), D.shuffleBytes(B, K)}, Options);
  ASSERT_TRUE(New);
  EXPECT_EQ(D.shift(Op::ShiftLeft, 2, 8, A), (*New)[0]);
  EXPECT_EQ(D.shift(Op::ShiftLeft, 2, 8, B), (*New)[1]);
}

TEST_F(ProductSearchTest, HandlesDeepBlocks) {
  // Every sum is used twice, so there are more paths than 64 bits can count.
  NodeId Sum = splitIntoSixBits(A);
  for (unsigned I = 0; I != 80; ++I)
    Sum = D.arithmetic(Op::Add, 2, D.shift(Op::ShiftLeft, 2, 3, Sum), Sum);
  auto New = optimize(D, {Sum}, Options);
  ASSERT_TRUE(New);
  EXPECT_EQ(165u, cost(D, *New, Options.Costs).Ops);
}

TEST_F(ProductSearchTest, IgnoresConstantsWithOtherFactors) {
  // The first constant has the factors for the elements that are not zero, but
  // the others are no powers of two.
  auto Repeat = [&](std::array<uint16_t, 4> Words) {
    ByteValue Value;
    for (unsigned Byte = 0; Byte != 32; ++Byte)
      Value[Byte] = Words[Byte / 2 % 4] >> Byte % 2 * 8;
    return D.constant(256, Value);
  };
  const NodeId Shifts =
      blend(D.shift(Op::ShiftLeft, 2, 3, A), D.shift(Op::ShiftLeft, 2, 4, A));
  const NodeId Roots[] = {xorOp(B, Repeat({8, 16, 10, 10})),
                          andOp(Shifts, Repeat({0xffff, 0xffff, 0, 0}))};
  Options.CanWait = {true, true};
  auto New = optimize(D, Roots, Options);
  ASSERT_TRUE(New);
  EXPECT_EQ(D.arithmetic(Op::MultiplyLow, 2, A, Repeat({8, 16, 0, 0})),
            (*New)[1]);
}

TEST_F(ProductSearchTest, UsesBlends) {
  const NodeId Zero = D.constant(Op::Zero, 256);
  const NodeId Equal = D.arithmetic(Op::CompareEqual, 4, A, B);
  auto New = optimize(D, {orOp(andOp(Equal, B), andnOp(Equal, C))}, Options);
  ASSERT_TRUE(New);
  EXPECT_EQ(D.blend(1, C, B, Equal), New->front());
  const NodeId Sign = D.arithmetic(Op::CompareGreater, 1, Zero, A);
  New = optimize(D, {andOp(Sign, B)}, Options);
  ASSERT_TRUE(New);
  EXPECT_EQ(D.blend(1, Zero, B, A), New->front());
  // Any other bit of the selector could be different.
  EXPECT_FALSE(optimize(D, {orOp(andOp(A, B), andnOp(A, C))}, Options));
}

} // namespace
