#include "superopt/Check.h"
#include "superopt/Optimize.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/Hashing.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/Sequence.h"
#include "llvm/ADT/SmallVectorExtras.h"
#include "llvm/Support/ErrorHandling.h"

using namespace llvm;

namespace superopt {

namespace {

/// Boolean functions with a number for each. Those with the same number are
/// equal, and an odd number is the inverse of the one before. Unlike decision
/// diagrams these never grow large, but not all equal functions are found.
class Literals {
public:
  using Id = uint32_t;
  static constexpr Id False = 0, True = 1;

  Id unknown() { return std::exchange(Next, Next + 2); }
  Id both(Id A, Id B) {
    if (A > B)
      std::swap(A, B);
    if (A == False || A == (B ^ 1))
      return False;
    if (A == True || A == B)
      return B;
    return get(Ands, A, B);
  }
  Id either(Id A, Id B) { return both(A ^ 1, B ^ 1) ^ 1; }
  Id exclusiveOr(Id A, Id B) {
    const Id Inverted = (A ^ B) & 1;
    A &= ~1u;
    B &= ~1u;
    if (A > B)
      std::swap(A, B);
    if (A == B)
      return Inverted;
    return (A == False ? B : get(Xors, A, B)) ^ Inverted;
  }

private:
  using Table = DenseMap<std::pair<Id, Id>, Id>;
  Id get(Table &T, Id A, Id B) {
    auto [It, Inserted] = T.try_emplace({A, B}, Next);
    if (Inserted)
      Next += 2;
    return It->second;
  }

  Id Next = 2;
  Table Ands, Xors;
};

constexpr unsigned MaxBits = MaxBytes * 8;

/// The values of a block with what we know about each bit, and which bits
/// matter for the roots.
class UnusedBits {
public:
  UnusedBits(Dag &D, ArrayRef<NodeId> Roots, const CostModel &Costs)
      : D(D), Roots(Roots), Ready(readyTimes(D, Roots, Costs)) {
    for (const auto &Entry : Ready)
      Order.push_back(Entry.first);
    sort(Order);
  }

  /// Returns the new version of every value that the roots still need.
  DenseMap<NodeId, NodeId> run() {
    describeBits();
    for (NodeId Root : Roots)
      for (unsigned I = 0; I != D[Root].Width; ++I)
        use(Root, I);
    // Users come first, so all uses of a value are known when we get to it.
    for (NodeId Id : reverse(Order)) {
      if (!Used.contains(Id) || isConstant(D[Id].Opcode))
        continue;
      if (std::optional<NodeId> Constant = findConstant(Id)) {
        New[Id] = *Constant;
        continue;
      }
      if (std::optional<NodeId> Other = findOther(Id)) {
        Replaced[Id] = *Other;
        const BitSet Bits = Used.lookup(Id);
        for (unsigned I = 0; I != D[Id].Width; ++I)
          if (Bits[I / 64] >> I % 64 & 1)
            use(*Other, I);
        continue;
      }
      useOperands(Id);
    }
    replaceConstants();
    build();
    return std::move(New);
  }

  /// What is known about the bits of every value, if there is anything.
  DenseMap<NodeId, BitFacts> facts() {
    describeBits();
    DenseMap<NodeId, BitFacts> Result;
    DenseMap<Literals::Id, uint16_t> First;
    for (NodeId Id : Order) {
      if (isConstant(D[Id].Opcode))
        continue;
      First.clear();
      BitFacts Facts;
      bool IsNothing = true;
      for (auto [I, Bit] : enumerate(Bits.find(Id)->second)) {
        uint16_t &Same = Facts.Same[I];
        Same = Bit == Literals::False ? BitFacts::Zero
               : Bit == Literals::True
                   ? BitFacts::One
                   : First.try_emplace(Bit, I).first->second;
        IsNothing &= Same == I;
      }
      if (!IsNothing)
        Result.insert({Id, Facts});
    }
    return Result;
  }

private:
  using BitSet = std::array<uint64_t, MaxBits / 64>;

  void use(NodeId Id, unsigned Bit) {
    Used[Id][Bit / 64] |= uint64_t(1) << Bit % 64;
  }
  static bool contains(const BitSet &Bits, unsigned I) {
    return Bits[I / 64] >> I % 64 & 1;
  }

  /// Computes the literals of all bits.
  void describeBits() {
    DenseMap<uint64_t, NodeId> ByHash;
    for (NodeId Id : Order) {
      SmallVector<Literals::Id, 0> Result = describe(D[Id]);
      const uint64_t Hash = size_t(hash_combine_range(Result));
      auto [It, Inserted] = ByHash.try_emplace(Hash, Id);
      if (!Inserted && Bits.lookup(It->second) == Result)
        Duplicates[Id] = It->second;
      Bits[Id] = std::move(Result);
    }
  }

  SmallVector<Literals::Id, 0> describe(const Node &N) {
    const unsigned Width = N.Width;
    SmallVector<Literals::Id, 0> Out(Width, Literals::False);
    if (isConstant(N.Opcode)) {
      const ByteValue Value = constantValue(N);
      for (unsigned I = 0; I != Width; ++I)
        Out[I] = Value[I / 8] >> I % 8 & 1;
      return Out;
    }
    if (N.Opcode == Op::Input) {
      const BitFacts *Facts = D.facts(N.Lhs);
      for (auto [I, Bit] : enumerate(Out)) {
        const unsigned Same = Facts ? Facts->Same[I] : I;
        Bit = Same == BitFacts::Zero  ? Literals::False
              : Same == BitFacts::One ? Literals::True
              : Same == I             ? L.unknown()
                                      : Out[Same];
      }
      return Out;
    }
    const ArrayRef<Literals::Id> Lhs = Bits.find(N.Lhs)->second;
    const ArrayRef<Literals::Id> Rhs = Bits.find(N.Rhs)->second;
    const ArrayRef<Literals::Id> Third =
        hasThird(N.Opcode) ? ArrayRef(Bits.find(N.Third)->second) : Lhs;
    if (movesBytes(N.Opcode)) {
      const ByteMask Mask = byteSources(N);
      for (unsigned I = 0; I != Width; ++I)
        if (const unsigned Source = Mask[I / 8]; Source != ZeroByte)
          Out[I] = (Source < FromRhs ? Lhs : Rhs)[Source % FromRhs * 8 + I % 8];
      return Out;
    }
    const unsigned Size = N.ElementBytes * 8;
    unsigned Zeros = 0; // at the top of the current element
    for (unsigned I = 0; I != Width; ++I) {
      if (isElementwise(N.Opcode) && I % Size == 0)
        Zeros = highZeros(N, I, Lhs, Rhs);
      switch (N.Opcode) {
      case Op::And:
        Out[I] = L.both(Lhs[I], Rhs[I]);
        break;
      case Op::AndN:
        Out[I] = L.both(Lhs[I] ^ 1, Rhs[I]);
        break;
      case Op::Or:
        Out[I] = L.either(Lhs[I], Rhs[I]);
        break;
      case Op::Xor:
        Out[I] = L.exclusiveOr(Lhs[I], Rhs[I]);
        break;
      case Op::Ternary: {
        // As a choice between the results for each operand in turn.
        SmallVector<Literals::Id, 8> Rows;
        for (unsigned Row = 0; Row != 8; ++Row)
          Rows.push_back(N.Amount >> Row & 1);
        for (Literals::Id Bit : {Third[I], Rhs[I], Lhs[I]}) {
          for (unsigned Row = 0; Row != Rows.size() / 2; ++Row) {
            const Literals::Id A = Rows[2 * Row], B = Rows[2 * Row + 1];
            Rows[Row] =
                A == B ? A : L.either(L.both(Bit, B), L.both(Bit ^ 1, A));
          }
          Rows.truncate(Rows.size() / 2);
        }
        Out[I] = Rows.front();
        break;
      }
      case Op::ShiftLeft:
      case Op::ShiftRight:
      case Op::ShiftRightSigned:
      case Op::RotateLeft:
        if (std::optional<unsigned> Source = shiftSource(N, I))
          Out[I] = Lhs[*Source];
        break;
      case Op::SignExtend:
        Out[I] = Lhs[signExtendSource(N, I)];
        break;
      case Op::MoveMask:
        if (I < N.SourceBytes * 8u / Size)
          Out[I] = Lhs[I * Size + Size - 1];
        break;
      case Op::Add:
      case Op::Subtract:
        if (I % Size == 0)
          add(N, I, Lhs, Rhs, Out);
        break;
      case Op::CompareEqual:
      case Op::CompareGreater:
      case Op::CompareGreaterUnsigned:
        Out[I] = I % Size ? Out[I - 1] : compare(N, I, Lhs, Rhs);
        break;
      case Op::MultiplyLow:
      case Op::MultiplyHigh:
      case Op::MultiplyHighSigned:
        if (I % Size == 0)
          multiply(N, I, Lhs, Rhs, Out);
        break;
      case Op::MultiplyAddWords:
      case Op::MultiplyAddBytes:
        if (I % Size == 0)
          addProducts(N, I, Lhs, Rhs, Out);
        break;
      case Op::MultiplyHalves:
      case Op::AddSaturated:
      case Op::SubtractSaturated:
      case Op::AddSaturatedSigned:
      case Op::SubtractSaturatedSigned:
      case Op::SumOfDifferences:
      case Op::ShiftLeftVariable:
      case Op::ShiftRightVariable:
      case Op::Average:
        Out[I] = I % Size < Size - Zeros ? L.unknown() : Literals::False;
        break;
      case Op::Absolute:
        // Only negative numbers change, and not in their lowest bit.
        Out[I] =
            I % Size == 0 || Lhs[I - I % Size + Size - 1] == Literals::False
                ? Lhs[I]
                : L.unknown();
        break;
      case Op::MinUnsigned:
      case Op::MaxUnsigned:
      case Op::MinSigned:
      case Op::MaxSigned:
        Out[I] = I % Size >= Size - Zeros ? Literals::False
                 : Lhs[I] == Rhs[I]       ? Lhs[I]
                                          : L.unknown();
        break;
      case Op::PackSigned:
      case Op::PackUnsigned:
        Out[I] = packedBit(N, I, Lhs, Rhs);
        break;
      case Op::Blend: {
        const Literals::Id IsSet = Third[I / Size * Size + Size - 1];
        Out[I] = Lhs[I] == Rhs[I] ? Lhs[I]
                                  : L.either(L.both(IsSet, Rhs[I]),
                                             L.both(IsSet ^ 1, Lhs[I]));
        break;
      }
      case Op::TestZero:
      case Op::TestCarry:
        if (I == 0)
          Out[I] = L.unknown();
        break;
      case Op::ShuffleBytes:
      case Op::PermuteElements:
      case Op::PermuteTwo: {
        const PositionedBit P = positionedBit(N, I);
        const SmallVector<unsigned, 16> Sources = possibleSources(P, Rhs);
        auto Bit = [&](unsigned Source) {
          return Source < Width ? Lhs[Source] : Third[Source - Width];
        };
        const Literals::Id First = Bit(Sources.front());
        const bool AreSame = all_of(
            Sources, [&](unsigned Source) { return Bit(Source) == First; });
        const Literals::Id IsZero = P.IsZero ? Rhs[*P.IsZero] : Literals::False;
        if (AreSame || IsZero == Literals::True)
          Out[I] = L.both(IsZero ^ 1, First);
        else
          Out[I] = L.unknown();
        break;
      }
      default:
        llvm_unreachable("handled above");
      }
    }
    return Out;
  }

  /// Where a shift takes bit \p I from, or nothing for zero.
  static std::optional<unsigned> shiftSource(const Node &N, unsigned I) {
    if (N.Opcode == Op::RotateLeft)
      return rotateSource(N, I);
    const unsigned Size = N.ElementBytes * 8, InElement = I % Size;
    if (N.Opcode == Op::ShiftLeft)
      return InElement < N.Amount ? std::nullopt : std::optional(I - N.Amount);
    if (InElement + N.Amount < Size)
      return I + N.Amount;
    if (N.Opcode == Op::ShiftRight)
      return std::nullopt;
    return I - InElement + Size - 1;
  }

  /// The sources in \p P that remain with what we know about the positions.
  static SmallVector<unsigned, 16>
  possibleSources(const PositionedBit &P, ArrayRef<Literals::Id> Positions) {
    SmallVector<unsigned, 16> Result;
    for (auto [Position, Source] : enumerate(P.Sources))
      if (all_of(enumerate(P.Position), [&, &Position = Position](auto Bit) {
            const Literals::Id Known = Positions[Bit.value()];
            return Known > Literals::True ||
                   Known == (Position >> Bit.index() & 1);
          }))
        Result.push_back(Source);
    return Result;
  }

  /// How many bits at the top of a number are zero.
  static unsigned zerosAtTop(ArrayRef<Literals::Id> Bits, unsigned First,
                             unsigned Size) {
    unsigned Zeros = 0;
    while (Zeros != Size && Bits[First + Size - 1 - Zeros] == Literals::False)
      ++Zeros;
    return Zeros;
  }

  /// How many bits at the top of the element that starts at bit \p First are
  /// zero because the operands are small numbers. That only depends on bits
  /// that useOperands() marks.
  static unsigned highZeros(const Node &N, unsigned First,
                            ArrayRef<Literals::Id> Lhs,
                            ArrayRef<Literals::Id> Rhs) {
    const unsigned Size = N.ElementBytes * 8;
    const unsigned OfL = zerosAtTop(Lhs, First, Size),
                   OfR = zerosAtTop(Rhs, First, Size);
    const unsigned Both = std::min(OfL, OfR);
    switch (N.Opcode) {
    case Op::MinUnsigned:
      return std::max(OfL, OfR);
    case Op::MaxUnsigned:
    case Op::Average:
      return Both;
    case Op::AddSaturated:
      return Both ? Both - 1 : 0;
    case Op::SubtractSaturated:
    case Op::ShiftRightVariable:
      return OfL;
    case Op::MultiplyLow:
      return OfL + OfR > Size ? OfL + OfR - Size : 0;
    case Op::MultiplyHigh:
      return std::min(OfL + OfR, Size);
    case Op::MultiplyHalves:
      return zerosAtTop(Lhs, First, Size / 2) +
             zerosAtTop(Rhs, First, Size / 2);
    case Op::SumOfDifferences:
      return Size - 11; // at most 8 * 255
    default:
      return 0;
    }
  }

  /// Sums are unknown from the first carry on that needs to be computed, until
  /// both numbers have the same bit: that decides the next carry alone. That
  /// covers additions without a carry, those of aligned numbers and those of
  /// small ones. x + x is a shift.
  void add(const Node &N, unsigned First, ArrayRef<Literals::Id> Lhs,
           ArrayRef<Literals::Id> Rhs, MutableArrayRef<Literals::Id> Out) {
    if (N.Opcode == Op::Add && N.Lhs == N.Rhs) {
      for (unsigned I = First + 1; I != First + N.ElementBytes * 8; ++I)
        Out[I] = Lhs[I - 1];
      return;
    }
    const Literals::Id IsSubtract = N.Opcode == Op::Subtract;
    std::optional<Literals::Id> Carry = IsSubtract;
    for (unsigned I = First; I != First + N.ElementBytes * 8; ++I) {
      const Literals::Id A = Lhs[I], B = Rhs[I] ^ IsSubtract;
      if (!Carry) {
        Out[I] = L.unknown();
        if (A == B)
          Carry = A;
      } else {
        Out[I] = L.exclusiveOr(L.exclusiveOr(A, B), *Carry);
        Carry = *Carry ? L.either(A, B) : L.both(A, B);
      }
      if (Carry && *Carry > Literals::True)
        Carry = std::nullopt;
    }
  }

  /// Bit \p I of a pack. Numbers that fit only move.
  Literals::Id packedBit(const Node &N, unsigned I, ArrayRef<Literals::Id> Lhs,
                         ArrayRef<Literals::Id> Rhs) {
    const unsigned Size = N.ElementBytes * 8, Half = Size / 2;
    const PackedElement From = packedElement(N, I / Half);
    const ArrayRef<Literals::Id> Element =
        (From.IsRhs ? Rhs : Lhs).slice(From.Number * Size, Size);
    const Literals::Id Sign = Element.back();
    const bool IsSigned = N.Opcode == Op::PackSigned;
    if (IsSigned && I % Half == Half - 1)
      return Sign;
    if (!IsSigned && Sign == Literals::True)
      return Literals::False;
    if (all_of(Element.drop_front(Half - IsSigned), [&](Literals::Id Bit) {
          return Bit == (IsSigned ? Sign : Literals::False);
        }))
      return Element[I % Half];
    return L.unknown();
  }

  Literals::Id compare(const Node &N, unsigned First,
                       ArrayRef<Literals::Id> Lhs, ArrayRef<Literals::Id> Rhs) {
    const unsigned Size = N.ElementBytes * 8;
    const bool IsEqual = N.Opcode == Op::CompareEqual;
    Literals::Id Result = IsEqual;
    for (unsigned I = 0; I != Size; ++I) {
      Literals::Id A = Lhs[First + I], B = Rhs[First + I];
      const Literals::Id Same = L.exclusiveOr(A, B) ^ 1;
      Result = L.both(Same, Result);
      if (IsEqual)
        continue;
      // A set sign bit makes a number smaller.
      if (I == Size - 1 && N.Opcode == Op::CompareGreater)
        std::swap(A, B);
      Result = L.either(L.both(A, B ^ 1), Result);
    }
    return Result;
  }

  /// The number with up to 32 bits that starts at bit \p First, if we know all
  /// of it.
  static std::optional<uint32_t> knownNumber(ArrayRef<Literals::Id> Bits,
                                             unsigned First, unsigned Size) {
    uint32_t Result = 0;
    for (unsigned I = 0; I != Size; ++I) {
      if (Bits[First + I] > Literals::True)
        return std::nullopt;
      Result |= Bits[First + I] << I;
    }
    return Result;
  }

  /// Products are unknown unless they only move bits.
  void multiply(const Node &N, unsigned First, ArrayRef<Literals::Id> Lhs,
                ArrayRef<Literals::Id> Rhs, MutableArrayRef<Literals::Id> Out) {
    const unsigned Size = N.ElementBytes * 8;
    const unsigned Zeros = highZeros(N, First, Lhs, Rhs);
    std::optional<uint32_t> Factor = knownNumber(Rhs, First, Size);
    if (!Factor) {
      Factor = knownNumber(Lhs, First, Size);
      Lhs = Rhs;
    }
    for (unsigned I = 0; I != Size; ++I) {
      if (!Factor || !productMovesBits(N.Opcode, *Factor))
        Out[First + I] = I < Size - Zeros ? L.unknown() : Literals::False;
      else if (std::optional<unsigned> From =
                   bitOfProduct(N.Opcode, *Factor, I))
        Out[First + I] = Lhs[First + *From];
    }
  }

  /// One of the two products that PMADDWD or PMADDUBSW adds, if it is a number
  /// that is not negative times zero or a power of two.
  struct ShiftedNumber {
    bool IsLhs;     // the number, and not the factor
    bool IsSigned;  // its highest bit has to stay zero
    unsigned First; // bit of the operand
    unsigned Size;  // in bits
    unsigned Shift; // to the left
    bool IsZero;    // the factor

    /// Which bit of the operand is bit \p I of the product.
    std::optional<unsigned> source(unsigned I) const {
      if (IsZero || I < Shift || I - Shift >= Size)
        return std::nullopt;
      return First + I - Shift;
    }
  };

  /// Both products of the element that starts at bit \p First, if their sum has
  /// no carry. Then it only moves bits. It also cannot be out of range: the
  /// largest one of PMADDUBSW is 2 * 255 * 64 or 2 * 127 * 128.
  static std::optional<std::array<ShiftedNumber, 2>>
  productsWithoutCarry(const Node &N, unsigned First,
                       ArrayRef<Literals::Id> Lhs, ArrayRef<Literals::Id> Rhs) {
    const unsigned Size = N.ElementBytes * 4;
    const bool IsLhsSigned = N.Opcode == Op::MultiplyAddWords;
    auto Find = [&](unsigned Start) -> std::optional<ShiftedNumber> {
      const unsigned Sign = Size - 1;
      for (bool IsLhs : {true, false}) {
        const std::optional<uint16_t> Factor =
            knownNumber(IsLhs ? Rhs : Lhs, Start, Size);
        if (!Factor || (*Factor & (*Factor - 1)))
          continue;
        const bool IsSigned = !IsLhs || IsLhsSigned;
        const bool IsFactorSigned = IsLhs || IsLhsSigned;
        if ((IsFactorSigned && *Factor >> Sign & 1) ||
            (IsSigned && (IsLhs ? Lhs : Rhs)[Start + Sign] != Literals::False))
          continue;
        return ShiftedNumber{
            IsLhs,       IsSigned, Start, Size, *Factor ? Log2_32(*Factor) : 0,
            *Factor == 0};
      }
      return std::nullopt;
    };
    const auto Low = Find(First), High = Find(First + Size);
    if (!Low || !High)
      return std::nullopt;
    for (unsigned I = 0; I != 2 * Size; ++I) {
      const auto A = Low->source(I), B = High->source(I);
      if (A && B && (Low->IsLhs ? Lhs : Rhs)[*A] != Literals::False &&
          (High->IsLhs ? Lhs : Rhs)[*B] != Literals::False)
        return std::nullopt;
    }
    return std::array{*Low, *High};
  }

  void addProducts(const Node &N, unsigned First, ArrayRef<Literals::Id> Lhs,
                   ArrayRef<Literals::Id> Rhs,
                   MutableArrayRef<Literals::Id> Out) {
    const auto Products = productsWithoutCarry(N, First, Lhs, Rhs);
    for (unsigned I = 0; I != N.ElementBytes * 8u; ++I) {
      if (!Products) {
        Out[First + I] = L.unknown();
        continue;
      }
      for (const ShiftedNumber &P : *Products)
        if (const std::optional<unsigned> From = P.source(I))
          Out[First + I] =
              L.either(Out[First + I], (P.IsLhs ? Lhs : Rhs)[*From]);
    }
  }

  /// Marks the bits of the operands that the used bits of \p Id depend on.
  /// Everything we know about a bit that is marked stays true, but not about
  /// others. So if x & y is zero because of either, one of them has to be used.
  void useOperands(NodeId Id) {
    const Node &N = D[Id];
    if (!hasOperands(N.Opcode))
      return;
    const BitSet Wanted = Used.lookup(Id);
    const ArrayRef<Literals::Id> Lhs = Bits.find(N.Lhs)->second;
    const ArrayRef<Literals::Id> Rhs = Bits.find(N.Rhs)->second;
    // Whether bit I of one operand decides the result alone if it has one of
    // these values.
    auto UseBoth = [&](unsigned I, std::optional<Literals::Id> DecidesL,
                       std::optional<Literals::Id> DecidesR) {
      if (DecidesR && Rhs[I] == *DecidesR)
        return use(N.Rhs, I);
      use(N.Lhs, I);
      if (!DecidesL || Lhs[I] != *DecidesL)
        use(N.Rhs, I);
    };

    const unsigned Size = N.ElementBytes * 8;
    if (isTest(N.Opcode)) {
      const unsigned Step = Size ? Size : 1;
      for (unsigned I = Step - 1; I < N.SourceBytes * 8u; I += Step)
        UseBoth(I, N.Opcode == Op::TestCarry, Literals::False);
      return;
    }
    std::optional<ByteMask> Mask;
    if (movesBytes(N.Opcode))
      Mask = byteSources(N);
    for (unsigned I = N.Width; I-- > 0;) {
      if (!contains(Wanted, I))
        continue;
      if (Mask) {
        const unsigned Source = (*Mask)[I / 8];
        if (Source != ZeroByte)
          use(Source < FromRhs ? N.Lhs : N.Rhs, Source % FromRhs * 8 + I % 8);
        continue;
      }
      switch (N.Opcode) {
      case Op::And:
        UseBoth(I, Literals::False, Literals::False);
        break;
      case Op::AndN:
        UseBoth(I, Literals::True, Literals::False);
        break;
      case Op::Or:
        UseBoth(I, Literals::True, Literals::True);
        break;
      case Op::Xor:
        UseBoth(I, std::nullopt, std::nullopt);
        break;
      case Op::Ternary:
        useForTernary(N, I);
        break;
      case Op::ShiftLeft:
      case Op::ShiftRight:
      case Op::ShiftRightSigned:
      case Op::RotateLeft:
        if (std::optional<unsigned> Source = shiftSource(N, I))
          use(N.Lhs, *Source);
        break;
      case Op::SignExtend:
        use(N.Lhs, signExtendSource(N, I));
        break;
      case Op::MoveMask:
        if (I < N.SourceBytes * 8u / Size)
          use(N.Lhs, I * Size + Size - 1);
        break;
      case Op::Add:
      case Op::Subtract:
        // This is the highest one that we want in the element. Carries come
        // from all lower ones.
        if (N.Opcode == Op::Add && N.Lhs == N.Rhs) {
          if (I % Size)
            use(N.Lhs, I - 1);
          break;
        }
        for (unsigned Low = I - I % Size; Low <= I; ++Low)
          UseBoth(Low, std::nullopt, std::nullopt);
        I -= I % Size;
        break;
      case Op::CompareEqual:
      case Op::CompareGreater:
      case Op::CompareGreaterUnsigned:
        I -= I % Size;
        useForCompare(N, I, Lhs, Rhs);
        break;
      case Op::MultiplyLow:
      case Op::MultiplyHigh:
      case Op::MultiplyHighSigned:
        useForProduct(N, I, Lhs, Rhs);
        break;
      case Op::MultiplyAddWords:
      case Op::MultiplyAddBytes:
        if (useForMovedProducts(N, I, Lhs, Rhs))
          break;
        useForSumOfProducts(N, I, Lhs, Rhs);
        I -= I % Size;
        break;
      case Op::MultiplyHalves: {
        // The low bits of a product only depend on those of the factors.
        const unsigned Needed = std::min(I % Size + 1, Size / 2);
        I -= I % Size;
        useAll(N.Lhs, I, Needed);
        useAll(N.Rhs, I, Needed);
        break;
      }
      case Op::MinUnsigned:
      case Op::MaxUnsigned:
      case Op::MinSigned:
      case Op::MaxSigned:
      case Op::Average:
      case Op::AddSaturated:
      case Op::SubtractSaturated:
      case Op::AddSaturatedSigned:
      case Op::SubtractSaturatedSigned:
      case Op::SumOfDifferences:
      case Op::ShiftLeftVariable:
      case Op::ShiftRightVariable:
        I -= I % Size;
        useAll(N.Lhs, I, Size);
        useAll(N.Rhs, I, Size);
        break;
      case Op::Absolute: {
        const unsigned First = I - I % Size, Sign = First + Size - 1;
        if (I == First) {
          use(N.Lhs, I);
          break;
        }
        use(N.Lhs, Sign);
        if (Lhs[Sign] == Literals::False) {
          use(N.Lhs, I);
          break;
        }
        useAll(N.Lhs, First, I - First + 1);
        I = First;
        break;
      }
      case Op::PackSigned:
      case Op::PackUnsigned: {
        const unsigned Half = Size / 2;
        const PackedElement From = packedElement(N, I / Half);
        const NodeId Operand = From.IsRhs ? N.Rhs : N.Lhs;
        const unsigned First = From.Number * Size;
        // The sign stays the same, whatever the number is.
        if (N.Opcode == Op::PackSigned && I % Half == Half - 1)
          use(Operand, First + Size - 1);
        else
          useAll(Operand, First, Size);
        break;
      }
      case Op::Blend: {
        const unsigned Sign = I / Size * Size + Size - 1;
        const Literals::Id IsSet = Bits.find(N.Third)->second[Sign];
        use(N.Third, Sign);
        if (IsSet != Literals::True)
          use(N.Lhs, I);
        if (IsSet != Literals::False)
          use(N.Rhs, I);
        break;
      }
      case Op::ShuffleBytes:
      case Op::PermuteElements:
      case Op::PermuteTwo: {
        const PositionedBit P = positionedBit(N, I);
        if (P.IsZero) {
          use(N.Rhs, *P.IsZero);
          if (Rhs[*P.IsZero] == Literals::True)
            break;
        }
        for (unsigned Bit : P.Position)
          use(N.Rhs, Bit);
        for (unsigned Source : possibleSources(P, Rhs))
          if (Source < N.Width)
            use(N.Lhs, Source);
          else
            use(N.Third, Source - N.Width);
        break;
      }
      default:
        llvm_unreachable("handled above");
      }
    }
  }

  /// Leaves out operands that make no difference with what is known about the
  /// others.
  void useForTernary(const Node &N, unsigned I) {
    const auto Operands = operands(N);
    unsigned Needed = 7; // as bits
    for (unsigned Left = 0; Left != 3; ++Left) {
      const unsigned Fewer = Needed & ~(1u << Left);
      // The rows that are possible with what is known about the rest. Those
      // that only differ in the operands we leave out have to be the same.
      std::array<std::optional<bool>, 8> Results; // by row, 0 for the others
      const bool IsSame = all_of(seq(8u), [&](unsigned Row) {
        unsigned Key = 0;
        for (unsigned Operand = 0; Operand != 3; ++Operand) {
          if (!(Fewer >> Operand & 1))
            continue;
          const unsigned Bit = Row >> (2 - Operand) & 1;
          const Literals::Id Known = Bits.find(Operands[Operand])->second[I];
          if (Known <= Literals::True && Known != Bit)
            return true;
          Key |= Bit << Operand;
        }
        const bool Result = N.Amount >> Row & 1;
        if (!Results[Key])
          Results[Key] = Result;
        return *Results[Key] == Result;
      });
      if (IsSame)
        Needed = Fewer;
    }
    for (unsigned Operand = 0; Operand != 3; ++Operand)
      if (Needed >> Operand & 1)
        use(Operands[Operand], I);
  }

  void useAll(NodeId Id, unsigned First, unsigned Number) {
    for (unsigned I = 0; I != Number; ++I)
      use(Id, First + I);
  }

  /// For bit \p I of a MultiplyLow, MultiplyHigh or MultiplyHighSigned.
  void useForProduct(const Node &N, unsigned I, ArrayRef<Literals::Id> Lhs,
                     ArrayRef<Literals::Id> Rhs) {
    const unsigned Size = N.ElementBytes * 8, First = I - I % Size;
    // The low bits of a product only depend on those of the factors.
    const unsigned Needed = N.Opcode == Op::MultiplyLow ? I % Size + 1 : Size;
    NodeId Known = N.Rhs, Other = N.Lhs;
    std::optional<uint32_t> Factor = knownNumber(Rhs, First, Size);
    if (!Factor) {
      std::swap(Known, Other);
      Factor = knownNumber(Lhs, First, Size);
    }
    if (!Factor) {
      useAll(N.Lhs, First, Needed);
      useAll(N.Rhs, First, Needed);
      return;
    }
    useAll(Known, First, Size);
    if (!productMovesBits(N.Opcode, *Factor))
      return useAll(Other, First, Needed);
    if (std::optional<unsigned> From =
            bitOfProduct(N.Opcode, *Factor, I % Size))
      use(Other, First + *From);
  }

  /// Bit \p I of a sum without a carry. Returns false if there can be one.
  bool useForMovedProducts(const Node &N, unsigned I,
                           ArrayRef<Literals::Id> Lhs,
                           ArrayRef<Literals::Id> Rhs) {
    const unsigned InElement = I % (N.ElementBytes * 8);
    const auto Products = productsWithoutCarry(N, I - InElement, Lhs, Rhs);
    if (!Products)
      return false;
    for (const ShiftedNumber &P : *Products) {
      useAll(P.IsLhs ? N.Rhs : N.Lhs, P.First, P.Size);
      if (P.IsSigned && !P.IsZero)
        use(P.IsLhs ? N.Lhs : N.Rhs, P.First + P.Size - 1);
      if (const std::optional<unsigned> From = P.source(InElement))
        use(P.IsLhs ? N.Lhs : N.Rhs, *From);
    }
    // Where both have a bit, one is zero. It has to stay that way, or there
    // would be a carry. If both are zero, count on the higher bit of a number:
    // shifts clear those, while the lower ones are often only masked.
    const ShiftedNumber *First = &(*Products)[0], *Second = &(*Products)[1];
    if (First->Shift > Second->Shift)
      std::swap(First, Second);
    for (unsigned J = 0; J != InElement; ++J) {
      const auto A = First->source(J), B = Second->source(J);
      if (!A || !B)
        continue;
      if ((First->IsLhs ? Lhs : Rhs)[*A] == Literals::False)
        use(First->IsLhs ? N.Lhs : N.Rhs, *A);
      else
        use(Second->IsLhs ? N.Lhs : N.Rhs, *B);
    }
    return true;
  }

  /// \p I is the highest bit that we want in its element.
  void useForSumOfProducts(const Node &N, unsigned I,
                           ArrayRef<Literals::Id> Lhs,
                           ArrayRef<Literals::Id> Rhs) {
    const unsigned Size = N.ElementBytes * 8, FactorSize = Size / 2;
    // All bits decide whether a sum of bytes is out of range.
    const unsigned Needed = N.Opcode == Op::MultiplyAddWords
                                ? std::min(I % Size + 1, FactorSize)
                                : FactorSize;
    for (unsigned First : {I - I % Size, I - I % Size + FactorSize}) {
      auto IsZero = [&](ArrayRef<Literals::Id> Bits) {
        return all_of(Bits.slice(First, FactorSize),
                      [](Literals::Id Bit) { return Bit == Literals::False; });
      };
      if (IsZero(Rhs)) {
        useAll(N.Rhs, First, FactorSize);
      } else if (IsZero(Lhs)) {
        useAll(N.Lhs, First, FactorSize);
      } else {
        useAll(N.Lhs, First, Needed);
        useAll(N.Rhs, First, Needed);
      }
    }
  }

  void useForCompare(const Node &N, unsigned First, ArrayRef<Literals::Id> Lhs,
                     ArrayRef<Literals::Id> Rhs) {
    const unsigned Size = N.ElementBytes * 8;
    // If the low bits of Lhs are zero, they are never greater than those of
    // Rhs. The same goes for ones in Rhs. Only one of them can count on that.
    unsigned IgnoredL = 0, IgnoredR = 0;
    if (N.Opcode != Op::CompareEqual) {
      while (IgnoredR != Size - 1 && Lhs[First + IgnoredR] == Literals::False)
        ++IgnoredR;
      while (!IgnoredR && IgnoredL != Size - 1 &&
             Rhs[First + IgnoredL] == Literals::True)
        ++IgnoredL;
    }
    for (unsigned I = 0; I != Size; ++I) {
      if (I >= IgnoredL)
        use(N.Lhs, First + I);
      if (I >= IgnoredR)
        use(N.Rhs, First + I);
    }
  }

  /// Whether \p Other has the same value as \p Id in all bits that are used.
  bool isSame(NodeId Id, ArrayRef<Literals::Id> Other) const {
    const ArrayRef<Literals::Id> Mine = Bits.find(Id)->second;
    const BitSet &Wanted = Used.find(Id)->second;
    return all_of(seq(size_t(0), Mine.size()), [&](unsigned I) {
      return !contains(Wanted, I) || Mine[I] == Other[I];
    });
  }

  /// A constant that can replace \p Id, if that does not take a new load.
  std::optional<NodeId> findConstant(NodeId Id) {
    const Node N = D[Id];
    if (isTest(N.Opcode) || !isInstruction(N))
      return std::nullopt;
    for (Op O : {Op::Zero, Op::Ones})
      if (isSame(Id, SmallVector<Literals::Id, 0>(N.Width, O == Op::Ones)))
        return D.constant(O, N.Width);
    for (NodeId Other : Order)
      if (D[Other].Opcode == Op::Const && D[Other].Width == N.Width &&
          isSame(Id, Bits.find(Other)->second))
        return Other;
    return std::nullopt;
  }

  /// A value that can replace \p Id and is computed anyway, or at least with
  /// fewer operations.
  std::optional<NodeId> findOther(NodeId Id) const {
    const Node &N = D[Id];
    if (!isInstruction(N))
      return std::nullopt;
    auto Fits = [&](NodeId Other) {
      return D[Other].Width == N.Width && !isConstant(D[Other].Opcode) &&
             Ready.lookup(Other) <= Ready.lookup(Id) &&
             isSame(Id, Bits.find(Other)->second);
    };
    if (auto It = Duplicates.find(Id);
        It != Duplicates.end() && Fits(It->second))
      return It->second;
    constexpr unsigned MaxOthers = 16;
    SmallVector<NodeId, MaxOthers + 3> Below(operands(N));
    for (unsigned I = 0; I != Below.size() && I < MaxOthers; ++I) {
      const Node &Other = D[Below[I]];
      if (Fits(Below[I]))
        return Below[I];
      for (NodeId Operand : operands(Other))
        if (!is_contained(Below, Operand))
          Below.push_back(Operand);
    }
    return std::nullopt;
  }

  /// Uses fewer different constants.
  void replaceConstants() {
    SmallVector<NodeId> Kept;
    for (NodeId Id : Order) {
      if (!isConstant(D[Id].Opcode) || !Used.contains(Id))
        continue;
      auto *Same = find_if(Kept, [&](NodeId Other) {
        return D[Other].Width == D[Id].Width &&
               isSame(Id, Bits.find(Other)->second);
      });
      New[Id] = Same == Kept.end() ? Id : *Same;
      if (Same == Kept.end())
        Kept.push_back(Id);
    }
  }

  void build() {
    for (NodeId Id : Order) {
      if (!Used.contains(Id) || New.contains(Id))
        continue;
      if (auto It = Replaced.find(Id); It != Replaced.end()) {
        const NodeId Value = New.lookup(It->second);
        New[Id] = Value;
        continue;
      }
      const Node N = D[Id]; // by value, because D changes
      New[Id] = D.withOperands(N, [&](NodeId Old) {
        auto It = New.find(Old);
        // Something has to be there, even if it does not matter.
        return It != New.end() ? It->second
                               : D.constant(Op::Zero, D[Old].Width);
      });
    }
  }

  Dag &D;
  const ArrayRef<NodeId> Roots;
  const DenseMap<NodeId, unsigned> Ready;
  SmallVector<NodeId> Order; // operands first
  Literals L;
  DenseMap<NodeId, SmallVector<Literals::Id, 0>> Bits;
  DenseMap<NodeId, NodeId> Duplicates; // earlier values with the same bits
  DenseMap<NodeId, BitSet> Used;
  DenseMap<NodeId, NodeId> Replaced; // by values that are not in New yet
  DenseMap<NodeId, NodeId> New;
};

} // namespace

DenseMap<NodeId, BitFacts> bitFacts(Dag &D, ArrayRef<NodeId> Values) {
  const CostModel Costs; // times do not matter
  return UnusedBits(D, Values, Costs).facts();
}

SmallVector<NodeId>
dropUnusedBits(Dag &D, ArrayRef<NodeId> Roots, const CostModel &Costs,
               SmallVectorImpl<std::pair<NodeId, NodeId>> &Equalities) {
  const DenseMap<NodeId, NodeId> New = UnusedBits(D, Roots, Costs).run();
  SmallVector<NodeId> Result =
      map_to_vector(Roots, [&](NodeId Root) { return New.lookup(Root); });
  if (equal(Roots, Result))
    return Result;

  DenseMap<NodeId, unsigned> EqualTo;
  for (auto [Old, Changed, V] :
       zip_equal(Roots, Result, checkBlocks(D, Roots, Result, &EqualTo))) {
    if (V == Verdict::Different)
      report_fatal_error("superopt: dropped a bit that is used");
    if (V == Verdict::Unknown)
      Changed = Old;
  }
  // Most values in between differ in the bits that were dropped. Those that do
  // not can be combined with other changes.
  for (auto [Old, Changed] : New) {
    if (Old == Changed)
      continue;
    auto A = EqualTo.find(Old), B = EqualTo.find(Changed);
    if (A != EqualTo.end() && B != EqualTo.end() && A->second == B->second)
      Equalities.push_back({Old, Changed});
  }
  sort(Equalities);
  return Result;
}

} // namespace superopt
