#include "superopt/Check.h"
#include "superopt/Window.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/Sequence.h"
#include "gtest/gtest.h"
#include <random>

using namespace llvm;
using namespace superopt;

namespace {

constexpr uint64_t Steps = 10000000;

/// A shuffle of elements. Those from the second operand are counted from the
/// end of a register as wide as the result, and -1 is zero.
Node shuffleNode(unsigned Width, ArrayRef<int> Elements) {
  Node N{Op::Shuffle, static_cast<uint16_t>(Width), 0, 1};
  const unsigned Size = Width / 8 / Elements.size();
  for (unsigned Byte = 0; Byte != Width / 8; ++Byte) {
    const int From = Elements[Byte / Size];
    const unsigned Source = From * Size + Byte % Size;
    N.Mask[Byte] = From < 0             ? ZeroByte
                   : Source < Width / 8 ? Source
                                        : Source - Width / 8 + FromRhs;
  }
  normalizeShuffle(N);
  N.Lhs = N.Rhs = 0;
  return N;
}

/// A few instructions, so that the tests can try all sequences. For registers
/// of 512 bits, all elements are twice as large.
std::vector<ShuffleInstruction> instructions(unsigned Largest = 256) {
  const unsigned Half = Largest / 2;
  std::vector<ShuffleInstruction> Result = {
      {shuffleNode(Half, {0, 4, 1, 5}), 1},    // PUNPCKLDQ
      {shuffleNode(Half, {2, 3, 6, 7}), 1},    // PUNPCKHQDQ
      {shuffleNode(Half, {1, 2, 3, 4}), 1},    // PALIGNR
      {shuffleNode(Half, {0, 1, 2, 7}), 1},    // PBLENDW
      {shuffleNode(Half, {2, 3, 0, 1}), 1},    // PSHUFD
      {shuffleNode(Half, {1, 2, 3, -1}), 1},   // PSRLDQ
      {shuffleNode(Largest, {0, 4, 2, 6}), 1}, // VPUNPCKLQDQ
      {shuffleNode(Largest, {0, 1, 4, 5}), 3}, // VINSERTI128
      {shuffleNode(Largest, {1, 0, 3, 2}), 1}, // VPSHUFD
      {shuffleNode(Largest, {2, 3, 0, 1}), 3}, // VPERMQ
  };
  // The same operand twice.
  for (unsigned I = 0, End = Result.size(); I != End; ++I) {
    ShuffleInstruction Same = Result[I];
    for (uint8_t &From : Same.N.Mask)
      if (From != ZeroByte)
        From %= FromRhs;
    const auto Bytes = ArrayRef(Same.N.Mask).take_front(Same.N.Width / 8);
    if (Same.N.Mask != Result[I].N.Mask &&
        !equal(Bytes, seq<unsigned>(0, Bytes.size())))
      Result.push_back(Same);
  }
  return Result;
}

struct ShuffleSolverTest : testing::Test {
  std::vector<ShuffleInstruction> Instructions = instructions();

  static unsigned latency(ArrayRef<ShuffleInstruction> Instructions,
                          const Node &N) {
    for (const ShuffleInstruction &I : Instructions)
      if (I.N.Opcode == N.Opcode && I.N.Width == N.Width && I.N.Mask == N.Mask)
        return I.Latency;
    return 1;
  }
  CostModel costs() const {
    CostModel Costs;
    Costs.Latency = [Known = Instructions](const Node &N) {
      return latency(Known, N);
    };
    return Costs;
  }
  static void finish(Window &W, ArrayRef<NodeId> Outputs) {
    W.Outputs.assign(Outputs.begin(), Outputs.end());
    W.Current = cost(W.D, W.Outputs, W.Costs);
  }
  static void expectEqual(const Window &W, ArrayRef<NodeId> Candidate) {
    ASSERT_EQ(W.Outputs.size(), Candidate.size());
    for (auto [Old, New] : zip_equal(W.Outputs, Candidate)) {
      EXPECT_EQ(W.D[Old].Width, W.D[New].Width);
      EXPECT_EQ(Verdict::Equal, checkEquivalent(W.D, Old, New));
    }
  }
  OptimizeOptions options(WindowSolver &S) const {
    OptimizeOptions O;
    O.IsSupported = [Known = Instructions](const Node &N) {
      if (N.Opcode != Op::Shuffle)
        return N.Opcode != Op::PermuteTwo && N.Opcode != Op::PermuteElements;
      return isLowHalf(N) || any_of(Known, [&](const ShuffleInstruction &I) {
               return I.N.Width == N.Width && I.N.Mask == N.Mask;
             });
    };
    O.Costs = costs();
    O.Solvers = {&S};
    return O;
  }
};

/// What a register holds: byte B of input I is 1 + 64 * I + B, zero is 0, and
/// bytes that it does not have are negative.
struct Value {
  std::array<int, MaxBytes> Bytes;
  unsigned Ready;
};

/// Calls \p Visit for every sequence of up to \p Length instructions that
/// computes \p Targets, without any pruning.
void forEachSequence(SmallVectorImpl<Value> &Values,
                     ArrayRef<ArrayRef<int>> Targets,
                     ArrayRef<ShuffleInstruction> Instructions, unsigned Length,
                     function_ref<void(ArrayRef<unsigned>)> Visit) {
  SmallVector<unsigned> Times;
  for (ArrayRef<int> Target : Targets) {
    unsigned Time = ~0u;
    for (const Value &V : Values)
      if (Target == ArrayRef(V.Bytes).take_front(Target.size()))
        Time = std::min(Time, V.Ready);
    Times.push_back(Time);
  }
  if (!is_contained(Times, ~0u))
    return Visit(Times);
  if (Length == 0)
    return;
  auto Try = [&](const Value &V) {
    Values.push_back(V);
    forEachSequence(Values, Targets, Instructions, Length - 1, Visit);
    Values.pop_back();
  };
  Try({{}, 1}); // zero
  for (unsigned L = 0, End = Values.size(); L != End; ++L) {
    for (unsigned R = 0; R != End; ++R) {
      for (const ShuffleInstruction &I : Instructions) {
        Value New{{}, std::max(Values[L].Ready, Values[R].Ready) + I.Latency};
        New.Bytes.fill(-1);
        bool IsPossible = true;
        for (unsigned Byte = 0; Byte != I.N.Width / 8u; ++Byte) {
          const unsigned From = I.N.Mask[Byte];
          New.Bytes[Byte] =
              From == ZeroByte
                  ? 0
                  : Values[From < FromRhs ? L : R].Bytes[From % FromRhs];
          IsPossible &= New.Bytes[Byte] >= 0;
        }
        if (IsPossible)
          Try(New);
      }
    }
  }
}

struct ShuffleSizesTest : ShuffleSolverTest,
                          testing::WithParamInterface<unsigned> {};

TEST_P(ShuffleSizesTest, NeverMissesABetterSequence) {
  const unsigned Largest = GetParam();
  Instructions = instructions(Largest);
  auto Solver = createShuffleSolver(Instructions, Largest);
  std::mt19937 Random(1);
  unsigned Shorter = 0, Faster = 0, Tested = 0;
  for (unsigned Test = 0; Test != 150; ++Test) {
    Window W;
    W.Costs = costs();
    W.NumInputs = 2 + Random() % 2;
    SmallVector<NodeId> Ids;
    SmallVector<Value, 0> Inputs;
    for (unsigned I = 0; I != W.NumInputs; ++I) {
      const unsigned Width = Random() % 2 ? Largest / 2 : Largest;
      Ids.push_back(W.D.input(I, Width));
      Value V{{}, unsigned(Random() % 4)};
      for (unsigned Byte = 0; Byte != MaxBytes; ++Byte)
        V.Bytes[Byte] = Byte < Width / 8 ? 1 + 64 * I + Byte : -1;
      W.Costs.InputReady[I] = V.Ready;
      Inputs.push_back(V);
    }
    const unsigned Length = 2 + Random() % 2;
    while (Ids.size() != W.NumInputs + Length) {
      const Node &N = Instructions[Random() % Instructions.size()].N;
      const NodeId L = Ids[Random() % Ids.size()],
                   R = Ids[Random() % Ids.size()];
      if (all_of(seq(N.Width / 8), [&](unsigned Byte) {
            const unsigned From = N.Mask[Byte];
            return From == ZeroByte ||
                   From % FromRhs * 8 < W.D[From < FromRhs ? L : R].Width;
          }))
        Ids.push_back(W.D.shuffle(N.Width, N.Mask, L, R));
    }
    const SmallVector<NodeId> Outputs(
        ArrayRef<NodeId>(Ids).take_back(1 + Random() % 2));
    finish(W, Outputs);
    if (!Solver->check(W).empty() || W.Current.Ops < 2)
      continue;
    ++Tested;

    SmallVector<SmallVector<int>> Wanted;
    for (NodeId Output : W.Outputs) {
      // The bytes of one input after the other.
      SmallVector<int> Bytes(W.D[Output].Width / 8);
      for (unsigned I = 0; I != W.NumInputs; ++I) {
        const auto Words = evaluate(
            W.D, Output, MaxBytes / 8, [&](uint32_t Key, unsigned Word) {
              return Key == I ? 0x0807060504030201 + Word * 0x0808080808080808
                              : 0;
            });
        for (unsigned Byte = 0; Byte != Bytes.size(); ++Byte)
          if (const int B = Words[Byte / 8] >> Byte % 8 * 8 & 0xff)
            Bytes[Byte] = 64 * I + B;
      }
      Wanted.push_back(std::move(Bytes));
    }
    const SmallVector<ArrayRef<int>> Targets(Wanted.begin(), Wanted.end());

    const SolveResult R = Solver->solve(W, Steps);
    ASSERT_NE(SolveStatus::OutOfBudget, R.Status);
    SmallVector<Cost> Costs = {W.Current};
    for (ArrayRef<NodeId> Candidate : R.Candidates) {
      expectEqual(W, Candidate);
      Costs.push_back(cost(W.D, Candidate, W.Costs));
    }
    const unsigned Found = min_element(Costs, [](const Cost &A, const Cost &B) {
                             return A.Ops < B.Ops;
                           })->Ops;
    Shorter += Found < W.Current.Ops;
    if (Found == 0)
      continue;
    // Nothing is shorter than what it found.
    SmallVector<Value, 0> Values = Inputs;
    bool Missed = false;
    forEachSequence(Values, Targets, Instructions, Found - 1,
                    [&](ArrayRef<unsigned>) { Missed = true; });
    EXPECT_FALSE(Missed) << Test;
    if (Found != W.Current.Ops)
      continue;
    // Nor faster with as many instructions.
    Faster += R.Status == SolveStatus::Improved;
    forEachSequence(Values, Targets, Instructions, Found,
                    [&](ArrayRef<unsigned> Times) {
                      Missed |= none_of(Costs, [&](const Cost &C) {
                        return noneLater(C.Ready, Times);
                      });
                    });
    EXPECT_FALSE(Missed) << Test;
  }
  EXPECT_GT(Tested, 80u);
  EXPECT_GT(Shorter, 10u);
  EXPECT_GT(Faster, 2u);
}

INSTANTIATE_TEST_SUITE_P(Sizes, ShuffleSizesTest, testing::Values(256, 512));

TEST_F(ShuffleSolverTest, UsesNewPositionsOnlyIfTheyPayOff) {
  // Reverses the 16-bit elements in each half. Any order takes one PSHUFB.
  const Node Low = shuffleNode(128, {3, 2, 1, 0, 4, 5, 6, 7});
  const Node High = shuffleNode(128, {0, 1, 2, 3, 7, 6, 5, 4});
  Instructions = {{Low, 1}, {High, 1}, {{Op::ShuffleBytes, 128, 0, 0}, 1}};
  auto Solver = createShuffleSolver(Instructions);
  for (bool InLoop : {false, true}) {
    Dag D;
    const NodeId A = D.input(0, 128);
    const NodeId L = D.shuffle(128, Low.Mask, A, A);
    const NodeId Root = D.shuffle(128, High.Mask, L, L);
    OptimizeOptions O = options(*Solver);
    O.Costs.ConstantsBeforeLoop = InLoop;
    const auto New = optimize(D, {Root}, O);
    ASSERT_EQ(InLoop, New.has_value());
    if (New) {
      EXPECT_EQ(Op::ShuffleBytes, D[New->front()].Opcode);
      EXPECT_EQ(Verdict::Equal, checkEquivalent(D, Root, New->front()));
    }
  }
}

TEST_F(ShuffleSolverTest, SeesThroughOperationsThatMoveBytes) {
  // (a & mask) | (b & ~mask) is a blend.
  auto Solver = createShuffleSolver(Instructions);
  Dag D;
  const NodeId A = D.input(0, 128), B = D.input(1, 128);
  ByteValue Value = {};
  std::fill_n(Value.begin(), 12, 0xff);
  const NodeId Mask = D.constant(128, Value);
  Window W;
  W.NumInputs = 2;
  W.Costs = costs();
  W.D = D;
  W.Costs.Available.insert(D[Mask]);
  const NodeId Blend = W.D.binary(Op::Or, W.D.binary(Op::And, A, Mask),
                                  W.D.binary(Op::AndN, Mask, B));
  finish(W, {Blend});
  ASSERT_TRUE(Solver->check(W).empty());
  const SolveResult R = Solver->solve(W, Steps);
  ASSERT_EQ(SolveStatus::Improved, R.Status);
  expectEqual(W, R.Candidates.front());
  EXPECT_EQ(1u, cost(W.D, R.Candidates.front(), W.Costs).Ops);

  // Other masks mix bits of both, which no shuffle does.
  Value[3] = 0x0f;
  Window Mixed;
  Mixed.NumInputs = 2;
  const NodeId C = Mixed.D.input(0, 128), E = Mixed.D.input(1, 128);
  const NodeId Bits = Mixed.D.constant(128, Value);
  finish(Mixed, {Mixed.D.binary(Op::Or, Mixed.D.binary(Op::And, C, Bits),
                                Mixed.D.binary(Op::AndN, Bits, E))});
  ASSERT_EQ(1u, Solver->check(Mixed).size());
  EXPECT_EQ(RejectReason::UnsupportedInstruction,
            Solver->check(Mixed).front().Reason);
}

TEST_F(ShuffleSolverTest, StopsAtTheLimit) {
  auto Solver = createShuffleSolver(Instructions);
  Window W;
  W.NumInputs = 2;
  W.Costs = costs();
  NodeId Value = W.D.input(0, 128);
  const NodeId B = W.D.input(1, 128);
  for (unsigned I : {0, 2, 3, 0})
    Value = W.D.shuffle(128, Instructions[I].N.Mask, Value, B);
  finish(W, {Value});
  ASSERT_TRUE(Solver->check(W).empty());
  EXPECT_EQ(SolveStatus::OutOfBudget, Solver->solve(W, 2).Status);
}

/// Counts how often it is asked.
struct CountingSolver : WindowSolver {
  std::unique_ptr<WindowSolver> Solver;
  mutable unsigned NumSolved = 0;

  explicit CountingSolver(ArrayRef<ShuffleInstruction> Instructions)
      : Solver(createShuffleSolver(Instructions)) {}
  StringRef name() const override { return Solver->name(); }
  bool supports(const Dag &D, NodeId Id) const override {
    return Solver->supports(D, Id);
  }
  bool wantsConstants() const override { return Solver->wantsConstants(); }
  SmallVector<Rejection> check(const Window &W) const override {
    return Solver->check(W);
  }
  SolveResult solve(Window &W, uint64_t MaxSteps) const override {
    ++NumSolved;
    return Solver->solve(W, MaxSteps);
  }
};

TEST_F(ShuffleSolverTest, SolvesEqualWindowsOnce) {
  CountingSolver Solver(Instructions);
  WindowCache Cache;
  auto Run = [&](unsigned Ready) {
    // Rotating by one element, three times, is two rotations in a register of
    // which both operands are the same.
    Dag D;
    D.input(7, 128); // so that the numbers of the nodes differ
    const NodeId A = D.input(Ready, 128), B = D.input(Ready + 1, 256);
    const Node &Unpack = Instructions[0].N, &Align = Instructions[2].N;
    const NodeId X = D.shuffle(128, Unpack.Mask, A, B);
    const NodeId Root = D.shuffle(128, Align.Mask, X, B);
    OptimizeOptions O = options(Solver);
    O.Costs.InputReady[Ready] = O.Costs.InputReady[Ready + 1] = Ready;
    O.Cache = &Cache;
    if (const auto New = optimize(D, {Root}, O)) {
      EXPECT_EQ(Verdict::Equal, checkEquivalent(D, Root, New->front()));
    }
  };
  Run(20);
  const unsigned First = Solver.NumSolved;
  EXPECT_GT(First, 0u);
  Run(30); // the same, only later
  EXPECT_EQ(First, Solver.NumSolved);
  Run(0); // constants could take longer than the inputs
  EXPECT_GT(Solver.NumSolved, First);
}

} // namespace
