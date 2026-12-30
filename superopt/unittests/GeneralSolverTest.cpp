#include "X86Shuffles.h"
#include "superopt/Check.h"
#include "superopt/Window.h"
#include "gtest/gtest.h"
#include <random>

using namespace llvm;
using namespace superopt;

namespace {

constexpr uint64_t Steps = 8000000;
constexpr unsigned Width = 256;

/// All operations up to AVX2, except for fixed shifts and shuffles.
std::vector<Node> elements() {
  std::vector<Node> Result;
  for (uint16_t W : {128, 256}) {
    for (Op O : {Op::And, Op::Or, Op::Xor, Op::AndN})
      Result.push_back({O, W, 0, 0});
    for (const ElementForm &Form : elementForms())
      if (!isShift(Form.Opcode))
        Result.push_back({Form.Opcode, W, 0, 0, Form.ElementBytes});
    for (uint8_t Bytes : {1, 4, 8})
      Result.push_back({Op::Blend, W, 0, 0, Bytes});
    Result.push_back({Op::ShuffleBytes, W, 0, 0});
  }
  Result.push_back({Op::PermuteElements, 256, 0, 0, 4});
  return Result;
}

struct GeneralSolverTest : testing::Test {
  static const WindowSolver &solver() {
    static const std::unique_ptr<WindowSolver> Result =
        createGeneralSolver(elements(), allShuffles());
    return *Result;
  }
  const WindowSolver *const Solver = &solver();

  static Window window(unsigned NumInputs) {
    Window W;
    W.NumInputs = NumInputs;
    for (unsigned I = 0; I != NumInputs; ++I)
      W.D.input(I, Width);
    return W;
  }
  static void finish(Window &W, NodeId Output) {
    W.Outputs = {Output};
    W.Current = cost(W.D, W.Outputs, W.Costs);
  }
  static NodeId splat(Dag &D, unsigned Bytes, uint64_t Element) {
    ByteValue Value;
    for (unsigned Byte = 0; Byte != MaxBytes; ++Byte)
      Value[Byte] = Element >> Byte % Bytes * 8;
    return D.constant(Width, Value);
  }
  /// The fewest operations that the solver finds, or 0.
  unsigned solve(Window &W, uint64_t MaxSteps = Steps) {
    EXPECT_TRUE(Solver->check(W).empty());
    unsigned Best = 0;
    for (ArrayRef<NodeId> Candidate : Solver->solve(W, MaxSteps).Candidates) {
      EXPECT_EQ(Verdict::Equal,
                checkEquivalent(W.D, W.Outputs[0], Candidate[0]));
      const unsigned Ops = cost(W.D, Candidate, W.Costs).Ops;
      Best = Best ? std::min(Best, Ops) : Ops;
    }
    return Best;
  }
};

TEST_F(GeneralSolverTest, FindsEveryConstant) {
  // x >= Limit is the sign of a saturated sum or difference. The samples only
  // have some numbers next to the limit, the rest has to come from failed
  // proofs.
  for (unsigned Limit = 1; Limit != 256; ++Limit) {
    Window W = window(3);
    const NodeId IsLarge = W.D.arithmetic(
        Op::CompareEqual, 1, 2,
        W.D.arithmetic(Op::MaxUnsigned, 1, 2, splat(W.D, 1, Limit)));
    finish(W, W.D.blend(1, 0, 1, IsLarge));
    ASSERT_EQ(4u, W.Current.Ops);
    EXPECT_EQ(Limit == 128 ? 1u : 3u, solve(W)) << Limit;
  }
}

TEST_F(GeneralSolverTest, FindsConstantsOfLargeElements) {
  // There are too many numbers to try them all.
  std::mt19937_64 Random(1);
  for (unsigned Test = 0; Test != 50; ++Test) {
    Window W = window(3);
    const uint64_t Limit = Random() >> 1, Sign = uint64_t(1) << 63;
    // An unsigned comparison.
    const NodeId IsLarge = W.D.arithmetic(
        Op::CompareGreater, 8, W.D.binary(Op::Xor, 2, splat(W.D, 8, Sign)),
        splat(W.D, 8, Sign ^ Limit));
    finish(W, W.D.blend(8, 0, 1, IsLarge));
    ASSERT_EQ(5u, W.Current.Ops);
    EXPECT_EQ(4u, solve(W)) << Limit;
  }
}

TEST_F(GeneralSolverTest, FindsSignedMinimaAndAverages) {
  Window Min = window(2);
  finish(Min,
         Min.D.blend(1, 0, 1, Min.D.arithmetic(Op::CompareGreater, 1, 0, 1)));
  EXPECT_EQ(1u, solve(Min));

  // With every constant as the limit, which also counts as an operation.
  for (unsigned Limit = 0; Limit != 256; ++Limit) {
    Window Max = window(1);
    const NodeId K = splat(Max.D, 1, Limit);
    finish(Max,
           Max.D.blend(1, K, 0, Max.D.arithmetic(Op::CompareGreater, 1, 0, K)));
    EXPECT_EQ(Limit == 0x80   ? 0u
              : Limit == 0x7f ? 1u
                              : 2u,
              solve(Max))
        << Limit;
  }

  Window Average = window(2);
  Dag &D = Average.D;
  finish(Average,
         D.arithmetic(Op::Subtract, 2, D.binary(Op::Or, 0, 1),
                      D.shift(Op::ShiftRight, 2, 1, D.binary(Op::Xor, 0, 1))));
  EXPECT_EQ(1u, solve(Average));
}

TEST_F(GeneralSolverTest, FindsSignedSaturationAndAbsoluteValues) {
  Window Absolute = window(1);
  {
    Dag &D = Absolute.D;
    const NodeId Zero = D.constant(Op::Zero, Width);
    const NodeId Sign = D.arithmetic(Op::CompareGreater, 2, Zero, 0);
    finish(Absolute,
           D.arithmetic(Op::Subtract, 2, D.binary(Op::Xor, 0, Sign), Sign));
  }
  EXPECT_EQ(1u, solve(Absolute));

  // The sum of bytes as unsigned numbers, moved by half of their range.
  Window Sum = window(1);
  {
    Dag &D = Sum.D;
    const NodeId Half = splat(D, 1, 0x80);
    const NodeId Limited =
        D.arithmetic(Op::SubtractSaturated, 1,
                     D.arithmetic(Op::AddSaturated, 1,
                                  D.binary(Op::Xor, 0, Half), splat(D, 1, 100)),
                     D.constant(Op::Zero, Width));
    finish(Sum, D.binary(Op::Xor, Limited, Half));
  }
  // The constant is an operation, too.
  EXPECT_EQ(2u, solve(Sum));
}

TEST_F(GeneralSolverTest, FindsDifferentConstantsForElements) {
  Window W = window(1);
  ByteValue Ones;
  for (unsigned Byte = 0; Byte != MaxBytes; ++Byte)
    Ones[Byte] = 1 + Byte % 4;
  const NodeId IsZero =
      W.D.arithmetic(Op::CompareEqual, 1, 0, W.D.constant(Op::Zero, Width));
  // Only where the number is 1, this is a minimum.
  finish(W, W.D.binary(Op::AndN, IsZero, W.D.constant(Width, Ones)));
  EXPECT_EQ(0u, solve(W));

  Window Clamp = window(1);
  const NodeId Limits = Clamp.D.constant(Width, Ones);
  // x - max(x - Limit, 0)
  finish(Clamp, Clamp.D.arithmetic(
                    Op::Subtract, 1, 0,
                    Clamp.D.arithmetic(Op::SubtractSaturated, 1, 0, Limits)));
  EXPECT_EQ(2u, solve(Clamp));
}

TEST_F(GeneralSolverTest, UsesWhatShiftsDoWithLargeDistances) {
  Window W = window(2);
  const NodeId Distance = W.D.shift(Op::ShiftRight, 4, 16, 1);
  const NodeId Limit = splat(W.D, 4, (32 << 16) - 1);
  const NodeId IsSmall = W.D.arithmetic(
      Op::CompareEqual, 4, 1, W.D.arithmetic(Op::MinUnsigned, 4, 1, Limit));
  finish(W, W.D.binary(Op::And, IsSmall,
                       W.D.arithmetic(Op::ShiftLeftVariable, 4, 0, Distance)));
  EXPECT_EQ(2u, solve(W));

  // With a smaller limit, the check is needed.
  Window Other = window(2);
  const NodeId Far = Other.D.shift(Op::ShiftRight, 4, 16, 1);
  const NodeId Small =
      Other.D.arithmetic(Op::CompareEqual, 4, 1,
                         Other.D.arithmetic(Op::MinUnsigned, 4, 1,
                                            splat(Other.D, 4, (31 << 16) - 1)));
  finish(Other,
         Other.D.binary(Op::And, Small,
                        Other.D.arithmetic(Op::ShiftLeftVariable, 4, 0, Far)));
  EXPECT_NE(2u, solve(Other));
}

TEST_F(GeneralSolverTest, OnlyNeedsSignsForMasksAndTests) {
  for (bool IsTest : {false, true}) {
    Window W = window(1);
    const NodeId IsLarge =
        W.D.arithmetic(Op::CompareEqual, 1, 0,
                       W.D.arithmetic(Op::MaxUnsigned, 1, 0, splat(W.D, 1, 2)));
    // A test looks at the signs of larger elements only.
    finish(W, IsTest ? W.D.test(Op::TestZero, 4, IsLarge, IsLarge)
                     : W.D.moveMask(1, IsLarge));
    EXPECT_EQ(3u, solve(W));
  }
}

TEST_F(GeneralSolverTest, UsesMaskRegisters) {
  // With a mask for 4 bytes each, (m & a) | (~m & b) is one masked move.
  for (bool HasMasks : {false, true}) {
    Window W = window(3);
    W.D.assume(0, uniformFacts(Width, 4));
    if (HasMasks) {
      W.Costs.Masks.CanMask = [](const Node &, unsigned) { return false; };
      W.Costs.Masks.NeedsPositions = [](const Node &) { return false; };
      W.Costs.Masks.Inputs[0] = 4;
      W.Costs.Masks.Roots = {0};
    }
    finish(W, W.D.binary(Op::Or, W.D.binary(Op::And, 0, 1),
                         W.D.binary(Op::AndN, 0, 2)));
    EXPECT_EQ(HasMasks ? 4u : 3u, W.Current.Ops); // ~m is one, too
    EXPECT_EQ(1u, solve(W));
  }
}

TEST_F(GeneralSolverTest, RejectsWhatItCannotSearch) {
  auto Rejects = [&](const Window &W) { return !Solver->check(W).empty(); };
  Window Fits = window(2);
  const NodeId Sum = Fits.D.arithmetic(Op::Add, 1, 0, 1);
  finish(Fits, Fits.D.binary(Op::And, Sum, 1));
  EXPECT_FALSE(Rejects(Fits));

  Window TwoOutputs = std::move(Fits);
  TwoOutputs.Outputs.push_back(Sum);
  EXPECT_TRUE(Rejects(TwoOutputs));

  Window Widths;
  Widths.NumInputs = 2;
  Widths.D.input(0, 128);
  Widths.D.input(1, 256);
  ByteMask Low = {};
  for (unsigned Byte = 0; Byte != 32; ++Byte)
    Low[Byte] = Byte % 16;
  finish(Widths, Widths.D.binary(Op::And, 1, Widths.D.shuffle(256, Low, 0, 0)));
  EXPECT_TRUE(Rejects(Widths));
}

TEST_F(GeneralSolverTest, FindsKnownVersions) {
  static constexpr struct {
    unsigned Width, Ops;
    const char *Formula;
  } Windows[] = {
#include "KnownWindows.inc"
  };
  for (const auto &Known : Windows) {
    Window W;
    W.NumInputs = 4;
    for (unsigned I = 0; I != W.NumInputs; ++I)
      W.D.input(I, Known.Width);
    const std::optional<NodeId> Output = parse(W.D, Known.Formula, Known.Width);
    ASSERT_TRUE(Output) << Known.Formula;
    W.Costs.ConstantsBeforeLoop = true;
    finish(W, *Output);
    unsigned Best = W.Current.Ops;
    ASSERT_TRUE(Solver->check(W).empty()) << Known.Formula;
    for (ArrayRef<NodeId> Candidate : Solver->solve(W, Steps).Candidates) {
      EXPECT_EQ(Verdict::Equal, checkEquivalent(W.D, *Output, Candidate[0]))
          << Known.Formula;
      Best = std::min(Best, cost(W.D, Candidate, W.Costs).Ops);
    }
    EXPECT_LE(Best, Known.Ops) << Known.Formula;
  }
}

TEST_F(GeneralSolverTest, ShorterValuesAreNotHidden) {
  // The window has a longer version of a | b, and another way to get zero.
  Window W = window(3);
  const NodeId Or = W.D.binary(Op::Or, 1, W.D.binary(Op::AndN, 1, 0));
  finish(W, W.D.binary(Op::And, Or, 2));
  EXPECT_EQ(2u, solve(W));
  Window Nothing = window(1);
  finish(Nothing, Nothing.D.binary(Op::AndN, Nothing.D.binary(Op::Xor, 0, 0),
                                   Nothing.D.binary(Op::Xor, 0, 0)));
  EXPECT_EQ(1u, solve(Nothing)); // a zero
}

TEST_F(GeneralSolverTest, FindsConstantsOnTheShorterSide) {
  Window W = window(2);
  const NodeId Limit = splat(W.D, 1, 13);
  const NodeId Rest = W.D.arithmetic(Op::Subtract, 1, 1, Limit);
  // a == b and a == 13
  const NodeId Same =
      W.D.arithmetic(Op::CompareEqual, 1, Rest,
                     W.D.binary(Op::AndN, Rest, W.D.binary(Op::Xor, 0, Limit)));
  finish(W, W.D.arithmetic(Op::MinUnsigned, 1, Same, Same));
  EXPECT_EQ(4u, solve(W, 2 * Steps)); // with the constant
}

TEST_F(GeneralSolverTest, StopsAtTheLimit) {
  Window W = window(3);
  const NodeId IsLarge =
      W.D.arithmetic(Op::CompareEqual, 1, 2,
                     W.D.arithmetic(Op::MaxUnsigned, 1, 2, splat(W.D, 1, 10)));
  finish(W, W.D.blend(1, 0, 1, IsLarge));
  EXPECT_EQ(SolveStatus::OutOfBudget, Solver->solve(W, 100).Status);
}

TEST_F(GeneralSolverTest, RandomWindowsStayEquivalent) {
  const std::vector<Node> Instructions = elements();
  std::mt19937_64 Random(1);
  unsigned Improved = 0;
  for (unsigned Test = 0; Test != 100; ++Test) {
    Window W = window(1 + Random() % 3);
    SmallVector<NodeId> Values;
    for (unsigned I = 0; I != W.NumInputs; ++I)
      Values.push_back(I);
    const unsigned Bytes = 1 << Random() % 4;
    Values.push_back(
        splat(W.D, Bytes, Random() % 4 ? Random() % 40 : Random()));
    auto Pick = [&] {
      return Values[Values.size() - 1 -
                    Random() % std::min<size_t>(Values.size(), 3)];
    };
    while (Values.size() != W.NumInputs + 5) {
      Node N = Instructions[Random() % Instructions.size()];
      if (N.Width != Width || (N.ElementBytes && N.ElementBytes != Bytes))
        continue;
      N.Lhs = Pick();
      N.Rhs = Pick();
      if (N.Opcode == Op::Blend)
        N.Third = Pick();
      Values.push_back(W.D.withOperands(N, [](NodeId Id) { return Id; }));
    }
    finish(W, Values.back());
    if (!Solver->check(W).empty())
      continue;
    const SolveResult R = Solver->solve(W, Steps / 10);
    Improved += R.Status == SolveStatus::Improved;
    // Independent of the proof.
    for (ArrayRef<NodeId> Candidate : R.Candidates)
      for (unsigned Sample = 0; Sample != 200; ++Sample) {
        uint64_t In[3][4];
        for (auto &Register : In)
          for (uint64_t &Word : Register)
            Word = Random() % 2 ? Random() : Random() & 0x2727272727272727;
        auto Input = [&](uint32_t Key, unsigned I) { return In[Key][I]; };
        ASSERT_EQ(evaluate(W.D, W.Outputs[0], 4, Input),
                  evaluate(W.D, Candidate[0], 4, Input))
            << Test;
      }
  }
  EXPECT_GT(Improved, 40u);
}

} // namespace
