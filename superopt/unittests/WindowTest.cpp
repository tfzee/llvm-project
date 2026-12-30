#include "superopt/Window.h"
#include "superopt/Check.h"
#include "llvm/ADT/STLExtras.h"
#include "gtest/gtest.h"
#include <random>

using namespace llvm;
using namespace superopt;

namespace {

constexpr uint64_t Steps = 10000000;
constexpr Op AllOps[] = {Op::Zero, Op::Ones, Op::And,
                         Op::Or,   Op::Xor,  Op::AndN};

struct WindowTest : testing::Test {
  std::unique_ptr<WindowSolver> Solver = createBruteForceSolver();

  static Window window(unsigned NumInputs) {
    Window W;
    W.Width = 256;
    W.NumInputs = NumInputs;
    for (unsigned I = 0; I != NumInputs; ++I)
      W.D.input(I, W.Width);
    W.AllowedOps.assign(std::begin(AllOps), std::end(AllOps));
    return W;
  }
  static void finish(Window &W, ArrayRef<NodeId> Outputs) {
    W.Outputs.assign(Outputs.begin(), Outputs.end());
    W.Current = cost(W.D, W.Outputs, W.Costs);
  }
  static OptimizeOptions options(WindowSolver &S) {
    OptimizeOptions O;
    O.IsSupported = [](const Node &N) {
      return !hasThird(N.Opcode) || N.Opcode == Op::Blend;
    };
    O.Solvers = {&S};
    return O;
  }
};

/// Sum and carry of a full adder with 6 instructions. No rewrite rule improves
/// this; the carry has to be computed from the xor of the sum.
SmallVector<NodeId> fullAdder(Dag &D, NodeId A, NodeId B, NodeId C) {
  NodeId Sum = D.binary(Op::Xor, D.binary(Op::Xor, A, B), C);
  NodeId Carry = D.binary(Op::Or, D.binary(Op::And, A, B),
                          D.binary(Op::And, C, D.binary(Op::Or, A, B)));
  return {Sum, Carry};
}

TEST_F(WindowTest, DiscoversFullAdder) {
  Window W = window(3);
  finish(W, fullAdder(W.D, 0, 1, 2));
  ASSERT_EQ(6u, W.Current.Ops);
  ASSERT_TRUE(Solver->check(W).empty());
  SolveResult R = Solver->solve(W, Steps);
  EXPECT_EQ(SolveStatus::Improved, R.Status);
  ASSERT_FALSE(R.Candidates.empty());
  for (ArrayRef<NodeId> Candidate : R.Candidates) {
    EXPECT_EQ(5u, cost(W.D, Candidate).Ops);
    EXPECT_EQ(Verdict::Equal, checkEquivalent(W.D, W.Outputs[0], Candidate[0]));
    EXPECT_EQ(Verdict::Equal, checkEquivalent(W.D, W.Outputs[1], Candidate[1]));
  }
}

TEST_F(WindowTest, ReportsEveryReasonAtOnce) {
  Window W = window(8);
  SmallVector<NodeId> Outputs;
  for (NodeId I = 0; I != 7; ++I)
    Outputs.push_back(W.D.binary(Op::And, I, I + 1));
  finish(W, Outputs);
  SmallVector<Rejection> R = Solver->check(W);
  ASSERT_EQ(3u, R.size());
  EXPECT_EQ(RejectReason::TooManyInstructions, R[0].Reason);
  EXPECT_EQ(7u, R[0].Actual);
  EXPECT_LT(R[0].Limit, R[0].Actual);
  EXPECT_EQ(RejectReason::TooManyInputs, R[1].Reason);
  EXPECT_EQ(RejectReason::TooManyOutputs, R[2].Reason);
}

TEST_F(WindowTest, DistinguishesOptimalFromGivingUp) {
  Window W = window(3);
  NodeId Select =
      W.D.binary(Op::Or, W.D.binary(Op::And, 0, 1), W.D.binary(Op::AndN, 0, 2));
  finish(W, {Select});
  SolveResult R = Solver->solve(W, Steps);
  EXPECT_EQ(SolveStatus::Optimal, R.Status);
  // Among others ((b ^ c) & a) ^ c.
  EXPECT_GT(R.Candidates.size(), 1u);
  EXPECT_EQ(SolveStatus::OutOfBudget, Solver->solve(W, 3).Status);
}

TEST_F(WindowTest, UsesOnlyAllowedInstructions) {
  Window W = window(2);
  // ~(~a | b) is a & ~b.
  NodeId Ones = W.D.constant(Op::Ones, 256);
  NodeId NotA = W.D.binary(Op::Xor, 0, Ones);
  finish(W, {W.D.binary(Op::Xor, W.D.binary(Op::Or, NotA, 1), Ones)});
  EXPECT_EQ(1u, cost(W.D, Solver->solve(W, Steps).Candidates[0]).Ops);
  W.AllowedOps = {Op::And, Op::Or, Op::Xor};
  SolveResult R = Solver->solve(W, Steps);
  EXPECT_EQ(SolveStatus::Improved, R.Status);
  EXPECT_EQ(2u, cost(W.D, R.Candidates[0]).Ops);
}

/// The fewest instructions for \p Targets, without any pruning.
bool reachable(SmallVectorImpl<uint64_t> &Values, ArrayRef<uint64_t> Targets,
               unsigned Length) {
  if (all_of(Targets, [&](uint64_t T) { return is_contained(Values, T); }))
    return true;
  if (Length == 0)
    return false;
  auto Try = [&](uint64_t V) {
    Values.push_back(V);
    bool Result = reachable(Values, Targets, Length - 1);
    Values.pop_back();
    return Result;
  };
  if (Try(0) || Try(~uint64_t(0)))
    return true;
  for (unsigned L = 0, N = Values.size(); L != N; ++L)
    for (unsigned R = 0; R != N; ++R)
      for (Op O : {Op::And, Op::Or, Op::Xor, Op::AndN})
        if (Try(evalWord(O, Values[L], Values[R])))
          return true;
  return false;
}

TEST_F(WindowTest, NeverMissesAShorterSequence) {
  std::mt19937 Random(1);
  for (unsigned Test = 0; Test != 150; ++Test) {
    unsigned NumInputs = 2 + Random() % 2;
    Window W = window(NumInputs);
    SmallVector<NodeId> Values;
    for (unsigned I = 0; I != NumInputs; ++I)
      Values.push_back(I);
    Values.push_back(W.D.constant(Op::Ones, 256));
    for (unsigned I = 0; I != 4; ++I) {
      NodeId L = Values[Random() % Values.size()];
      NodeId R = Values[Random() % Values.size()];
      Values.push_back(W.D.binary(Op(unsigned(Op::And) + Random() % 4), L, R));
    }
    finish(W, ArrayRef(Values).take_back(1 + Random() % 2));
    SolveResult R = Solver->solve(W, Steps);
    ASSERT_NE(SolveStatus::OutOfBudget, R.Status);
    unsigned Found = W.Current.Ops;
    for (ArrayRef<NodeId> Candidate : R.Candidates) {
      Found = cost(W.D, Candidate).Ops;
      for (unsigned I = 0; I != Candidate.size(); ++I)
        EXPECT_EQ(Verdict::Equal,
                  checkEquivalent(W.D, W.Outputs[I], Candidate[I]));
    }
    if (Found == 0 || Found > 4)
      continue;
    SmallVector<uint64_t> Tables, Targets;
    for (unsigned I = 0; I != NumInputs; ++I)
      Tables.push_back(truthTableWord(I, 0));
    for (NodeId Output : W.Outputs)
      Targets.push_back(evaluate(W.D, Output, 1, [](uint32_t Key, unsigned) {
                          return truthTableWord(Key, 0);
                        }).front());
    EXPECT_FALSE(reachable(Tables, Targets, Found - 1)) << Test;
  }
}

/// Calls \p Visit with the ready times of \p Targets for every sequence of up
/// to \p Length instructions, without any pruning.
void forEachSequence(SmallVectorImpl<std::pair<uint64_t, unsigned>> &Values,
                     ArrayRef<uint64_t> Targets, unsigned Length,
                     const CostModel &Costs,
                     function_ref<void(ArrayRef<unsigned>)> Visit) {
  SmallVector<unsigned> Times(Targets.size(), ~0u);
  for (unsigned T = 0; T != Targets.size(); ++T)
    for (auto [Value, Ready] : Values)
      if (Value == Targets[T])
        Times[T] = std::min(Times[T], Ready);
  if (!is_contained(Times, ~0u))
    Visit(Times);
  if (Length == 0)
    return;
  auto Try = [&](uint64_t Value, unsigned Ready) {
    Values.push_back({Value, Ready});
    forEachSequence(Values, Targets, Length - 1, Costs, Visit);
    Values.pop_back();
  };
  Try(0, Costs.Latency({Op::Zero, 256, 0, 0}));
  Try(~uint64_t(0), Costs.Latency({Op::Ones, 256, 0, 0}));
  for (unsigned L = 0, N = Values.size(); L != N; ++L)
    for (unsigned R = 0; R != N; ++R)
      for (Op O : {Op::And, Op::Or, Op::Xor, Op::AndN})
        if (L < R || (L > R && !isCommutative(O)))
          Try(evalWord(O, Values[L].first, Values[R].first),
              std::max(Values[L].second, Values[R].second) +
                  Costs.Latency({O, 256, 0, 0}));
}

TEST_F(WindowTest, NeverMissesAFasterOrder) {
  std::mt19937 Random(1);
  unsigned Improved = 0;
  for (unsigned Test = 0; Test != 150; ++Test) {
    Window W = window(3);
    for (unsigned I = 0; I != 3; ++I)
      W.Costs.InputReady[I] = Random() % 5;
    // Also with instructions that are not equally fast.
    unsigned SlowOp = Random() % 12;
    W.Costs.Latency = [=](const Node &N) {
      return unsigned(N.Opcode) == SlowOp ? 3u : 1u;
    };
    SmallVector<NodeId> Values = {0, 1, 2};
    for (unsigned I = 0; I != 3; ++I) {
      NodeId L = Values[Random() % Values.size()];
      NodeId R = Values[Random() % Values.size()];
      Values.push_back(W.D.binary(Op(unsigned(Op::And) + Random() % 4), L, R));
    }
    finish(W, ArrayRef(Values).take_back(1 + Random() % 2));
    SolveResult R = Solver->solve(W, Steps);
    if (R.Candidates.empty() || cost(W.D, R.Candidates[0]).Ops != W.Current.Ops)
      continue; // smaller, or already known to be the fastest
    Improved += R.Status == SolveStatus::Improved;

    SmallVector<std::pair<uint64_t, unsigned>> Inputs;
    for (unsigned I = 0; I != 3; ++I)
      Inputs.push_back({truthTableWord(I, 0), W.Costs.InputReady.lookup(I)});
    SmallVector<uint64_t> Targets;
    for (NodeId Output : W.Outputs)
      Targets.push_back(evaluate(W.D, Output, 1, [](uint32_t Key, unsigned) {
                          return truthTableWord(Key, 0);
                        }).front());
    SmallVector<Cost> Costs = {W.Current};
    for (ArrayRef<NodeId> Candidate : R.Candidates)
      Costs.push_back(cost(W.D, Candidate, W.Costs));
    bool Missed = false;
    forEachSequence(Inputs, Targets, W.Current.Ops, W.Costs,
                    [&](ArrayRef<unsigned> Times) {
                      Missed |= none_of(Costs, [&](const Cost &C) {
                        return noneLater(C.Ready, Times);
                      });
                    });
    EXPECT_FALSE(Missed) << Test;
  }
  EXPECT_GT(Improved, 10u);
}

/// ((slow ^ a) ^ b) ^ ... with \p NumFast inputs that are ready at once.
NodeId slowFirst(Dag &D, unsigned NumFast) {
  NodeId Value = D.input(0, 256);
  for (unsigned I = 1; I <= NumFast; ++I)
    Value = D.binary(Op::Xor, Value, D.input(I, 256));
  return Value;
}

TEST_F(WindowTest, UsesSlowValuesLast) {
  // From one window for the whole block to many overlapping ones. With up to 6
  // instructions the solver takes the block, but does not try all orders.
  for (unsigned NumFast : {2, 3, 4, 5, 6, 9}) {
    Dag D;
    NodeId Root = slowFirst(D, NumFast);
    OptimizeOptions O = options(*Solver);
    O.Costs.InputReady[0] = 20;
    EXPECT_EQ(20 + NumFast, cost(D, {Root}, O.Costs).Ready[0]);
    auto New = optimize(D, {Root}, O);
    ASSERT_TRUE(New) << NumFast;
    Cost C = cost(D, *New, O.Costs);
    EXPECT_EQ(NumFast, C.Ops);
    EXPECT_EQ(21u, C.Ready[0]) << NumFast;
    EXPECT_EQ(Verdict::Equal, checkEquivalent(D, Root, New->front()));
  }
}

TEST_F(WindowTest, ReordersPartsOfAcceptedBlocks) {
  // 6 instructions on 4 inputs: small enough for the solver, too large for it
  // to look for a faster order of the whole.
  Dag D;
  NodeId A = D.input(1, 256), B = D.input(2, 256), C = D.input(3, 256);
  NodeId Chain = slowFirst(D, 3);
  SmallVector<NodeId> Roots = {Chain, D.binary(Op::Or, D.binary(Op::And, A, B),
                                               D.binary(Op::AndN, A, C))};
  OptimizeOptions O = options(*Solver);
  O.Costs.InputReady[0] = 20;
  ASSERT_EQ(6u, cost(D, Roots).Ops);
  auto New = optimize(D, Roots, O);
  ASSERT_TRUE(New);
  Cost Result = cost(D, *New, O.Costs);
  EXPECT_EQ(21u, Result.Ready[0]);
  EXPECT_LE(Result.Ops, 6u);
}

TEST_F(WindowTest, FasterOrderNeverAddsInstructions) {
  // slow ^ a is needed anyway, so slow ^ (a ^ b) would be a third instruction.
  Dag D;
  NodeId First = slowFirst(D, 1), Second = slowFirst(D, 2);
  OptimizeOptions O = options(*Solver);
  O.Costs.InputReady[0] = 20;
  EXPECT_FALSE(optimize(D, {First, Second}, O));
}

TEST_F(WindowTest, CutsLargeBlocks) {
  // Three adders in a row are too large for the solver as a whole.
  Dag D;
  SmallVector<NodeId> Roots;
  NodeId Carry = D.input(100, 256);
  for (unsigned I = 0; I != 3; ++I) {
    SmallVector<NodeId> Out =
        fullAdder(D, D.input(2 * I, 256), D.input(2 * I + 1, 256), Carry);
    Roots.push_back(Out[0]);
    Carry = Out[1];
  }
  Roots.push_back(Carry);
  ASSERT_EQ(18u, cost(D, Roots).Ops);
  auto New = optimize(D, Roots, options(*Solver));
  ASSERT_TRUE(New);
  EXPECT_EQ(15u, cost(D, *New).Ops);
  for (unsigned I = 0; I != Roots.size(); ++I)
    EXPECT_EQ(Verdict::Equal, checkEquivalent(D, Roots[I], (*New)[I]));
}

TEST_F(WindowTest, DiscardsWrongAnswers) {
  struct Liar : WindowSolver {
    StringRef name() const override { return "liar"; }
    bool supports(const Dag &D, NodeId Id) const override {
      return isBitwise(D[Id].Opcode);
    }
    SmallVector<Rejection> check(const Window &) const override { return {}; }
    SolveResult solve(Window &W, uint64_t) const override {
      SmallVector<NodeId> Wrong(W.Outputs.size(), W.D.input(0, W.Width));
      SmallVector<NodeId> TooFew;
      return {SolveStatus::Improved, {Wrong, TooFew}};
    }
  } Solver;
  Dag D;
  SmallVector<NodeId> Roots =
      fullAdder(D, D.input(0, 256), D.input(1, 256), D.input(2, 256));
  EXPECT_FALSE(optimize(D, Roots, options(Solver)));
}

TEST_F(WindowTest, TriesTheNextSolver) {
  struct Unable : WindowSolver {
    StringRef name() const override { return "unable"; }
    bool supports(const Dag &D, NodeId Id) const override {
      return isBitwise(D[Id].Opcode);
    }
    SmallVector<Rejection> check(const Window &) const override {
      return {{RejectReason::UnsupportedInstruction}};
    }
    SolveResult solve(Window &, uint64_t) const override {
      ADD_FAILURE() << "solve() in spite of a rejection";
      return {SolveStatus::OutOfBudget, {}};
    }
  } First;
  Dag D;
  SmallVector<NodeId> Roots =
      fullAdder(D, D.input(0, 256), D.input(1, 256), D.input(2, 256));
  OptimizeOptions O = options(*Solver);
  O.Solvers = {&First, Solver.get()};
  auto New = optimize(D, Roots, O);
  ASSERT_TRUE(New);
  EXPECT_EQ(5u, cost(D, *New).Ops);
}

TEST_F(WindowTest, RespectsBlockConstraints) {
  Dag D;
  SmallVector<NodeId> Roots =
      fullAdder(D, D.input(0, 256), D.input(1, 256), D.input(2, 256));
  OptimizeOptions O = options(*Solver);
  O.IsValid = [&](ArrayRef<NodeId> New) { return New == ArrayRef(Roots); };
  EXPECT_FALSE(optimize(D, Roots, O));
}

TEST_F(WindowTest, HandlesInsertsBetweenWindows) {
  std::mt19937 Random(1);
  unsigned Improved = 0;
  for (unsigned Test = 0; Test != 200; ++Test) {
    Dag D;
    OptimizeOptions O = options(*Solver);
    NodeId Scalars[] = {D.input(0, 64), D.input(1, 64)};
    SmallVector<NodeId> Values = {D.input(2, 128), D.input(3, 128),
                                  D.input(4, 128)};
    for (unsigned Key = 0; Key != 5; ++Key)
      O.Costs.InputReady[Key] = Random() % 8;
    auto Pick = [&] {
      return Values[Values.size() - 1 -
                    Random() % std::min<size_t>(Values.size(), 5)];
    };
    for (unsigned I = 0; I != 10; ++I) {
      NodeId L = Pick(), R = Pick();
      if (Random() % 5 < 3)
        Values.push_back(D.binary(Op(unsigned(Op::And) + Random() % 4), L, R));
      else if (Random() % 2)
        Values.push_back(D.insert(Op::InsertVector, L, R, 4, Random() % 4));
      else
        Values.push_back(D.insert(Op::InsertScalar, L, Scalars[Random() % 2], 4,
                                  Random() % 4));
    }
    SmallVector<NodeId> Roots = {Values.back(), Pick()};
    auto New = optimize(D, Roots, O);
    if (!New)
      continue;
    ++Improved;
    EXPECT_TRUE(cost(D, *New, O.Costs) < cost(D, Roots, O.Costs)) << Test;
    for (unsigned I = 0; I != Roots.size(); ++I)
      EXPECT_EQ(Verdict::Equal, checkEquivalent(D, Roots[I], (*New)[I]))
          << Test;
  }
  EXPECT_GT(Improved, 50u);
}

/// Knows some windows by what they compute, and their better versions.
struct KnownSolver : WindowSolver {
  using Version = std::function<SmallVector<NodeId>(Dag &)>;
  std::vector<std::pair<Version, Version>> Known;

  StringRef name() const override { return "known"; }
  bool supports(const Dag &D, NodeId Id) const override {
    return isBitwise(D[Id].Opcode);
  }
  SmallVector<Rejection> check(const Window &) const override { return {}; }
  SolveResult solve(Window &W, uint64_t) const override {
    for (const auto &[Old, New] : Known)
      if (ArrayRef(Old(W.D)) == ArrayRef(W.Outputs))
        return {SolveStatus::Improved, {New(W.D)}};
    return {SolveStatus::NotFound, {}};
  }
};

TEST_F(WindowTest, ReplacesWindowsThatDependOnThemselves) {
  // The second output needs a value from outside that needs the first one.
  auto Run = [&](bool IsCircular) {
    KnownSolver Solver;
    auto InputOf = [](Dag &D, unsigned Key) { return D.input(Key, 256); };
    auto Sum = [&](Dag &D) { // of the inputs 0 and 1 with 3 operations
      const NodeId A = InputOf(D, 0), B = InputOf(D, 1);
      return D.binary(Op::AndN, D.binary(Op::And, A, B),
                      D.binary(Op::Or, A, B));
    };
    Solver.Known.push_back(
        {[&](Dag &D) -> SmallVector<NodeId> {
           const NodeId S = Sum(D);
           return {S, D.binary(Op::Xor, S, InputOf(D, 2))};
         },
         [&](Dag &D) -> SmallVector<NodeId> {
           const NodeId A = InputOf(D, 0), B = InputOf(D, 1), C = InputOf(D, 2);
           const NodeId S = D.binary(Op::Xor, A, B);
           const NodeId Last = D.binary(Op::Xor, S, C);
           // The same value, but now it needs the input that needs it.
           return {IsCircular ? D.binary(Op::Xor, Last, C) : S, Last};
         }});
    Dag D;
    const NodeId S = Sum(D);
    const NodeId Outside = D.arithmetic(Op::Add, 1, S, D.input(3, 256));
    const SmallVector<NodeId> Roots = {D.binary(Op::Xor, S, Outside)};
    OptimizeOptions O = options(Solver);
    // Without the rules' own way to the same result.
    O.IsSupported = [](const Node &N) {
      return !hasThird(N.Opcode) || N.Opcode == Op::Blend;
    };
    SmallVector<WindowSearch::Equality> Equalities;
    WindowCache Cache;
    SearchHistory History;
    uint64_t StepsLeft = 1000 * WindowSearch::FullWindows;
    WindowSearch Search(D, Solver, O, Cache, History, StepsLeft);
    SmallVector<NodeId> New = Roots;
    Search.run(New, Equalities, WindowSearch::Kind::Independent);
    EXPECT_EQ(Roots, New);
    Search.run(New, Equalities, WindowSearch::Kind::Dependent);
    EXPECT_EQ(Verdict::Equal, checkEquivalent(D, Roots[0], New[0]));
    EXPECT_FALSE(Equalities.empty());
    return cost(D, New).Ops;
  };
  EXPECT_EQ(3u, Run(false));
  EXPECT_EQ(5u, Run(true)); // as before
}

TEST_F(WindowTest, TakesAnotherWayThanTheFirst) {
  // The first window saves one operation, but that prevents saving two.
  Dag D;
  const NodeId A = D.input(0, 256), B = D.input(1, 256), C = D.input(2, 256);
  const SmallVector<NodeId> Roots = fullAdder(D, A, B, C);
  OptimizeOptions O = options(*Solver);
  SmallVector<WindowSearch::Equality> Equalities;
  WindowCache Cache;
  SearchHistory History;
  uint64_t StepsLeft = Steps * WindowSearch::FullWindows;
  auto MakeSearch = [&] {
    return WindowSearch(D, *Solver, O, Cache, History, StepsLeft);
  };
  SmallVector<NodeId> First = Roots, Other;
  MakeSearch().run(First, Equalities, WindowSearch::Kind::Independent);
  ASSERT_EQ(5u, cost(D, First).Ops);
  ASSERT_FALSE(History.Forks.empty());
  EXPECT_EQ(Roots, History.Forks[0].Roots);
  const SearchHistory::Fork Fork = History.Forks[0];
  std::set<SmallVector<NodeId>> Versions = {First};
  while (MakeSearch().takeOther(Fork, Other, Equalities)) {
    EXPECT_TRUE(Versions.insert(Other).second); // never the same again
    EXPECT_LT(cost(D, Other).Ops, cost(D, Roots).Ops);
    for (unsigned I = 0; I != Roots.size(); ++I)
      EXPECT_EQ(Verdict::Equal, checkEquivalent(D, Roots[I], Other[I]));
  }
  EXPECT_GT(Versions.size(), 1u);
}

/// Never finds anything, and counts how often it was asked.
struct FruitlessSolver : WindowSolver {
  bool IsTimeless;
  mutable unsigned NumSolved = 0;

  explicit FruitlessSolver(bool IsTimeless) : IsTimeless(IsTimeless) {}
  StringRef name() const override { return "fruitless"; }
  bool supports(const Dag &D, NodeId Id) const override {
    return hasOperands(D[Id].Opcode);
  }
  SmallVector<Rejection> check(const Window &) const override { return {}; }
  SolveResult solve(Window &, uint64_t) const override {
    ++NumSolved;
    return {SolveStatus::NotFound, {}, 1, IsTimeless};
  }
};

TEST(WindowCacheTest, DoesNotSearchAgainForOtherTimes) {
  for (bool IsTimeless : {true, false}) {
    FruitlessSolver Solver(IsTimeless);
    WindowCache Cache;
    auto Run = [&](unsigned FirstKey, unsigned Ready, Op Last) {
      Dag D;
      const NodeId A = D.input(FirstKey, 256), B = D.input(7, 256);
      const NodeId Sum = D.arithmetic(Op::Add, 1, A, B);
      OptimizeOptions O;
      O.IsSupported = [](const Node &N) {
        return !hasThird(N.Opcode) || N.Opcode == Op::Blend;
      };
      O.Solvers = {&Solver};
      O.Cache = &Cache;
      O.Costs.InputReady[7] = Ready;
      optimize(D, {D.arithmetic(Last, 1, Sum, A)}, O);
      return std::exchange(Solver.NumSolved, 0);
    };
    EXPECT_EQ(1u, Run(1, 0, Op::MaxUnsigned));
    EXPECT_EQ(0u, Run(1, 0, Op::MaxUnsigned)); // exactly the same
    const unsigned Again = IsTimeless ? 0 : 1;
    EXPECT_EQ(Again, Run(1, 5, Op::MaxUnsigned)); // at another time
    EXPECT_EQ(Again, Run(2, 9, Op::MaxUnsigned)); // and for another input
    EXPECT_EQ(1u, Run(1, 5, Op::MinUnsigned));    // something else
  }
}

} // namespace
