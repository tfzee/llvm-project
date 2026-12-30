// Finds values that are computed with larger elements than they need.
//
// Code for bytes often makes them 16 or 32 bits wide, calculates in several
// registers, and packs the results again. If every element of the result only
// depends on the same element of a few other values, all of that is a function
// of a few small numbers, and there may be a single operation for it. No step
// on the way is shorter, and there are too many operations for one window.
//
// What the operations are does not matter here, only what they compute for some
// samples. Short code for the small elements is then tried on the same samples,
// with every constant. What fits is proved.

#include "Vectors.h"
#include "superopt/Check.h"
#include "superopt/Optimize.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/xxhash.h"
#include <cstring>
#include <random>
#include <set>

using namespace llvm;

namespace superopt {

namespace {

constexpr unsigned MaxLeaves = 3;
constexpr unsigned MaxOperations = 64; // of the old code
constexpr unsigned MinOperations = 4;
constexpr unsigned MaxCuts = 4; // for one value
constexpr unsigned NumSamples = 64;
constexpr unsigned MaxProofs = 4; // for one cut
constexpr unsigned Words = MaxBytes / 8;

/// A value and what it is computed from.
struct Cut {
  SmallVector<NodeId, MaxLeaves> Leaves;
  unsigned NumOperations;
};

/// The elements of a value for all samples, one after the other.
using Elements = std::array<uint8_t, NumSamples * 2>;

/// What short code can do with two elements. Those that are not an instruction
/// make simple functions as easy to find: otherwise, they would be too long.
enum class Step : uint8_t {
  Operation,      // Value::Opcode
  AverageDown,    // (x + y) / 2, rounded down
  IsGreater,      // unsigned, as a mask
  IsGreaterEqual, // the same
  Difference,     // the absolute one of unsigned numbers
};

/// A function of the leaves.
struct Value {
  Elements Bits;
  Step Kind = Step::Operation;
  Op Opcode = Op::Input;  // of a leaf or a constant
  int Lhs = -1, Rhs = -1; // other values, or -1
  uint16_t Number = 0;    // of a constant, or which leaf
  bool HasConstant = false;
};

class Narrower {
public:
  Narrower(Dag &D, const OptimizeOptions &Options,
           DenseSet<uint64_t> &NotNarrower,
           SmallVectorImpl<std::pair<NodeId, NodeId>> &Equalities)
      : D(D), Options(Options), NotNarrower(NotNarrower),
        Equalities(Equalities) {}

  /// Returns whether it found something for \p Id.
  bool run(NodeId Id) {
    const Node N = D[Id]; // by value, because D changes
    const bool IsMask = N.Opcode == Op::MoveMask;
    Width = IsMask ? N.SourceBytes * 8 : N.Width;
    if (Width < 128)
      return false;
    // The last one shows the most of what happens.
    const SmallVector<Cut> Cuts = cuts(Id);
    for (const Cut &C : reverse(Cuts)) {
      for (unsigned Size : {1, 2}) {
        if (IsMask && N.ElementBytes != Size)
          continue;
        if (solve(Id, C, Size))
          return true;
      }
    }
    return false;
  }

private:
  unsigned numBytes() const { return Width / 8; }

  /// Whether \p N changes the size of elements or moves them to another
  /// register. Otherwise, there is nothing to make smaller.
  bool changesSize(const Node &N) const {
    if (isPack(N.Opcode) || N.Opcode == Op::SignExtend)
      return true;
    return N.Opcode == Op::Shuffle && extendedBytes(N) != 0;
  }

  /// The places to cut off what \p Root is computed from, closest first.
  SmallVector<Cut> cuts(NodeId Root) const {
    SmallVector<Cut> Result;
    std::set<NodeId, std::greater<>> Front; // users first
    for (NodeId Operand : operands(D[Root]))
      Front.insert(Operand);
    bool ChangesSize = changesSize(D[Root]);
    for (unsigned NumOperations = 1; NumOperations <= MaxOperations;) {
      const auto IsLeaf = [&](NodeId Id) { return !isConstant(D[Id].Opcode); };
      if (ChangesSize && NumOperations >= MinOperations &&
          size_t(count_if(Front, IsLeaf)) <= MaxLeaves &&
          all_of(Front, [&](NodeId Id) {
            return D[Id].Width == Width || isConstant(D[Id].Opcode);
          })) {
        Cut C{{}, NumOperations};
        copy_if(Front, std::back_inserter(C.Leaves), IsLeaf);
        if (!C.Leaves.empty())
          Result.push_back(std::move(C));
      }
      const auto Next =
          find_if(Front, [&](NodeId Id) { return hasOperands(D[Id].Opcode); });
      if (Next == Front.end())
        break;
      const Node &N = D[*Next];
      NumOperations += isInstruction(N);
      ChangesSize |= changesSize(N);
      Front.erase(Next);
      for (NodeId Operand : operands(N))
        Front.insert(Operand);
    }
    // The last ones show the most of what happens.
    if (Result.size() > MaxCuts)
      Result.erase(Result.begin(), Result.end() - MaxCuts);
    return Result;
  }

  // What the old code computes.

  /// Copies \p Root to Old, with inputs for the leaves.
  void copyOld(NodeId Root, const Cut &C) {
    Old = Dag();
    DenseMap<NodeId, NodeId> Copy;
    for (auto [I, Leaf] : enumerate(C.Leaves))
      Copy[Leaf] = Old.input(I, Width);
    SmallVector<NodeId> Stack = {Root};
    while (!Stack.empty()) {
      const NodeId Id = Stack.back();
      const size_t Before = Stack.size();
      if (!Copy.contains(Id))
        for (NodeId Operand : operands(D[Id]))
          if (!Copy.contains(Operand))
            Stack.push_back(Operand);
      if (Stack.size() != Before)
        continue;
      Stack.pop_back();
      if (!Copy.contains(Id))
        Copy[Id] =
            Old.withOperands(D[Id], [&](NodeId O) { return Copy.lookup(O); });
    }
    OldRoot = Copy.lookup(Root);
  }

  using Registers = std::array<std::array<uint8_t, MaxBytes>, MaxLeaves>;
  /// The result for these leaves. Of a move-mask, every bit is the sign of an
  /// element.
  ByteValue evaluateOld(const Registers &In) const {
    const SmallVector<uint64_t> Out =
        evaluate(Old, OldRoot, Words, [&](uint32_t Key, unsigned I) {
          uint64_t Word;
          std::memcpy(&Word, &In[Key][I * 8], 8);
          return Word;
        });
    ByteValue Result = {};
    if (Old[OldRoot].Opcode == Op::MoveMask) {
      for (unsigned I = 0; I != numBytes() / Size; ++I)
        Result[I * Size + Size - 1] = (Out[0] >> I & 1) << 7;
    } else {
      std::memcpy(Result.data(), Out.data(), numBytes());
    }
    return Result;
  }

  /// Numbers that are often special, or close to others.
  void makeSamples(unsigned NumLeaves) {
    std::mt19937 Random(1);
    const unsigned Bits = Size * 8;
    const uint32_t Mask = maskTrailingOnes<uint32_t>(Bits);
    const uint32_t Special[] = {0, 1, Mask, Mask - 1, Mask / 2, Mask / 2 + 1};
    for (unsigned Sample = 0; Sample != NumSamples; ++Sample)
      for (unsigned Leaf = 0; Leaf != NumLeaves; ++Leaf) {
        uint32_t Number = Random();
        const unsigned Kind = Sample < NumSamples / 2 ? 0 : Random() % 4;
        if (Kind == 1)
          Number = Special[Random() % std::size(Special)];
        else if (Kind == 2 && Leaf)
          Number = element(Samples[0], Sample) + Random() % 3 - 1;
        else if (Kind == 3)
          Number >>= Random() % Bits;
        setElement(Samples[Leaf], Sample, Number);
      }
  }
  uint32_t element(const Elements &From, unsigned I) const {
    uint32_t Result = 0;
    std::memcpy(&Result, &From[I * Size], Size);
    return Result;
  }
  void setElement(Elements &To, unsigned I, uint32_t Number) const {
    std::memcpy(&To[I * Size], &Number, Size);
  }

  /// Sets Target and Care. Returns false if the elements of the result are not
  /// all the same function of the same elements of the leaves.
  bool findTarget(unsigned NumLeaves) {
    const unsigned PerRegister = numBytes() / Size;
    auto Fill = [&](function_ref<unsigned(unsigned)> SampleFor) {
      Registers In = {};
      for (unsigned Leaf = 0; Leaf != NumLeaves; ++Leaf)
        for (unsigned I = 0; I != PerRegister; ++I)
          std::memcpy(&In[Leaf][I * Size], &Samples[Leaf][SampleFor(I) * Size],
                      Size);
      return evaluateOld(In);
    };
    for (unsigned First = 0; First != NumSamples; First += PerRegister) {
      const ByteValue Out = Fill([&](unsigned I) { return First + I; });
      std::memcpy(&Target[First * Size], Out.data(), numBytes());
    }
    // The same samples in other elements, next to others.
    for (unsigned Distance : {1, 3, 7, 8, 18, 37}) {
      auto SampleFor = [&](unsigned I) {
        return (I * 5 + Distance) % NumSamples;
      };
      const ByteValue Out = Fill(SampleFor);
      for (unsigned I = 0; I != PerRegister; ++I)
        if (std::memcmp(&Out[I * Size], &Target[SampleFor(I) * Size], Size))
          return false;
    }
    const bool OnlySigns = Old[OldRoot].Opcode == Op::MoveMask;
    for (unsigned I = 0; I != NumSamples * Size; ++I)
      Care[I] = !OnlySigns ? 0xff : I % Size == Size - 1 ? 0x80 : 0;
    return true;
  }

  // New code.

  bool isSupported(Op O) const {
    Node N{O, static_cast<uint16_t>(Width), 0, 0};
    if (!isBitwise(O))
      N.ElementBytes = Size;
    return Options.IsSupported(N);
  }

  /// Calculates the first \p Bytes bytes of \p Out.
  void apply(Step Kind, Op Opcode, const Elements &L, const Elements &R,
             Elements &Out, unsigned Bytes) const {
    auto Apply = [&](Op O, const Elements &L, const Elements &R,
                     Elements &Out) {
      Node N{O, 256, 0, 1};
      if (!isBitwise(O))
        N.ElementBytes = Size;
      applyOperation(N, {L.data(), R.data()}, Out.data(), Bytes);
    };
    Elements A, B;
    switch (Kind) {
    case Step::Operation:
      return Apply(Opcode, L, R, Out);
    case Step::AverageDown:
      Apply(Op::Xor, L, Ones, A);
      Apply(Op::Xor, R, Ones, B);
      Apply(Op::Average, A, B, Out);
      return Apply(Op::Xor, Out, Ones, Out);
    case Step::IsGreater:
      Apply(Op::MinUnsigned, L, R, A);
      Apply(Op::CompareEqual, A, L, Out);
      return Apply(Op::Xor, Out, Ones, Out);
    case Step::IsGreaterEqual:
      Apply(Op::MaxUnsigned, L, R, A);
      return Apply(Op::CompareEqual, A, L, Out);
    case Step::Difference:
      Apply(Op::SubtractSaturated, L, R, A);
      Apply(Op::SubtractSaturated, R, L, B);
      return Apply(Op::Or, A, B, Out);
    }
  }

  /// Adds a step to \p To.
  NodeId build(Dag &To, Step Kind, Op O, NodeId L, NodeId R) const {
    auto Make = [&](Op O, NodeId L, NodeId R) {
      return isBitwise(O) ? To.binary(O, L, R) : To.arithmetic(O, Size, L, R);
    };
    auto Not = [&](NodeId Id) {
      return Make(Op::Xor, Id, To.constant(Op::Ones, Width));
    };
    switch (Kind) {
    case Step::Operation:
      return Make(O, L, R);
    case Step::AverageDown:
      return Not(Make(Op::Average, Not(L), Not(R)));
    case Step::IsGreater:
      return Not(Make(Op::CompareEqual, Make(Op::MinUnsigned, L, R), L));
    case Step::IsGreaterEqual:
      return Make(Op::CompareEqual, Make(Op::MaxUnsigned, L, R), L);
    case Step::Difference:
      return Make(Op::Or, Make(Op::SubtractSaturated, L, R),
                  Make(Op::SubtractSaturated, R, L));
    }
    llvm_unreachable("unknown step");
  }

  struct Operation {
    Step Kind;
    Op Opcode;
    bool IsCommutative;
  };

  void chooseOperations() {
    Operations.clear();
    for (Op O : {Op::And, Op::Or, Op::Xor, Op::AndN, Op::Add, Op::Subtract,
                 Op::CompareEqual, Op::CompareGreater, Op::MinUnsigned,
                 Op::MaxUnsigned, Op::AddSaturated, Op::SubtractSaturated,
                 Op::MinSigned, Op::MaxSigned, Op::Average,
                 Op::AddSaturatedSigned, Op::SubtractSaturatedSigned})
      if (isSupported(O))
        Operations.push_back({Step::Operation, O, isCommutative(O)});
    if (isSupported(Op::Average) && isSupported(Op::Xor))
      Operations.push_back({Step::AverageDown, Op::Average, true});
    if (isSupported(Op::MinUnsigned) && isSupported(Op::CompareEqual))
      Operations.push_back({Step::IsGreater, Op::MinUnsigned, false});
    if (isSupported(Op::MaxUnsigned) && isSupported(Op::CompareEqual))
      Operations.push_back({Step::IsGreaterEqual, Op::MaxUnsigned, false});
    if (isSupported(Op::SubtractSaturated))
      Operations.push_back({Step::Difference, Op::SubtractSaturated, true});
  }

  /// All bytes, or 16-bit numbers that are close to those of the old code.
  void chooseConstants() {
    std::set<uint32_t> Numbers;
    if (Size == 1) {
      for (unsigned Number = 0; Number != 256; ++Number)
        Numbers.insert(Number);
    } else {
      const uint32_t Mask = 0xffff;
      Numbers = {0, 1, 0xff, 0x7fff, 0x8000, 0xffff};
      for (NodeId Id : Old.reachable(OldRoot)) {
        if (Old[Id].Opcode != Op::Const)
          continue;
        const ByteValue Bytes = constantValue(Old[Id]);
        for (unsigned I = 0; I != Old[Id].Width / 8u; I += Size) {
          uint32_t Number = 0;
          std::memcpy(&Number, &Bytes[I], Size);
          for (uint32_t Close : {Number - 1, Number, Number + 1})
            for (uint32_t Other : {Close, ~Close, Close ^ 0x8000})
              Numbers.insert(Other & Mask);
        }
        constexpr size_t MaxNumbers = 256;
        if (Numbers.size() > MaxNumbers)
          break;
      }
    }
    for (uint32_t Number : Numbers) {
      Value V;
      for (unsigned I = 0; I != NumSamples; ++I)
        setElement(V.Bits, I, Number);
      V.Number = Number;
      V.HasConstant = true;
      Constants.push_back(V);
    }
  }

  unsigned allBytes() const { return NumSamples * Size; }

  /// Whether the first \p Bytes bytes are right.
  bool fits(const Elements &Bits, unsigned Bytes) const {
    for (unsigned I = 0; I != Bytes; I += 8) {
      uint64_t B, T, C;
      std::memcpy(&B, &Bits[I], 8);
      std::memcpy(&T, &Target[I], 8);
      std::memcpy(&C, &Care[I], 8);
      if ((B ^ T) & C)
        return false;
    }
    return true;
  }

  /// Calls \p F with every operation on \p L and \p R, in both orders, and its
  /// result. With \p OnlyFitting, only if that is right.
  template <typename Function>
  void forOperations(const Value &L, const Value &R, bool OnlyFitting,
                     Function F) {
    Elements Out;
    for (const Operation &O : Operations)
      for (bool IsSwapped : {false, true}) {
        if (IsSwapped && O.IsCommutative)
          continue;
        const Elements &Lhs = IsSwapped ? R.Bits : L.Bits;
        const Elements &Rhs = IsSwapped ? L.Bits : R.Bits;
        // The first samples are random and tell most values apart.
        constexpr unsigned FirstBytes = 32;
        if (OnlyFitting) {
          apply(O.Kind, O.Opcode, Lhs, Rhs, Out, FirstBytes);
          if (!fits(Out, FirstBytes))
            continue;
        }
        apply(O.Kind, O.Opcode, Lhs, Rhs, Out, allBytes());
        if (!OnlyFitting || fits(Out, allBytes()))
          F(O, IsSwapped, Out);
      }
  }

  /// Adds \p V to \p To, where the leaves are \p Inputs.
  NodeId build(Dag &To, const Value &V, ArrayRef<NodeId> Inputs) const {
    if (V.Lhs >= 0)
      return build(To, V.Kind, V.Opcode, build(To, valueAt(V.Lhs), Inputs),
                   build(To, valueAt(V.Rhs), Inputs));
    if (!V.HasConstant)
      return Inputs[V.Number];
    ByteValue Bytes = {};
    for (unsigned I = 0; I != numBytes(); I += Size)
      std::memcpy(&Bytes[I], &V.Number, Size);
    return To.constant(Width, Bytes);
  }

  /// Leaves come first, then constants, then values of one step.
  const Value &valueAt(int Index) const {
    if (Index < int(Leaves.size()))
      return Leaves[Index];
    Index -= Leaves.size();
    if (Index < int(Constants.size()))
      return Constants[Index];
    return Computed[Index - Constants.size()];
  }

  /// Proves that \p V computes \p Root.
  bool tryCandidate(NodeId Root, const Cut &C, const Value &V) {
    AnyFits = true;
    auto Build = [&](Dag &To, ArrayRef<NodeId> Inputs) {
      const NodeId New = build(To, V, Inputs);
      const Node &N = Old[OldRoot];
      return N.Opcode == Op::MoveMask ? To.moveMask(N.ElementBytes, New) : New;
    };
    SmallVector<NodeId, MaxLeaves> Inputs;
    for (unsigned I = 0; I != C.Leaves.size(); ++I)
      Inputs.push_back(Old.input(I, Width));
    const NodeId New = Build(Old, Inputs);
    if (New == OldRoot || !Seen.insert(New).second)
      return false;
    ++NumProofs;
    if (checkEquivalent(Old, OldRoot, New) != Verdict::Equal)
      return false;
    Equalities.push_back({Root, Build(D, C.Leaves)});
    return true;
  }

  /// A hash of everything that decides which code fits.
  uint64_t hashOfSearch() const {
    SmallVector<uint8_t, 512> Bytes = {uint8_t(Size), uint8_t(Leaves.size())};
    Bytes.append(Target.begin(), Target.begin() + allBytes());
    Bytes.append(Care.begin(), Care.begin() + allBytes());
    for (const Operation &O : Operations)
      Bytes.append({uint8_t(O.Kind), uint8_t(O.Opcode)});
    for (const Value &V : Constants)
      Bytes.append({uint8_t(V.Number), uint8_t(V.Number >> 8)});
    return xxh3_64bits(Bytes) >> 1; // DenseSet reserves the largest ones
  }

  bool solve(NodeId Root, const Cut &C, unsigned ElementBytes) {
    Size = ElementBytes;
    copyOld(Root, C);
    const unsigned NumLeaves = C.Leaves.size();
    makeSamples(NumLeaves);
    if (!findTarget(NumLeaves))
      return false;
    Ones.fill(0xff);
    Leaves.clear();
    Constants.clear();
    Computed.clear();
    Seen.clear();
    NumProofs = 0;
    AnyFits = false;
    for (unsigned I = 0; I != NumLeaves; ++I) {
      Value V;
      V.Bits = Samples[I];
      V.Number = I;
      Leaves.push_back(V);
    }
    chooseOperations();
    chooseConstants();
    const uint64_t Search = hashOfSearch();
    if (NotNarrower.contains(Search))
      return false;

    bool IsFound = false;
    auto Try = [&](const Value &V) {
      if (NumProofs < MaxProofs && fits(V.Bits, allBytes()))
        IsFound |= tryCandidate(Root, C, V);
    };
    for (const Value &V : Leaves)
      Try(V);
    for (const Value &V : Constants)
      Try(V);
    if (IsFound)
      return true;

    // One step.
    const int FirstConstant = Leaves.size(),
              FirstComputed = FirstConstant + Constants.size();
    DenseSet<uint64_t> Known;
    auto Hash = [&](const Elements &Bits) {
      return xxh3_64bits(ArrayRef(Bits.data(), NumSamples * Size)) >> 1;
    };
    for (ArrayRef<Value> List : {ArrayRef(Leaves), ArrayRef(Constants)})
      for (const Value &V : List)
        Known.insert(Hash(V.Bits));
    for (int L = 0; L != FirstConstant; ++L)
      for (int R = L + 1; R != FirstComputed; ++R)
        forOperations(
            valueAt(L), valueAt(R), /*OnlyFitting=*/false,
            [&](const Operation &O, bool IsSwapped, const Elements &Out) {
              if (!Known.insert(Hash(Out)).second)
                return;
              Value V;
              V.Bits = Out;
              V.Kind = O.Kind;
              V.Opcode = O.Opcode;
              V.Lhs = IsSwapped ? R : L;
              V.Rhs = IsSwapped ? L : R;
              V.HasConstant = R >= FirstConstant;
              Computed.push_back(V);
              Try(V);
            });
    if (IsFound)
      return true;

    // A second one. Only one of its operands has a new constant.
    auto Combine = [&](int L, int R) {
      forOperations(
          valueAt(L), valueAt(R), /*OnlyFitting=*/true,
          [&](const Operation &O, bool IsSwapped, const Elements &Out) {
            if (NumProofs == MaxProofs)
              return;
            Value V;
            V.Bits = Out;
            V.Kind = O.Kind;
            V.Opcode = O.Opcode;
            V.Lhs = IsSwapped ? R : L;
            V.Rhs = IsSwapped ? L : R;
            IsFound |= tryCandidate(Root, C, V);
          });
    };
    const int End = FirstComputed + Computed.size();
    for (int L = FirstComputed; L != End && NumProofs != MaxProofs; ++L) {
      for (int R = 0; R != FirstConstant; ++R)
        Combine(L, R);
      if (valueAt(L).HasConstant)
        continue;
      for (int R = FirstConstant; R != FirstComputed; ++R)
        Combine(L, R);
      for (int R = FirstComputed; R != L; ++R)
        if (!valueAt(R).HasConstant)
          Combine(L, R);
    }
    // What fits here may be the old code itself, or have no proof. Both may be
    // different next time.
    if (!AnyFits)
      NotNarrower.insert(Search);
    return IsFound;
  }

  Dag &D;
  const OptimizeOptions &Options;
  DenseSet<uint64_t> &NotNarrower;
  SmallVectorImpl<std::pair<NodeId, NodeId>> &Equalities;
  unsigned Width = 0; // of the registers, in bits
  unsigned Size = 0;  // of the small elements, in bytes

  Dag Old; // the value, with inputs for the leaves
  NodeId OldRoot = 0;
  std::array<Elements, MaxLeaves> Samples;
  Elements Target, Care, Ones;
  SmallVector<Operation, 0> Operations;
  std::vector<Value> Leaves, Constants, Computed;
  DenseSet<NodeId> Seen;
  unsigned NumProofs = 0;
  bool AnyFits = false;
};

} // namespace

void narrowElements(Dag &D, ArrayRef<NodeId> Roots,
                    const OptimizeOptions &Options, DenseSet<NodeId> &Tried,
                    DenseSet<uint64_t> &NotNarrower,
                    SmallVectorImpl<std::pair<NodeId, NodeId>> &Equalities) {
  std::set<NodeId, std::greater<>> Values; // users first
  for (NodeId Root : Roots)
    for (NodeId Id : D.reachable(Root))
      if (hasOperands(D[Id].Opcode) && isInstruction(D[Id]))
        Values.insert(Id);
  DenseSet<NodeId> IsPart; // of something that was replaced
  Narrower N(D, Options, NotNarrower, Equalities);
  for (NodeId Id : Values) {
    if (IsPart.contains(Id) || !Tried.insert(Id).second)
      continue;
    if (N.run(Id))
      IsPart.insert_range(D.reachable(Id));
  }
}

} // namespace superopt
