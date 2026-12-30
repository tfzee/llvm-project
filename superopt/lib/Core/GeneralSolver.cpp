// Finds short sequences of any supported operations with one result.
//
// A value is described by what it is for some samples of the inputs. The search
// works from both ends. Forwards, it computes what one or two operations make
// of the inputs, the constants and other values of the window. Backwards, it
// works out what an operand of the last operation has to be if the other one is
// known: a goal, in which some bits may not matter. A sequence is found where a
// value reaches a goal, or where a constant takes it there.
//
// What works for all samples is only a guess. If the proof fails, its
// counterexample becomes a new sample and the search starts again.
//
// Nothing in here is about a certain operation: that is in Vectors.cpp.

#include "Vectors.h"
#include "superopt/Check.h"
#include "superopt/Window.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/Hashing.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/Sequence.h"
#include "llvm/ADT/SmallVectorExtras.h"
#include "llvm/Support/Allocator.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/xxhash.h"
#include <cstring>
#include <random>

using namespace llvm;

namespace superopt {

namespace {

constexpr unsigned MaxInstructions = 8; // of the window
constexpr unsigned MaxInputs = 4;
constexpr unsigned MaxLength = 4; // of new code, without a test or move-mask
/// Up to this length, elements can have other sizes than those of the window.
constexpr unsigned LengthForAllSizes = 2;
constexpr unsigned MaxRounds = 64; // with another counterexample each
/// With the same operations and other constants.
constexpr unsigned MaxRoundsOfShape = 12;
constexpr unsigned MaxUnproved = 4;
constexpr unsigned MaxCandidates = 4;
constexpr unsigned NumSamples = 32;
/// Most wrong values are already wrong for the first samples.
constexpr unsigned FirstSamples = 4;
constexpr size_t MaxValues = 1 << 14; // to keep, for each number of operations
constexpr size_t MaxGoals = 1 << 17;

/// A value that we can compute.
struct Known {
  const uint8_t *Bits;
  Node N;                   // without operands
  const Known *Operands[3]; // null for a value of the window
  NodeId Id;                // of a value of the window
  unsigned Ops;

  bool isOfWindow() const { return !Operands[0]; }
};

/// What a value has to be, so that the operations after it give the output.
struct Goal {
  Wanted Bits;
  bool IsOpen;       // no bit is needed; the operations after it have to decide
  bool IsWhole;      // all bits at the start of the first sample are needed
  bool IsKnownFirst; // the first samples need some bits
  unsigned Ops;      // all of them, with those for other operands
  // The next operation. It has no operands, and Operands has null for this one.
  Node N;
  const Known *Operands[3];
  const Goal *Next; // null for the output
};

/// The size of the pieces that a shuffle moves, in bytes.
unsigned granularity(const Node &N) {
  unsigned Size = 8;
  auto MovesWhole = [&](unsigned First) {
    const unsigned Source = N.Mask[First];
    return all_of(seq(Size),
                  [&](unsigned I) {
                    return N.Mask[First + I] ==
                           (Source == ZeroByte ? ZeroByte : Source + I);
                  }) &&
           (Source == ZeroByte || Source % Size == 0);
  };
  while (Size > 1 && !all_of(seq(N.Width / 8 / Size),
                             [&](unsigned I) { return MovesWhole(I * Size); }))
    Size /= 2;
  return Size;
}

/// All operations of a window, operands first.
SmallVector<NodeId> members(const Window &W) {
  SmallVector<NodeId> Result = W.D.reachable(W.Outputs.front());
  erase_if(Result, [&](NodeId Id) { return !hasOperands(W.D[Id].Opcode); });
  return Result;
}

bool hasOneOperand(const Node &N) {
  return isShift(N.Opcode) || N.Opcode == Op::Absolute ||
         (N.Opcode == Op::Shuffle && N.Lhs == N.Rhs);
}
unsigned numOperands(const Node &N) {
  return hasThird(N.Opcode) ? 3 : hasOneOperand(N) ? 1 : 2;
}

/// The operations of the target, by what the search does with them. Operands
/// are 0 and 1, or both 0 if there is only one.
struct Instructions {
  SmallVector<Node, 0> Elements; // without shuffles
  SmallVector<Node, 0> Shuffles; // all fixed ones
  SmallVector<Node, 0> Unpacks;  // those that combine halves of two registers
};

class Search {
public:
  Search(Window &W, const Instructions &Target, uint64_t MaxSteps)
      : W(W), D(W.D), Output(W.Outputs.front()), Members(members(W)),
        Width(D[Members.front()].SourceBytes
                  ? D[Members.front()].SourceBytes * 8
                  : D[Members.front()].Width),
        Register(Width / 8), Target(Target), StepsLeft(MaxSteps) {
    for (NodeId Id : D.reachable(Output))
      if (!hasOperands(D[Id].Opcode))
        Leaves.push_back(Id);
    makeSamples();
  }

  SolveResult run() {
    const Node Last = D[Output]; // by value, because D changes
    const bool HasTop = leavesVectors(Last.Opcode);
    const bool SavesConstants = W.Current.Constants != 0;
    // As many operations as now are only better with fewer constants.
    // With mask registers, some are a part of others.
    const bool CanFold = W.Costs.Masks && any_of(Members, [&](NodeId Id) {
                           return isCompare(D[Id].Opcode) ||
                                  D[Id].Opcode == Op::Blend ||
                                  !W.Costs.Masks.Inputs.empty();
                         });
    unsigned End = std::min<unsigned>(
        Members.size() + (SavesConstants || CanFold), MaxLength + HasTop + 1);
    auto Run = [&](unsigned Length, bool AllSizes, bool IsFull) {
      if (Length >= End || GaveUp)
        return;
      do {
        NeedsRestart = false;
        chooseOperations(AllSizes);
        prepare(Last);
        if (IsFull)
          search(Length - HasTop);
        else
          extendWindow(Length - HasTop);
      } while (NeedsRestart);
      if (EndOfSearch) {
        End = Length;
        EndOfSearch.reset();
      }
    };
    // First, for every length, one new operation on what the window has. If
    // that finds something, there can still be shorter code.
    const unsigned First = HasTop, LastOfAllSizes = HasTop + LengthForAllSizes;
    for (unsigned Length = First; Length < End; ++Length)
      Run(Length, /*AllSizes=*/Length <= LastOfAllSizes, /*IsFull=*/false);
    for (unsigned Length = First + 2; Length < End; ++Length) {
      Run(Length, /*AllSizes=*/false, /*IsFull=*/true);
      if (Length <= LastOfAllSizes)
        Run(Length, /*AllSizes=*/true, /*IsFull=*/true);
    }
    Result.Steps = StepsUsed;
    Result.Status = FoundCheaper ? SolveStatus::Improved
                    : GaveUp     ? SolveStatus::OutOfBudget
                                 : SolveStatus::NotFound;
    Result.IsTimeless = Result.Candidates.empty() && !DependsOnTime;
    return std::move(Result);
  }

private:
  /// Whether to stop looking for code of the current length.
  bool isDone() const {
    return GaveUp || NeedsRestart || (EndOfSearch && StepsUsed >= *EndOfSearch);
  }

  /// A step is one operation on one word, as for the other solvers.
  void countWords(uint64_t Number) {
    StepsUsed += Number;
    if (StepsUsed > StepsLeft)
      GaveUp = true;
  }
  /// Counts operations on the first samples, or similar work.
  void countSteps(uint64_t Number) { countWords(8 * Number); }

  // Operations.

  void chooseOperations(bool AllSizes) {
    for (auto *List : {&Binary, &Moves, &Shifts, &LastShuffles})
      List->clear();
    // Elements as large as those of the window, or any others.
    SmallVector<unsigned, 4> Sizes;
    auto AddSize = [&](unsigned Size) {
      if (Size && !is_contained(Sizes, Size))
        Sizes.push_back(Size);
    };
    DenseSet<unsigned> Amounts;
    for (NodeId Id : Members) {
      const Node &N = D[Id];
      AddSize(N.Opcode == Op::Shuffle        ? granularity(N)
              : N.Opcode == Op::ShuffleBytes ? 1
                                             : N.ElementBytes);
      if (N.Opcode == Op::MultiplyAddWords)
        AddSize(2);
      if (N.Opcode == Op::MultiplyAddBytes)
        AddSize(1);
      if (N.Opcode == Op::MultiplyHalves)
        AddSize(4);
      if (isPack(N.Opcode))
        AddSize(N.ElementBytes / 2);
      if (isShift(N.Opcode)) {
        Amounts.insert(N.Amount);
        Amounts.insert(N.ElementBytes * 8 - N.Amount);
      }
    }
    if (Sizes.empty() || AllSizes)
      Sizes = {1, 2, 4, 8};

    bool CanRotate = false;
    for (const Node &N : Target.Elements)
      if (N.Opcode == Op::RotateLeft)
        CanRotate |= N.Width == Width;
      else if (N.Width == Width &&
               (!N.ElementBytes || is_contained(Sizes, N.ElementBytes) ||
                // One of its operands is a constant or in smaller elements.
                (isMultiply(N.Opcode) &&
                 (N.Opcode != Op::MultiplyLow || N.ElementBytes == 2)) ||
                hasPositions(N.Opcode)))
        (hasOneOperand(N) ? Moves : Binary).push_back(N);
    // Shuffles that show up everywhere, and those of the window. All others can
    // only be the last operation.
    auto AddShuffle = [&](const Node &N) {
      if (none_of(Moves, [&](const Node &O) {
            return O.Opcode == Op::Shuffle && O.Mask == N.Mask;
          }))
        Moves.push_back(N);
    };
    for (NodeId Id : Members)
      if (Node N = D[Id]; N.Opcode == Op::Shuffle) {
        N.Rhs = N.Lhs != N.Rhs;
        N.Lhs = 0;
        AddShuffle(N);
      }
    for (const Node &N : Target.Unpacks)
      if (N.Width == Width && is_contained(Sizes, granularity(N)))
        AddShuffle(N);
    for (const Node &N : Target.Shuffles)
      if (N.Width == Width)
        LastShuffles.push_back(N);
    for (unsigned Size : {2, 4, 8}) {
      if (!is_contained(Sizes, Size))
        continue;
      const unsigned Bits = Size * 8;
      for (Op O : {Op::ShiftLeft, Op::ShiftRight, Op::ShiftRightSigned,
                   Op::RotateLeft}) {
        if (O == Op::ShiftRightSigned && Size == 8)
          continue;
        // Only where the window has shifts already.
        if (O == Op::RotateLeft && (!CanRotate || Size == 2 || Amounts.empty()))
          continue;
        Node N{O, uint16_t(Width), 0, 0, uint8_t(Size)};
        if (O != Op::RotateLeft)
          Shifts.push_back(N);
        for (unsigned Amount = 1; Amount != Bits; ++Amount) {
          if (Amount % 8 && Amount != Bits - 1 && !Amounts.contains(Amount))
            continue;
          N.Amount = Amount;
          Moves.push_back(N);
        }
      }
    }
  }

  // Samples.

  unsigned numBytes() const { return Samples.front().size(); }
  unsigned firstBytes() const {
    return std::min(FirstSamples * Register, numBytes());
  }

  /// Random numbers hardly ever show what happens around the constants of a
  /// window, or what a comparison does.
  void makeSamples() {
    std::array<std::vector<uint64_t>, 9> Special; // by element size
    for (unsigned Size : {1, 2, 4, 8}) {
      const uint64_t Mask = maskTrailingOnes<uint64_t>(Size * 8);
      SmallVector<uint64_t> Numbers = {0, uint64_t(1) << (Size * 8 - 1)};
      for (NodeId Id : Leaves) {
        if (D[Id].Opcode != Op::Const)
          continue;
        const ByteValue Value = constantValue(D[Id]);
        for (unsigned Byte = 0; Byte != Register; Byte += Size) {
          uint64_t Number = 0;
          std::memcpy(&Number, &Value[Byte], Size);
          Numbers.push_back(Number);
        }
      }
      sort(Numbers);
      Numbers.erase(unique(Numbers), Numbers.end());
      if (Numbers.size() > 12)
        Numbers.truncate(12);
      std::vector<uint64_t> &All = Special[Size];
      for (uint64_t A : Numbers)
        for (uint64_t B : Numbers)
          for (uint64_t Number : {A ^ B, A + B, A - B})
            for (uint64_t Close : {Number, Number + 1, Number - 1})
              All.push_back(Close & Mask);
      sort(All);
      All.erase(unique(All), All.end());
    }
    Samples.assign(W.NumInputs, {});
    for (unsigned Sample = 0; Sample != NumSamples; ++Sample) {
      const unsigned Size = 1 << Random() % 4;
      for (unsigned Input = 0; Input != W.NumInputs; ++Input)
        for (unsigned Byte = 0; Byte != Register; Byte += Size) {
          const unsigned Kind = Random() % 16;
          uint64_t Element = Random();
          // The first samples are random: that tells most values apart.
          if (Sample >= 2) {
            if (Kind < 8)
              Element = Special[Size][Element % Special[Size].size()];
            else if (Kind < 10) // a small number, also in parts of the element
              Element &= 0x0f0f0f0f0f0f0f0f;
            else if (Kind < 12)
              Element &= 0x00ff00ff00ff00ff << 8 * (Element >> 63);
            else if (Kind < 14 && Input) // nearly the same as another input
              std::memcpy(&Element,
                          &Samples[Element % Input][Sample * Register + Byte],
                          Size);
            if (Kind == 13)
              Element ^= uint64_t(1) << Random() % (Size * 8);
          }
          uint8_t Bytes[8];
          std::memcpy(Bytes, &Element, 8);
          Samples[Input].append(Bytes, Bytes + Size);
        }
      for (unsigned Input = 0; Input != W.NumInputs; ++Input)
        applyFacts(Input, MutableArrayRef(Samples[Input]).take_back(Register));
    }
  }

  /// Gives the bits of \p Value, which is for \p Input, what is known about
  /// them.
  void applyFacts(unsigned Input, MutableArrayRef<uint8_t> Value) const {
    const BitFacts *Facts = D.facts(Input);
    if (!Facts)
      return;
    for (unsigned I = 0; I != Width; ++I) {
      const unsigned Same = Facts->Same[I];
      const bool Bit =
          Same == BitFacts::One ||
          (Same != BitFacts::Zero && Value[Same / 8] >> Same % 8 & 1);
      Value[I / 8] = (Value[I / 8] & ~(1u << I % 8)) | unsigned(Bit) << I % 8;
    }
  }

  void addSample(const DenseMap<uint32_t, ByteValue> &Inputs) {
    // Most counterexamples only use the first 8 bytes. Similar numbers in the
    // others show more of what is around them.
    const bool HasSpace = all_of(Inputs, [&](const auto &Input) {
      return all_of(seq(8u, Register),
                    [&](unsigned I) { return Input.second[I] == 0; });
    });
    for (auto [Input, Values] : enumerate(Samples)) {
      ByteValue Value = Inputs.lookup(Input);
      for (unsigned First = 8; HasSpace && First != Register; First += 8) {
        uint64_t Word;
        std::memcpy(&Word, Value.data(), 8);
        const unsigned Shift = Random() % 64;
        switch (Random() % 4) {
        case 0:
          break;
        case 1:
          Word ^= uint64_t(1) << Shift;
          break;
        case 2:
          Word += uint64_t(1) << Shift / 8 * 8;
          break;
        case 3:
          Word -= uint64_t(1) << Shift / 8 * 8;
          break;
        }
        std::memcpy(&Value[First], &Word, 8);
      }
      applyFacts(Input, Value);
      // Behind the first ones, so that it is compared early.
      Values.insert(Values.begin() + 2 * Register, Value.begin(),
                    Value.begin() + Register);
    }
  }

  // Values and goals.

  uint8_t *newBytes(unsigned Bytes) { return Memory.Allocate<uint8_t>(Bytes); }

  using Operands = std::array<const uint8_t *, 3>;
  static Operands bitsOf(const Known *const (&Values)[3]) {
    Operands Result = {};
    for (auto [Bits, V] : zip_equal(Result, Values))
      Bits = V ? V->Bits : nullptr;
    return Result;
  }
  static ArrayRef<const uint8_t *> used(const Node &N, const Operands &O) {
    return ArrayRef(O).take_front(numOperands(N));
  }

  /// Everything the search starts with.
  void prepare(const Node &Last) {
    Memory.Reset();
    Values.assign(MaxLength + 1, {});
    Goals.assign(MaxLength + 1, {});
    SeenValues.clear();
    for (auto &S : Scratch)
      S.resize_for_overwrite(numBytes());
    const unsigned Bytes = numBytes();

    DenseMap<NodeId, const uint8_t *> Bits;
    for (NodeId Id : D.reachable(Output)) {
      const Node &N = D[Id];
      if (Id == Output && leavesVectors(N.Opcode))
        continue;
      uint8_t *Out = newBytes(Bytes);
      Bits[Id] = Out;
      if (N.Opcode == Op::Input) {
        std::memcpy(Out, Samples[N.Lhs].data(), Bytes);
      } else if (isConstant(N.Opcode)) {
        const ByteValue Value = constantValue(N);
        for (unsigned First = 0; First != Bytes; First += Register)
          std::memcpy(Out + First, Value.data(), Register);
      } else {
        const Operands O = {Bits.lookup(N.Lhs), Bits.lookup(N.Rhs),
                            hasThird(N.Opcode) ? Bits.lookup(N.Third)
                                               : nullptr};
        applyOperation(N, used(N, O), Out, Bytes);
      }
    }

    // Of equal values, only the one with the fewest operations matters.
    auto Add = [&](NodeId Id, const uint8_t *Value, unsigned Ops) {
      if (Ops <= MaxLength && isNew(Value, Ops))
        Values[Ops].push_back(new (Memory.Allocate<Known>())
                                  Known{Value, D[Id], {}, Id, Ops});
    };
    for (NodeId Id : Leaves)
      Add(Id, Bits.lookup(Id), 0);
    // Not of the window, but nearly free. The cost knows.
    for (Op O : {Op::Zero, Op::Ones}) {
      uint8_t *Out = newBytes(Bytes);
      std::memset(Out, O == Op::Zero ? 0 : 0xff, Bytes);
      Add(D.constant(O, Width), Out, 0);
    }
    SmallVector<std::pair<unsigned, NodeId>> Computed; // by operations
    for (NodeId Id : Members)
      if (Id != Output)
        Computed.push_back({count_if(D.reachable(Id),
                                     [&](NodeId Part) {
                                       return hasOperands(D[Part].Opcode) &&
                                              isInstruction(D[Part]);
                                     }),
                            Id});
    sort(Computed);
    for (auto [Ops, Id] : Computed)
      Add(Id, Bits.lookup(Id), Ops);

    // The output, or what the operand of a final operation that leaves the
    // vector registers has to be. For a test, this asks for the same signs or
    // bits in every element, and not only for the same flag.
    uint8_t *Care = newBytes(Bytes), *Value = newBytes(Bytes);
    if (Last.Opcode == Op::ExtractScalar) {
      const uint8_t *L = Bits.lookup(Last.Lhs);
      for (unsigned I = 0; I != Bytes; ++I) {
        Care[I] = I % Register / Last.ElementBytes == Last.Lane ? 0xff : 0;
        Value[I] = Care[I] & L[I];
      }
    } else if (!leavesVectors(Last.Opcode)) {
      std::memset(Care, 0xff, Bytes);
      std::memcpy(Value, Bits.lookup(Output), Bytes);
    } else {
      const uint8_t *L = Bits.lookup(Last.Lhs), *R = Bits.lookup(Last.Rhs);
      const unsigned Size = Last.ElementBytes;
      for (unsigned I = 0; I != Bytes; ++I) {
        Care[I] = Size == 0 ? 0xff : I % Size == Size - 1 ? 0x80 : 0;
        const uint8_t Lhs = Last.Opcode == Op::TestCarry ? ~L[I] : L[I];
        Value[I] = Care[I] & Lhs & R[I];
      }
    }
    addGoal(0, Goal{{Care, Value}, false, false, false, 0, {}, {}, nullptr});
    TopOp = Last;
  }

  /// Whether nothing with as few operations has the value \p Bits. A collision
  /// only hides one of many candidates.
  bool isNew(const uint8_t *Bits, unsigned Ops) {
    const uint64_t Hash = xxh3_64bits(ArrayRef(Bits, numBytes())) >> 1;
    auto [It, Inserted] = SeenValues.try_emplace(Hash, Ops);
    if (!Inserted && It->second <= Ops)
      return false;
    It->second = Ops;
    return true;
  }

  void addGoal(unsigned Ops, Goal G) {
    const ArrayRef<uint8_t> Care(G.Bits.Care, numBytes());
    G.IsOpen = all_of(Care, [](uint8_t Byte) { return Byte == 0; });
    G.IsWhole =
        all_of(Care.take_front(16), [](uint8_t B) { return B == 0xff; });
    G.IsKnownFirst = any_of(Care.take_front(firstBytes()),
                            [](uint8_t Byte) { return Byte != 0; });
    G.Ops = Ops;
    Goals[Ops].push_back(new (Memory.Allocate<Goal>()) Goal(G));
  }

  /// Whether \p Bits is what \p G needs, in the first \p Bytes bytes and only
  /// as far as the bits tell.
  static bool fits(const Wanted &G, const uint8_t *Bits, unsigned Bytes) {
    for (unsigned First = 0; First != Bytes; First += 16) {
      uint64_t Wrong = 0;
      for (unsigned I = First; I != First + 16; I += 8) {
        uint64_t C, V, B;
        std::memcpy(&C, G.Care + I, 8);
        std::memcpy(&V, G.Value + I, 8);
        std::memcpy(&B, Bits + I, 8);
        Wrong |= (B ^ V) & C;
      }
      if (Wrong)
        return false;
    }
    return true;
  }

  /// Whether \p Bits leads to the output.
  bool reaches(const Goal &G, const uint8_t *Bits) {
    const unsigned Bytes = numBytes(), First = firstBytes();
    if (!fits(G.Bits, Bits, First) || !fits(G.Bits, Bits, Bytes))
      return false;
    if (!G.Next)
      return true;
    // What a goal needs is not always enough.
    SmallVector<uint8_t, 2048> Buffers[2];
    Buffers[0].resize_for_overwrite(Bytes);
    Buffers[1].resize_for_overwrite(Bytes);
    unsigned Current = 0;
    for (const Goal *P = &G; P->Next; P = P->Next) {
      Operands O = bitsOf(P->Operands);
      for (unsigned I = 0; I != numOperands(P->N); ++I)
        if (!O[I])
          O[I] = Bits;
      uint8_t *Out = Buffers[Current].data();
      Current ^= 1;
      applyOperation(P->N, used(P->N, O), Out, First);
      if (!fits(P->Next->Bits, Out, First))
        return false;
      applyOperation(P->N, used(P->N, O), Out, Bytes);
      if (!fits(P->Next->Bits, Out, Bytes))
        return false;
      Bits = Out;
    }
    return true;
  }

  // Building code.

  NodeId build(const Known &V) {
    if (V.isOfWindow())
      return V.Id;
    return build(V.N, V.Operands, std::nullopt);
  }
  /// The operation \p N. \p Hole is the operand that is null in \p Values.
  NodeId build(Node N, const Known *const (&Values)[3],
               std::optional<NodeId> Hole) {
    NodeId Ids[3] = {};
    for (unsigned I = 0; I != numOperands(N); ++I)
      Ids[I] = Values[I] ? build(*Values[I]) : *Hole;
    if (numOperands(N) == 1)
      Ids[1] = Ids[0];
    return buildNode(N, Ids[0], Ids[1], Ids[2]);
  }
  NodeId buildNode(Node N, NodeId Lhs, NodeId Rhs, NodeId Third = 0) {
    if (isShift(N.Opcode))
      return D.shift(N.Opcode, N.ElementBytes, N.Amount, Lhs);
    N.Lhs = 0;
    N.Rhs = 1;
    N.Third = 2;
    const NodeId Ids[] = {Lhs, Rhs, Third};
    return D.withOperands(N, [&](uint32_t I) { return Ids[I]; });
  }

  /// The whole code for the value \p Id, which reaches \p G.
  void found(const Goal &G, NodeId Id) {
    for (const Goal *P = &G; P->Next; P = P->Next)
      Id = build(P->N, P->Operands, Id);
    if (TopOp.Opcode == Op::MoveMask)
      Id = D.moveMask(TopOp.ElementBytes, Id);
    else if (TopOp.Opcode == Op::ExtractScalar)
      Id = D.extract(TopOp.ElementBytes, TopOp.Lane, Id);
    else if (isTest(TopOp.Opcode))
      Id = D.test(Op::TestZero, TopOp.ElementBytes, Id, Id);
    tryCandidate(Id);
  }

  // The search.

  /// Tries one operation on what the window has, with \p Length operations in
  /// total. That is cheap, because the window has few values.
  void extendWindow(unsigned Length) {
    if (Length == 0)
      return matchValues(0, 0);
    solveConstants(Length - 1, 0, /*OfWindow=*/true);
    shuffleLast(Length, /*OfWindow=*/true);
    makeGoals(1);
    matchValues(Length - 1, 1);
  }

  /// Tries everything with \p Length operations, except for that.
  void search(unsigned Length) {
    if (Length < 2)
      return;
    for (unsigned Ops = 1; Ops < Length && !isDone(); ++Ops) {
      makeGoals(Ops);
      matchValues(Length - Ops, Ops);
      solveConstants(Length - 1 - Ops, Ops, /*OfWindow=*/true);
    }
    if (isDone())
      return;

    // The same with one or two values that we compute.
    makeValues();
    if (Length == 2) {
      matchValues(1, 1);
      solveConstants(1, 0, /*OfWindow=*/false);
      shuffleLast(Length, /*OfWindow=*/false);
      return;
    }
    makeGoalsWithComputed();
    if (Length == 3) {
      matchValues(1, 2);
      matchShared();
    }
    matchComputedTwice(Length - 2);
    if (Length == 3)
      solveConstants(0, 2, /*OfWindow=*/true, FirstComputedGoal);
    solveConstants(1, Length - 2, /*OfWindow=*/false);
  }

  /// Calls \p F with every operation on known values, of which at least one is
  /// from \p First and all others are from the window.
  template <typename Function>
  void forOperations(ArrayRef<const Known *> First, Function F) {
    const ArrayRef<const Known *> Leaves = Values[0];
    auto IsVariable = [](const Known *V) {
      return !(V->isOfWindow() && isConstant(V->N.Opcode));
    };
    for (auto [I, V] : enumerate(First)) {
      if (IsVariable(V))
        for (const Node &N : Moves)
          if (numOperands(N) == 1)
            F(N, V, nullptr);
      for (auto [J, Other] : enumerate(Leaves)) {
        if (!IsVariable(V) && !IsVariable(Other))
          continue;
        const bool IsLeaf = V->Ops == 0;
        for (ArrayRef<Node> List : {ArrayRef(Binary), ArrayRef(Moves)})
          for (const Node &N : List) {
            if (numOperands(N) != 2)
              continue;
            if (V == Other && !isPack(N.Opcode))
              continue; // only a pack makes something new of that
            if (IsLeaf && isCommutative(N.Opcode) && I > J)
              continue; // leaves are in both lists
            F(N, V, Other);
            if (!IsLeaf && !isCommutative(N.Opcode))
              F(N, Other, V);
          }
      }
      if (isDone())
        return;
    }
  }

  /// Computes everything that one operation makes of the leaves.
  void makeValues() {
    const unsigned Bytes = numBytes();
    uint8_t *Out = newBytes(Bytes);
    forOperations(
        Values[0], [&](const Node &N, const Known *L, const Known *R) {
          if (Values[1].size() >= MaxValues)
            return;
          const uint8_t *O[] = {L->Bits, R ? R->Bits : nullptr};
          applyOperation(N, ArrayRef(O).take_front(numOperands(N)), Out, Bytes);
          countSteps(Bytes / firstBytes());
          if (!isNew(Out, 1))
            return;
          Values[1].push_back(new (Memory.Allocate<Known>())
                                  Known{Out, N, {L, R}, 0, 1});
          Out = newBytes(Bytes);
        });
  }

  /// Adds all goals before the operation \p N that leads to \p G, with \p V as
  /// one of the operands.
  void addGoals(unsigned Ops, const Goal &G, const Node &N, const Known *V) {
    const unsigned Bytes = numBytes();
    const unsigned Number = numOperands(N);
    for (unsigned Slot = 0; Slot != Number; ++Slot) {
      if (Number == 2 && Slot == 1 && isCommutative(N.Opcode))
        continue;
      if (Goals[Ops].size() >= MaxGoals || isDone())
        return;
      Goal New{{}, false, false, false, Ops, N, {}, &G};
      if (Number == 2)
        New.Operands[1 - Slot] = V;
      const Operands O = bitsOf(New.Operands);
      uint8_t *Care = Scratch[0].data(), *Value = Scratch[1].data();
      countSteps(1);
      if (!invertOperation(N, Slot, used(N, O), G.Bits, Care, Value, Bytes))
        continue;
      countSteps(Bytes / firstBytes());
      uint8_t *Copy = newBytes(2 * Bytes);
      std::memcpy(Copy, Care, Bytes);
      std::memcpy(Copy + Bytes, Value, Bytes);
      New.Bits = {Copy, Copy + Bytes};
      addGoal(Ops, New);
    }
  }

  void addBlendGoals(unsigned Ops, const Goal &G, const Node &N) {
    const unsigned Bytes = numBytes();
    for (unsigned Slot = 0; Slot != 3; ++Slot)
      for (const Known *A : Values[0])
        for (const Known *B : Values[0]) {
          if (A == B || Goals[Ops].size() >= MaxGoals || isDone())
            continue;
          // A selector has to vary.
          if (Slot != 2 && B->isOfWindow() && isConstant(B->N.Opcode))
            continue;
          Goal New{{}, false, false, false, Ops, N, {}, &G};
          New.Operands[Slot == 0] = A;
          New.Operands[Slot == 2 ? 1 : 2] = B;
          const Operands O = bitsOf(New.Operands);
          countSteps(1);
          if (!invertOperation(N, Slot, used(N, O), G.Bits, Scratch[0].data(),
                               Scratch[1].data(), Bytes))
            continue;
          uint8_t *Copy = newBytes(2 * Bytes);
          std::memcpy(Copy, Scratch[0].data(), Bytes);
          std::memcpy(Copy + Bytes, Scratch[1].data(), Bytes);
          New.Bits = {Copy, Copy + Bytes};
          addGoal(Ops, New);
        }
  }

  /// Makes the goals that take \p Ops operations to the output, with other
  /// operands from the window.
  void makeGoals(unsigned Ops) {
    for (unsigned OtherOps = 0; OtherOps < Ops; ++OtherOps) {
      const unsigned Before = Ops - 1 - OtherOps;
      for (const Goal *G : Goals[Before]) {
        if (G->IsOpen)
          continue;
        for (const Known *V : Values[OtherOps]) {
          if (OtherOps && !V->isOfWindow())
            continue; // see makeGoalsWithComputed()
          for (ArrayRef<Node> List : {ArrayRef(Binary), ArrayRef(Moves)})
            for (const Node &N : List)
              if (numOperands(N) == 2)
                addGoals(Ops, *G, N, V);
        }
        if (OtherOps)
          continue;
        for (const Node &N : Moves)
          if (numOperands(N) == 1)
            addGoals(Ops, *G, N, nullptr);
        for (const Node &N : Binary)
          if (N.Opcode == Op::Blend)
            addBlendGoals(Ops, *G, N);
        if (isDone())
          return;
      }
    }
  }

  /// Goals of two operations: the last one has a value that we computed.
  void makeGoalsWithComputed() {
    FirstComputedGoal = Goals[2].size();
    const Goal &G = *Goals[0].front();
    for (const Known *V : Values[1]) {
      if (V->isOfWindow())
        continue;
      for (ArrayRef<Node> List : {ArrayRef(Binary), ArrayRef(Moves)})
        for (const Node &N : List)
          if (numOperands(N) == 2)
            addGoals(2, G, N, V);
      if (isDone())
        return;
    }
  }

  static uint64_t firstWord(const uint8_t *Bits) {
    uint64_t Result;
    std::memcpy(&Result, Bits, 8);
    return Result;
  }

  /// DenseMap needs two keys for itself.
  static bool isKey(uint64_t Word) { return Word < ~uint64_t(0) - 1; }

  /// Goals that can be compared with a value quickly.
  struct GoalIndex {
    DenseMap<uint64_t, SmallVector<const Goal *, 1>> Whole; // by first word
    std::vector<uint64_t> Care, Value; // the first word of all others
    std::vector<const Goal *> Others;

    GoalIndex(ArrayRef<const Goal *> Goals) {
      for (const Goal *G : Goals) {
        const uint64_t C = firstWord(G->Bits.Care),
                       V = firstWord(G->Bits.Value);
        if (G->IsWhole && isKey(V)) {
          Whole[V].push_back(G);
          continue;
        }
        Care.push_back(C);
        Value.push_back(V);
        Others.push_back(G);
      }
    }
    template <typename Function>
    void forMatches(const uint8_t *Bits, Function F) const {
      const uint64_t Word = firstWord(Bits);
      if (isKey(Word))
        if (auto It = Whole.find(Word); It != Whole.end())
          for (const Goal *G : It->second)
            F(*G);
      const size_t Size = Others.size();
      constexpr size_t Step = 16;
      for (size_t First = 0; First < Size; First += Step) {
        const size_t End = std::min(First + Step, Size);
        unsigned Matches = 0;
        for (size_t I = First; I != End; ++I)
          Matches |= unsigned(((Word ^ Value[I]) & Care[I]) == 0)
                     << (I - First);
        for (; Matches; Matches &= Matches - 1)
          F(*Others[First + countr_zero(Matches)]);
      }
    }
    uint64_t steps() const { return 1 + Others.size() / 32; }
  };

  /// Compares all values of \p Ops operations with goals of \p GoalOps.
  void matchValues(unsigned Ops, unsigned GoalOps) {
    if (isDone())
      return;
    const GoalIndex Index(Goals[GoalOps]);
    for (const Known *V : Values[Ops]) {
      countSteps(Index.steps());
      Index.forMatches(V->Bits, [&](const Goal &G) {
        if (isDone())
          return;
        countSteps(1);
        if (reaches(G, V->Bits))
          found(G, build(*V));
      });
      if (isDone())
        return;
    }
  }

  /// Applies the operation, and compares the result with \p Index.
  void tryOperation(const Node &N, const Known *L, const Known *R,
                    const GoalIndex &Index) {
    const uint8_t *O[] = {L->Bits, R ? R->Bits : nullptr};
    const ArrayRef<const uint8_t *> Used =
        ArrayRef(O).take_front(numOperands(N));
    alignas(32) uint8_t First[MaxBytes];
    applyOperation(N, Used, First, Register);
    countSteps(Index.steps());
    bool HasAll = false;
    Index.forMatches(First, [&](const Goal &G) {
      if (isDone() || !fits(G.Bits, First, Register))
        return;
      countSteps(1);
      if (!HasAll)
        applyOperation(N, Used, Scratch[2].data(), numBytes());
      HasAll = true;
      if (reaches(G, Scratch[2].data())) {
        const Known *const Values[3] = {L, R, nullptr};
        found(G, build(N, Values, std::nullopt));
      }
    });
  }

  /// Compares everything that takes two operations with goals of \p GoalOps.
  /// There is too much of it to keep.
  void matchComputedTwice(unsigned GoalOps) {
    if (isDone())
      return;
    const GoalIndex Index(Goals[GoalOps]);
    forOperations(Values[1],
                  [&](const Node &N, const Known *L, const Known *R) {
                    if (!isDone())
                      tryOperation(N, L, R, Index);
                  });
  }

  /// The last operation has a value and something that is computed from it.
  void matchShared() {
    if (isDone())
      return;
    // All goals with the same computed value follow each other.
    const auto List = ArrayRef(Goals[2]).drop_front(FirstComputedGoal);
    auto ComputedOf = [](const Goal *G) {
      return G->Operands[0] ? G->Operands[0] : G->Operands[1];
    };
    for (size_t First = 0; First != List.size() && !isDone();) {
      const Known *V = ComputedOf(List[First]);
      size_t End = First;
      while (End != List.size() && ComputedOf(List[End]) == V)
        ++End;
      const GoalIndex Index(List.slice(First, End - First));
      forOperations(V, [&](const Node &N, const Known *L, const Known *R) {
        if (!isDone())
          tryOperation(N, L, R, Index);
      });
      for (size_t I = First; I != End && !isDone(); ++I)
        solveFor(*List[I], *V);
      First = End;
    }
  }

  // Constants.

  /// One operation with a new constant between a value of \p Ops operations and
  /// a goal of \p GoalOps, from number \p FirstGoal on. The value is from the
  /// window or not.
  void solveConstants(unsigned Ops, unsigned GoalOps, bool OfWindow,
                      size_t FirstGoal = 0) {
    for (const Goal *G : ArrayRef(Goals[GoalOps]).drop_front(FirstGoal)) {
      if (G->IsOpen)
        continue;
      for (const Known *V : Values[Ops]) {
        if (V->isOfWindow() != OfWindow ||
            (OfWindow && isConstant(V->N.Opcode)))
          continue;
        solveFor(*G, *V);
        if (isDone())
          return;
      }
    }
  }

  void solveFor(const Goal &G, const Known &V) {
    for (const Node &N : Shifts)
      solveFor(G, V, N, /*IsLhs=*/true);
    for (const Node &N : Binary)
      if (N.Opcode != Op::Blend)
        for (bool IsLhs : {true, false})
          if (IsLhs || !isCommutative(N.Opcode))
            solveFor(G, V, N, IsLhs);
  }

  void solveFor(const Goal &G, const Known &V, const Node &N, bool IsLhs) {
    if (isDone())
      return;
    countWords(2); // most of them stop there
    // A constant that is right for all samples is right for the first ones, and
    // mostly there is none.
    uint8_t *Out = Scratch[2].data();
    SmallVector<ByteValue, 8> Constants;
    if (G.IsKnownFirst) {
      solveConstant(N, IsLhs, V.Bits, G.Bits, firstBytes(), Constants);
      if (Constants.empty())
        return;
      countSteps(Constants.size());
      if (none_of(Constants, [&](const ByteValue &Constant) {
            applyConstant(N, V, IsLhs, Constant, Out, firstBytes());
            return fits(G.Bits, Out, firstBytes());
          }))
        return;
      Constants.clear();
    }
    countSteps(numBytes() / firstBytes());
    solveConstant(N, IsLhs, V.Bits, G.Bits, numBytes(), Constants);
    for (const ByteValue &Constant : Constants) {
      countSteps(1);
      if (isShift(N.Opcode) && Constant[0] == 0)
        continue; // no operation
      applyConstant(N, V, IsLhs, Constant, Out, numBytes());
      if (!reaches(G, Out))
        continue;
      const NodeId Operand = build(V);
      if (isShift(N.Opcode)) {
        Node Shift = N;
        Shift.Amount = Constant[0];
        found(G, buildNode(Shift, Operand, Operand));
      } else {
        const NodeId Id = D.constant(Width, Constant);
        found(G, IsLhs ? buildNode(N, Operand, Id) : buildNode(N, Id, Operand));
      }
      if (isDone())
        return;
    }
  }

  /// Computes \p N with \p V as one operand and \p Constant as the other one,
  /// or as the amount of a shift.
  void applyConstant(Node N, const Known &V, bool IsLhs,
                     const ByteValue &Constant, uint8_t *Out, unsigned Bytes) {
    if (isShift(N.Opcode)) {
      N.Amount = Constant[0];
      return applyOperation(N, {V.Bits}, Out, Bytes);
    }
    uint8_t *Repeated = Scratch[0].data();
    for (unsigned First = 0; First != Bytes; First += Register)
      std::memcpy(Repeated + First, Constant.data(), Register);
    applyOperation(N, {IsLhs ? V.Bits : Repeated, IsLhs ? Repeated : V.Bits},
                   Out, Bytes);
  }

  /// The last operation is any fixed shuffle. Its operands are both from the
  /// window, or one of them is not.
  void shuffleLast(unsigned Length, bool OfWindow) {
    const Goal &G = *Goals[0].front();
    const unsigned Bytes = numBytes();
    if (LastShuffles.empty())
      return;
    for (unsigned OpsL = 0; OpsL < Length; ++OpsL) {
      for (const Known *L : Values[OpsL])
        for (const Known *R : Values[Length - 1 - OpsL]) {
          if (isDone())
            return;
          if ((L->isOfWindow() && R->isOfWindow()) != OfWindow)
            continue;
          countSteps(4);
          // The bytes that every byte of the result can come from.
          struct Set {
            uint64_t Lhs, Rhs;
          };
          std::array<Set, MaxBytes> Sources;
          uint64_t CanBeZero = 0;
          bool IsPossible = true;
          for (unsigned I = 0; I != Register && IsPossible; ++I) {
            const uint64_t All = maskTrailingOnes<uint64_t>(Register);
            Set Possible = {All, All};
            bool IsZero = true;
            for (unsigned First = 0; First != Bytes; First += Register) {
              const uint8_t C = G.Bits.Care[First + I],
                            V = G.Bits.Value[First + I];
              IsZero &= V == 0;
              for (auto [From, Bits] : {std::pair(&Possible.Lhs, L->Bits),
                                        {&Possible.Rhs, R->Bits}})
                for (uint64_t Rest = *From; Rest; Rest &= Rest - 1) {
                  const unsigned Byte = countr_zero(Rest);
                  if ((Bits[First + Byte] ^ V) & C)
                    *From &= ~(uint64_t(1) << Byte);
                }
              if (!Possible.Lhs && !Possible.Rhs && !IsZero)
                break;
            }
            IsPossible = Possible.Lhs || Possible.Rhs || IsZero;
            Sources[I] = Possible;
            CanBeZero |= uint64_t(IsZero) << I;
          }
          if (!IsPossible)
            continue;
          countSteps(LastShuffles.size() / 8);
          for (const Node &N : LastShuffles) {
            const bool Fits = all_of(seq(Register), [&](unsigned I) {
              const unsigned From = N.Mask[I];
              if (From == ZeroByte)
                return CanBeZero >> I & 1;
              return (From < FromRhs ? Sources[I].Lhs : Sources[I].Rhs) >>
                         From % FromRhs &
                     1;
            });
            if (!Fits)
              continue;
            found(G, buildNode(N, build(*L), build(*R)));
            if (isDone())
              return;
          }
        }
    }
  }

  // Candidates.

  /// The operations of \p Id, without the values of constants.
  uint64_t shapeOf(NodeId Id) const {
    DenseMap<NodeId, hash_code> Hashes;
    for (NodeId Part : D.reachable(Id)) {
      const Node &N = D[Part];
      hash_code Hash = hash_combine(unsigned(N.Opcode), N.ElementBytes);
      if (N.Opcode == Op::Input)
        Hash = hash_combine(Hash, N.Lhs);
      for (NodeId Operand : operands(N))
        Hash = hash_combine(Hash, Hashes.lookup_or(Operand, hash_code(0)));
      Hashes.insert({Part, Hash});
    }
    return size_t(Hashes.lookup_or(Id, hash_code(0))) >> 1;
  }

  void tryCandidate(NodeId Id) {
    if (isDone() || Id == Output || !Tried.insert(Id).second)
      return;
    unsigned &NumOfShape = Refuted[shapeOf(Id)];
    if (NumOfShape == MaxRoundsOfShape)
      return; // no constant fits, or too many almost do
    const Cost New = cost(D, {Id}, W.Costs);
    const bool IsCheaper = New < W.Current;
    // A shorter one can be worth a delay.
    if (!IsCheaper && New.Ops >= W.Current.Ops) {
      DependsOnTime |= New.Ops == W.Current.Ops;
      return;
    }
    DenseMap<uint32_t, ByteValue> Counterexample;
    switch (checkEquivalent(D, Output, Id, DefaultMaxNodes, &Counterexample)) {
    case Verdict::Equal:
      Result.Candidates.push_back({Id});
      if (IsCheaper && !EndOfSearch) {
        // Others of this length may be faster, but do not look for long.
        FoundCheaper = true;
        EndOfSearch = StepsUsed + StepsUsed / 4;
      }
      if (++NumOfLength[New.Ops] == MaxCandidates)
        EndOfSearch = StepsUsed;
      return;
    case Verdict::Unknown:
      GaveUp |= ++NumUnproved == MaxUnproved;
      return;
    case Verdict::Different:
      ++NumOfShape;
      if (++NumRounds == MaxRounds) {
        GaveUp = true;
        return;
      }
      addSample(Counterexample);
      NeedsRestart = true;
      return;
    }
  }

  Window &W;
  Dag &D;
  const NodeId Output;
  const SmallVector<NodeId> Members;
  const unsigned Width, Register; // bits and bytes of all values
  const Instructions &Target;
  Node TopOp{};

  SmallVector<NodeId> Leaves;
  SmallVector<Node, 0> Binary; // with variable or constant operands
  SmallVector<Node, 0> Moves;  // fixed shuffles and shifts by some amounts
  SmallVector<Node, 0> Shifts; // of every size, to solve for the amount
  SmallVector<Node, 0> LastShuffles;

  SmallVector<SmallVector<uint8_t, 0>, MaxInputs> Samples; // by input
  std::mt19937_64 Random{1};
  BumpPtrAllocator Memory; // for everything until the next restart
  std::vector<SmallVector<const Known *, 0>> Values; // by operations
  std::vector<SmallVector<const Goal *, 0>> Goals;   // the same
  size_t FirstComputedGoal = 0;                      // of Goals[2]
  DenseMap<uint64_t, unsigned> SeenValues;           // operations, by hash
  SmallVector<uint8_t, 0> Scratch[3]; // for results, until the next one

  DenseSet<NodeId> Tried;
  DenseMap<uint64_t, unsigned> Refuted; // candidates, by shapeOf()
  SolveResult Result{SolveStatus::NotFound, {}};
  bool FoundCheaper = false, GaveUp = false, NeedsRestart = false;
  bool DependsOnTime = false; // a candidate was only not good enough for now
  std::optional<uint64_t> EndOfSearch; // in steps, after something was found
  DenseMap<unsigned, unsigned> NumOfLength; // candidates, by their operations
  unsigned NumRounds = 0, NumUnproved = 0;
  const uint64_t StepsLeft;
  uint64_t StepsUsed = 0;
};

class GeneralSolver : public WindowSolver {
public:
  GeneralSolver(ArrayRef<Node> Elements, ArrayRef<Node> Shuffles) {
    for (Node N : Elements) {
      N.Lhs = 0;
      N.Rhs = !hasOneOperand(N);
      Target.Elements.push_back(N);
    }
    for (Node N : Shuffles) {
      if (!staysWithin(N, N.Width / 8)) // all values have the same size
        continue;
      const unsigned Bytes = N.Width / 8;
      const auto Mask = ArrayRef(N.Mask).take_front(Bytes);
      const bool HasTwo =
          any_of(Mask, [](uint8_t S) { return S != ZeroByte && S >= FromRhs; });
      N.Lhs = 0;
      N.Rhs = HasTwo;
      Target.Shuffles.push_back(N);
      if (HasTwo && isUnpack(N))
        Target.Unpacks.push_back(N);
    }
  }

  StringRef name() const override { return "general"; }
  bool wantsConstants() const override { return true; }
  bool knowsMasks() const override { return true; }

  bool supports(const Dag &D, NodeId Id) const override {
    const Node &N = D[Id];
    if (!hasOperands(N.Opcode) || isInsert(N.Opcode))
      return false;
    const unsigned Width = D[N.Lhs].Width;
    if (Width < 128 || D[N.Rhs].Width != Width)
      return false;
    return N.Width == Width || leavesVectors(N.Opcode);
  }

  SmallVector<Rejection> check(const Window &W) const override {
    SmallVector<Rejection> Result;
    auto Limit = [&](RejectReason Reason, unsigned Actual, unsigned Limit) {
      if (Actual > Limit)
        Result.push_back({Reason, Actual, Limit});
    };
    const unsigned NumLoads =
        W.Costs.ConstantsBeforeLoop ? 0 : W.Current.Constants;
    // With masks, a part of them can be free.
    Limit(RejectReason::TooManyInstructions,
          W.Costs.Masks ? members(W).size() : W.Current.Ops - NumLoads,
          MaxInstructions);
    Limit(RejectReason::TooManyInputs, W.NumInputs, MaxInputs);
    Limit(RejectReason::TooManyOutputs, W.Outputs.size(), 1);
    if (Result.empty() && !isPossible(W))
      Result.push_back({RejectReason::UnsupportedInstruction});
    return Result;
  }

  SolveResult solve(Window &W, uint64_t MaxSteps) const override {
    return Search(W, Target, MaxSteps).run();
  }

private:
  /// Whether elements of both operands take turns.
  static bool isUnpack(const Node &N) {
    const unsigned Size = granularity(N), Bytes = N.Width / 8;
    return all_of(seq(Bytes / Size), [&](unsigned I) {
      const unsigned Source = N.Mask[I * Size];
      const unsigned Previous = I % 2 ? N.Mask[(I - 1) * Size] : Source;
      return Source != ZeroByte && Previous != ZeroByte &&
             (Source >= FromRhs) == bool(I % 2) &&
             (I % 2 == 0 || Source == Previous + FromRhs);
    });
  }

  /// Whether all values have the same width. Only the output can be a flag or
  /// in a general purpose register.
  static bool isPossible(const Window &W) {
    const NodeId Output = W.Outputs.front();
    const SmallVector<NodeId> Members = members(W);
    if (W.NumInputs == 0 || Members.size() < 2)
      return false;
    const unsigned Width = W.D[W.D[Members.front()].Lhs].Width;
    return all_of(W.D.reachable(Output), [&](NodeId Id) {
      return W.D[Id].Width == Width ||
             (Id == Output && leavesVectors(W.D[Id].Opcode));
    });
  }

  Instructions Target;
};

} // namespace

std::unique_ptr<WindowSolver> createGeneralSolver(ArrayRef<Node> Elements,
                                                  ArrayRef<Node> Shuffles) {
  return std::make_unique<GeneralSolver>(Elements, Shuffles);
}

} // namespace superopt
