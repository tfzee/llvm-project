#include "superopt/Check.h"
#include "superopt/Window.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/bit.h"

using namespace llvm;

namespace superopt {

namespace {

constexpr unsigned MaxInstructions = 6;
constexpr unsigned MaxInputs = 4;
constexpr unsigned MaxOutputs = 3;
/// Up to this size also look for other versions with as many instructions.
constexpr unsigned MaxEqualCostInstructions = 4;
constexpr unsigned MaxCandidates = 16;

static_assert(MaxInputs <= 6, "a truth table has to fit in 64 bits");
constexpr unsigned MaxValues = MaxInputs + MaxInstructions;

/// An instruction whose operands are positions in the list of values.
struct Instruction {
  Op Opcode;
  uint8_t Lhs, Rhs;
  uint32_t OperandMask; // positions of the operands as bits
};

/// Enumerates sequences of instructions depth first. Every value is a truth
/// table, so equal tables are proof that two values are equal.
class Enumerator {
public:
  /// \p Targets are the distinct truth tables to compute.
  Enumerator(const Window &W, ArrayRef<uint64_t> Targets, uint64_t MaxSteps)
      : NumInputs(W.NumInputs), Targets(Targets), StepsLeft(MaxSteps) {
    const ArrayRef<Op> AllowedOps = W.AllowedOps;
    for (unsigned I = 0; I != NumInputs; ++I) {
      Values[I] = truthTableWord(I, 0);
      Ready[I] = W.Costs.InputReady.lookup(I);
    }
    for (Op O : AllowedOps) {
      unsigned L = W.Costs.Latency({O, static_cast<uint16_t>(W.Width), 0, 0});
      Latency[unsigned(O)] = L;
      if (hasOperands(O))
        MinLatency = std::min(MinLatency, L);
    }
    for (uint64_t Target : Targets)
      Bounds.push_back(earliest(Target));

    // Ordered so that the instructions that can use the first N values are a
    // prefix, and those that use the newest value come after all others.
    for (Op O : AllowedOps)
      if (!hasOperands(O))
        Instructions.push_back({O, 0, 0, 0});
    End[0] = Instructions.size();
    for (uint8_t R = 0; R != MaxValues; ++R) {
      for (uint8_t L = 0; L != R; ++L) {
        uint32_t Mask = 1u << L | 1u << R;
        for (Op O : AllowedOps) {
          if (!hasOperands(O))
            continue;
          Instructions.push_back({O, L, R, Mask});
          if (!isCommutative(O))
            Instructions.push_back({O, R, L, Mask});
        }
      }
      End[R + 1] = Instructions.size();
    }
  }

  /// No sequence of any length computes \p Table before this cycle.
  unsigned earliest(uint64_t Table) const {
    for (unsigned I = 0; I != NumInputs; ++I)
      if (Values[I] == Table)
        return Ready[I];
    // All inputs that matter have to be joined by instructions with two
    // operands. Joining the two earliest values first is the fastest way.
    SmallVector<unsigned, MaxInputs> Times;
    for (unsigned I = 0; I != NumInputs; ++I)
      if ((Table >> (1u << I) ^ Table) & ~Values[I])
        Times.push_back(Ready[I]);
    if (Times.empty())
      return 0;
    if (Times.size() == 1)
      return Times[0] + MinLatency;
    while (Times.size() > 1) {
      sort(Times, std::greater<>());
      Times.pop_back();
      Times.back() += MinLatency;
    }
    return Times[0];
  }

  /// Finds sequences of exactly \p Length instructions, unless a shorter one is
  /// at least as fast. With \p FindFastest it only stops early if no sequence
  /// can be faster than those found. Returns false if the steps ran out.
  bool run(unsigned Length, bool FindFastest) {
    this->FindFastest = FindFastest;
    Found.clear();
    FoundTimes.clear();
    FoundFastest = false;
    uint32_t Missing = 0;
    for (unsigned T = 0; T != Targets.size(); ++T)
      if (!is_contained(ArrayRef(Values, NumInputs), Targets[T]))
        Missing |= 1u << T;
    if (Length == 0) {
      if (!Missing)
        Found.emplace_back();
      return true;
    }
    if (Missing && unsigned(popcount(Missing)) <= Length)
      search(NumInputs, Length, /*Unused=*/0, Missing, /*First=*/0);
    return !OutOfSteps;
  }

  uint64_t stepsLeft() const { return StepsLeft; }

  std::vector<SmallVector<Instruction, MaxInstructions>> Found;

private:
  /// \p Unused has the computed values that nothing uses so far and that are
  /// not targets. \p Missing has the targets that are not computed yet.
  ///
  /// Computing a value twice, once cheaply and once early, is never needed:
  /// with only the early one the sequence is shorter and not slower.
  ///
  /// Neighbouring instructions that do not depend on each other could be
  /// swapped. Trying only instructions from \p First on, which is behind the
  /// previous one, keeps one of the orders: instructions that use the previous
  /// value always come later in the list.
  void search(unsigned N, unsigned Length, uint32_t Unused, uint32_t Missing,
              unsigned First) {
    if (Length == 1) {
      uint64_t Target = Targets[countr_zero(Missing)];
      for (unsigned I = First; I != End[N]; ++I) {
        const Instruction &Inst = Instructions[I];
        if (Unused & ~Inst.OperandMask || eval(Inst) != Target)
          continue;
        Values[N] = Target;
        Ready[N] = readyAfter(Inst);
        Sequence.push_back(Inst);
        record(N + 1);
        Sequence.pop_back();
        if (isDone())
          return;
      }
      return;
    }

    struct {
      uint64_t Value;
      uint32_t Unused;
      unsigned Ready;
    } Seen[MaxValues * MaxValues * 2];
    unsigned NumSeen = 0;
    for (unsigned I = First; I != End[N]; ++I) {
      const Instruction &Inst = Instructions[I];
      uint64_t Value = eval(Inst);
      if (is_contained(ArrayRef(Values, N), Value))
        continue;

      uint32_t NewUnused = Unused & ~Inst.OperandMask;
      uint32_t NewMissing = Missing;
      for (unsigned T = 0; T != Targets.size(); ++T)
        if (Targets[T] == Value)
          NewMissing &= ~(1u << T);
      if (NewMissing == Missing)
        NewUnused |= 1u << N;

      // Every further instruction uses at most two values and adds one, which
      // is only useful on its own if it is a missing target.
      unsigned Left = Length - 1;
      unsigned ToCompute = popcount(NewMissing);
      if (!NewMissing || ToCompute > Left ||
          unsigned(popcount(NewUnused)) > Left + ToCompute)
        continue;

      // Two instructions with the same result: what follows the first one
      // includes all that could follow the second. Unused operands differ,
      // though, so this only holds if both leave the same values unused. The
      // second one also matters if its result is ready earlier.
      unsigned NewReady = readyAfter(Inst);
      if (any_of(ArrayRef(Seen, NumSeen), [&](const auto &S) {
            return S.Value == Value && S.Unused == NewUnused &&
                   S.Ready <= NewReady;
          }))
        continue;
      Seen[NumSeen++] = {Value, NewUnused, NewReady};

      if (StepsLeft == 0) {
        OutOfSteps = true;
        return;
      }
      --StepsLeft;
      Values[N] = Value;
      Ready[N] = NewReady;
      Sequence.push_back(Inst);
      search(N + 1, Left, NewUnused, NewMissing, I + 1);
      Sequence.pop_back();
      if (OutOfSteps || isDone())
        return;
    }
  }

  /// Keeps the current sequence, which computes the first \p N values. Beyond
  /// MaxCandidates only if no other is at least as fast for every target.
  void record(unsigned N) {
    SmallVector<unsigned, MaxOutputs> Times;
    for (uint64_t Target : Targets)
      Times.push_back(Ready[find(ArrayRef(Values, N), Target) - Values]);
    if (Found.size() >= MaxCandidates &&
        any_of(FoundTimes, [&](ArrayRef<unsigned> Other) {
          return noneLater(Other, Times);
        }))
      return;
    FoundFastest |= noneLater(Times, Bounds);
    Found.push_back(Sequence);
    FoundTimes.push_back(std::move(Times));
  }

  bool isDone() const {
    return Found.size() >= MaxCandidates && (FoundFastest || !FindFastest);
  }

  unsigned readyAfter(const Instruction &I) const {
    unsigned Operands =
        hasOperands(I.Opcode) ? std::max(Ready[I.Lhs], Ready[I.Rhs]) : 0;
    return Operands + Latency[unsigned(I.Opcode)];
  }

  uint64_t eval(const Instruction &I) const {
    if (I.Opcode == Op::Zero)
      return 0;
    if (I.Opcode == Op::Ones)
      return ~uint64_t(0);
    return evalWord(I.Opcode, Values[I.Lhs], Values[I.Rhs]);
  }

  unsigned NumInputs;
  ArrayRef<uint64_t> Targets; // distinct
  uint64_t StepsLeft;
  bool OutOfSteps = false;
  bool FindFastest = false;
  bool FoundFastest = false; // one of Found reaches all Bounds
  uint64_t Values[MaxValues];
  unsigned Ready[MaxValues]; // the cycle in which each value is available
  unsigned Latency[unsigned(Op::AndN) + 1];
  unsigned MinLatency = ~0u;                // of all instructions with operands
  SmallVector<unsigned, MaxOutputs> Bounds; // earliest() for each target
  std::vector<SmallVector<unsigned, MaxOutputs>> FoundTimes; // for each target
  SmallVector<Instruction> Instructions;
  unsigned End[MaxValues + 1]; // End[N]: those that use only the first N values
  SmallVector<Instruction, MaxInstructions> Sequence;
};

class BruteForceSolver : public WindowSolver {
public:
  StringRef name() const override { return "brute-force"; }

  bool supports(const Dag &D, NodeId Id) const override {
    return isBitwise(D[Id].Opcode);
  }

  SmallVector<Rejection> check(const Window &W) const override {
    SmallVector<Rejection> Result;
    auto Limit = [&](RejectReason Reason, unsigned Actual, unsigned Limit) {
      if (Actual > Limit)
        Result.push_back({Reason, Actual, Limit});
    };
    Limit(RejectReason::TooManyInstructions, W.Current.Ops, MaxInstructions);
    Limit(RejectReason::TooManyInputs, W.NumInputs, MaxInputs);
    Limit(RejectReason::TooManyOutputs, W.Outputs.size(), MaxOutputs);
    if (!W.Width) // independent parts of a block
      Result.push_back({RejectReason::UnsupportedInstruction});
    return Result;
  }

  SolveResult solve(Window &W, uint64_t MaxSteps) const override {
    auto Input = [](uint32_t Key, unsigned) { return truthTableWord(Key, 0); };
    SmallVector<uint64_t> Tables, Targets;
    for (NodeId Output : W.Outputs) {
      Tables.push_back(evaluate(W.D, Output, 1, Input).front());
      if (!is_contained(Targets, Tables.back()))
        Targets.push_back(Tables.back());
    }

    Enumerator E(W, Targets, MaxSteps);
    const unsigned Ops = W.Current.Ops;
    const bool IsFastest =
        all_of(zip_equal(Tables, W.Current.Ready), [&](const auto &Pair) {
          return std::get<1>(Pair) <= E.earliest(std::get<0>(Pair));
        });
    if (IsFastest && W.MinOps == Ops)
      return {SolveStatus::Optimal, {}};

    SolveResult Result{SolveStatus::Improved, {}};
    for (unsigned Length = W.MinOps; Length < Ops; ++Length) {
      // A shorter version only helps if it is not slower.
      bool Complete = E.run(Length, /*FindFastest=*/true);
      Result.Steps = MaxSteps - E.stepsLeft();
      bool Improved = false;
      for (ArrayRef<Instruction> Sequence : E.Found) {
        Result.Candidates.push_back(build(W, Sequence, Tables));
        Improved |= cost(W.D, Result.Candidates.back(), W.Costs) < W.Current;
      }
      if (Improved)
        return Result;
      if (!Complete) {
        Result.Status = SolveStatus::OutOfBudget;
        return Result;
      }
    }

    bool Complete = Ops <= MaxEqualCostInstructions &&
                    E.run(Ops, /*FindFastest=*/!IsFastest);
    Result.Steps = MaxSteps - E.stepsLeft();
    Result.Status =
        Complete || IsFastest ? SolveStatus::Optimal : SolveStatus::Smallest;
    for (ArrayRef<Instruction> Sequence : E.Found) {
      Result.Candidates.push_back(build(W, Sequence, Tables));
      if (cost(W.D, Result.Candidates.back(), W.Costs) < W.Current)
        Result.Status = SolveStatus::Improved;
    }
    return Result;
  }

private:
  static SmallVector<NodeId> build(Window &W, ArrayRef<Instruction> Sequence,
                                   ArrayRef<uint64_t> Tables) {
    SmallVector<NodeId> Ids;
    DenseMap<uint64_t, NodeId> ByTable;
    auto Add = [&](NodeId Id) {
      Ids.push_back(Id);
      auto Input = [](uint32_t Key, unsigned) {
        return truthTableWord(Key, 0);
      };
      ByTable.try_emplace(evaluate(W.D, Id, 1, Input).front(), Id);
    };
    for (unsigned I = 0; I != W.NumInputs; ++I)
      Add(W.D.input(I, W.Width));
    for (const Instruction &I : Sequence)
      Add(hasOperands(I.Opcode) ? W.D.binary(I.Opcode, Ids[I.Lhs], Ids[I.Rhs])
                                : W.D.constant(I.Opcode, W.Width));
    SmallVector<NodeId> Outputs;
    for (uint64_t Table : Tables)
      Outputs.push_back(ByTable.lookup(Table));
    return Outputs;
  }
};

} // namespace

std::unique_ptr<WindowSolver> createBruteForceSolver() {
  return std::make_unique<BruteForceSolver>();
}

} // namespace superopt
