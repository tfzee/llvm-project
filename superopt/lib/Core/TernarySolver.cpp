// Finds the shortest logic with VPTERNLOG.
//
// There are 256 operations for every three values, far too many to try. But for
// given operands, at most one of them has the right result, and the truth table
// of that result says which. The same goes for the operand before it: the two
// other operands leave only a few possibilities for what it can be.

#include "superopt/Check.h"
#include "superopt/Window.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/bit.h"

using namespace llvm;

namespace superopt {

namespace {

constexpr unsigned MaxInputs = 6; // a truth table has to fit in 64 bits
constexpr unsigned MaxLength = 3;
constexpr unsigned MaxCandidates = 16;

/// A value with its truth table.
struct Value {
  uint64_t Table;
  NodeId Id;
};

class Search {
public:
  Search(Window &W, uint64_t MaxSteps) : D(W.D), StepsLeft(MaxSteps) {
    for (unsigned I = 0; I != W.NumInputs; ++I)
      Values.push_back({truthTableWord(I, 0), D.input(I, W.Width)});
    while (Values.size() < 3) // operands can be the same
      Values.push_back(Values.front());
    Target = evaluate(D, W.Outputs.front(), 1, [](uint32_t Key, unsigned) {
               return truthTableWord(Key, 0);
             }).front();
  }

  /// Finds everything with \p Length operations up to a limit. Returns false if
  /// the steps ran out.
  bool run(unsigned Length) {
    Found.clear();
    if (Length == 1)
      findLast();
    else if (Length == 2)
      findLastTwo();
    else
      findThree();
    return StepsLeft != 0;
  }

  uint64_t stepsLeft() const { return StepsLeft; }
  ArrayRef<NodeId> found() const { return Found; }

private:
  bool isDone() const {
    return StepsLeft == 0 || Found.size() >= MaxCandidates;
  }

  /// Calls \p Visit with all sets of three values.
  template <typename Function> void forEachTriple(Function Visit) {
    for (unsigned C = 2; C != Values.size(); ++C)
      for (unsigned B = 1; B != C; ++B)
        for (unsigned A = 0; A != B && !isDone(); ++A)
          Visit(Values[A], Values[B], Values[C]);
  }

  /// The table that computes \p Wanted from these values where \p Care is set,
  /// if there is one.
  static std::optional<uint8_t> tableFor(const Value &A, const Value &B,
                                         const Value &C, uint64_t Wanted,
                                         uint64_t Care) {
    uint8_t Table = 0;
    for (unsigned Row = 0; Row != 8; ++Row) {
      const uint64_t Here = Care & (Row & 4 ? A.Table : ~A.Table) &
                            (Row & 2 ? B.Table : ~B.Table) &
                            (Row & 1 ? C.Table : ~C.Table);
      if (const uint64_t Set = Wanted & Here) {
        if (Set != Here)
          return std::nullopt;
        Table |= 1u << Row;
      }
    }
    return Table;
  }

  void findLast() {
    forEachTriple([&](const Value &A, const Value &B, const Value &C) {
      --StepsLeft;
      if (const auto Table = tableFor(A, B, C, Target, ~uint64_t(0)))
        add(D.ternary(*Table, A.Id, B.Id, C.Id));
    });
  }

  void findLastTwo() {
    for (unsigned R = 1; R != Values.size(); ++R)
      for (unsigned L = 0; L != R && !isDone(); ++L)
        findOperand(Values[L], Values[R]);
  }

  /// Finds the third operand of a last operation with \p L and \p R.
  void findOperand(const Value &L, const Value &R) {
    // Where both are known, it can only make a difference if the result is not
    // the same everywhere. Then it is the result or its inverse. Nothing
    // changes if it is inverted as a whole, so start with the former.
    uint64_t Parts[4];
    unsigned NumParts = 0;
    for (unsigned I = 0; I != 4; ++I) {
      const uint64_t Here =
          (I & 2 ? L.Table : ~L.Table) & (I & 1 ? R.Table : ~R.Table);
      if ((Target & Here) != 0 && (Target & Here) != Here)
        Parts[NumParts++] = Here;
    }
    uint64_t Care = 0;
    for (uint64_t Part : ArrayRef(Parts, NumParts))
      Care |= Part;
    const unsigned NumVersions = NumParts ? 1u << (NumParts - 1) : 1;
    for (unsigned Version = 0; Version != NumVersions; ++Version) {
      uint64_t Wanted = Target & Care;
      for (unsigned I = 1; I < NumParts; ++I)
        if (Version >> (I - 1) & 1)
          Wanted ^= Parts[I];
      forEachTriple([&](const Value &A, const Value &B, const Value &C) {
        --StepsLeft;
        const auto Table = tableFor(A, B, C, Wanted, Care);
        if (!Table)
          return;
        const Value Third{evalTernary(*Table, A.Table, B.Table, C.Table),
                          D.ternary(*Table, A.Id, B.Id, C.Id)};
        if (const auto Last = tableFor(L, R, Third, Target, ~uint64_t(0)))
          add(D.ternary(*Last, L.Id, R.Id, Third.Id));
      });
    }
  }

  void findThree() {
    // Inverted values are as good.
    DenseSet<uint64_t> Seen = {0};
    const SmallVector<Value> Inputs(Values);
    for (unsigned C = 2; C != Inputs.size(); ++C)
      for (unsigned B = 1; B != C; ++B)
        for (unsigned A = 0; A != B; ++A)
          for (unsigned Table = 0; Table != 128; ++Table) {
            uint64_t First = evalTernary(Table, Inputs[A].Table,
                                         Inputs[B].Table, Inputs[C].Table);
            if (!Seen.insert(First & 1 ? ~First : First).second ||
                any_of(Inputs, [&](const Value &V) {
                  return V.Table == First || V.Table == ~First;
                }))
              continue;
            if (isDone())
              return;
            Values.push_back({First, D.ternary(Table, Inputs[A].Id,
                                               Inputs[B].Id, Inputs[C].Id)});
            findLastTwo();
            Values.pop_back();
          }
  }

  void add(NodeId Id) {
    if (!is_contained(Found, Id))
      Found.push_back(Id);
  }

  Dag &D;
  SmallVector<Value> Values;
  uint64_t Target;
  uint64_t StepsLeft;
  SmallVector<NodeId> Found;
};

class TernarySolver : public WindowSolver {
public:
  StringRef name() const override { return "ternary"; }

  bool supports(const Dag &D, NodeId Id) const override {
    return isLogic(D[Id].Opcode) && D[Id].Width >= 128;
  }

  SmallVector<Rejection> check(const Window &W) const override {
    SmallVector<Rejection> Result;
    auto Limit = [&](RejectReason Reason, unsigned Actual, unsigned Limit) {
      if (Actual > Limit)
        Result.push_back({Reason, Actual, Limit});
    };
    constexpr unsigned MaxInstructions = 8;
    Limit(RejectReason::TooManyInstructions, W.Current.Ops, MaxInstructions);
    Limit(RejectReason::TooManyInputs, W.NumInputs, MaxInputs);
    Limit(RejectReason::TooManyOutputs, W.Outputs.size(), 1);
    if (!W.Width || W.NumInputs == 0)
      Result.push_back({RejectReason::UnsupportedInstruction});
    return Result;
  }

  SolveResult solve(Window &W, uint64_t MaxSteps) const override {
    Search S(W, MaxSteps);
    const unsigned Ops = W.Current.Ops;
    SolveResult Result{SolveStatus::Improved, {}};
    for (unsigned Length = std::max(1u, W.MinOps);
         Length < Ops && Length <= MaxLength; ++Length) {
      const bool IsComplete = S.run(Length);
      Result.Steps = MaxSteps - S.stepsLeft();
      bool IsImproved = false;
      for (NodeId Id : S.found()) {
        Result.Candidates.push_back({Id});
        IsImproved |= cost(W.D, {Id}, W.Costs) < W.Current;
      }
      if (IsImproved)
        return Result;
      if (!IsComplete) {
        Result.Status = SolveStatus::OutOfBudget;
        return Result;
      }
    }
    Result.Status =
        Ops <= MaxLength + 1 ? SolveStatus::Smallest : SolveStatus::NotFound;
    Result.IsTimeless = Result.Candidates.empty();
    return Result;
  }
};

} // namespace

std::unique_ptr<WindowSolver> createTernarySolver() {
  return std::make_unique<TernarySolver>();
}

} // namespace superopt
