#include "superopt/EGraph.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/Sequence.h"
#include "llvm/Support/Endian.h"
#include <optional>
#include <vector>

using namespace llvm;

namespace superopt {

namespace {

constexpr unsigned MaxBits = MaxBytes * 8;

/// One bit of a value: (Copies ? X[Source] : 0) ^ Flip.
struct Bit {
  uint16_t Source = 0;
  /// Bits that a mask cleared still know their source. It shows which shift or
  /// shuffle was behind the mask.
  bool HasSource = false;
  bool Copies = false;
  bool Flip = false;
};
using BitMap = std::array<Bit, MaxBits>;

/// The value of a class as a function of the bits of one other class.
struct View {
  ClassId Base;
  unsigned Ops; // instructions from Base to the class, without constants
  NodeId Expr;
  BitMap Bits;
};

BitMap identity(unsigned Width) {
  BitMap Bits = {};
  for (unsigned I = 0; I != Width; ++I)
    Bits[I] = {static_cast<uint16_t>(I), true, true, false};
  return Bits;
}

BitMap constantBits(const Node &N) {
  const ByteValue Value = constantValue(N);
  BitMap Bits = {};
  for (unsigned I = 0; I != N.Width; ++I)
    Bits[I].Flip = Value[I / 8] >> I % 8 & 1;
  return Bits;
}

/// Returns nothing if the result depends on two different bits.
std::optional<Bit> combine(Op O, const Bit &L, const Bit &R) {
  if (L.Copies && R.Copies && L.Source != R.Source)
    return std::nullopt;
  Bit Result = L.Copies || (!R.Copies && L.HasSource) ? L : R;
  const bool IfClear = evalWord(O, L.Flip, R.Flip) & 1;
  const bool IfSet = evalWord(O, L.Flip ^ L.Copies, R.Flip ^ R.Copies) & 1;
  Result.Copies = IfClear != IfSet;
  Result.Flip = IfClear;
  return Result;
}

/// The bits of \p N for given operands. \p Positions is the second operand of a
/// ShuffleBytes.
std::optional<BitMap> apply(const Node &N, const BitMap &L, const BitMap &R,
                            const Node *Positions) {
  assert(!hasThird(N.Opcode) && "has another operand");
  BitMap Result = {};
  if (isBitwise(N.Opcode)) {
    for (unsigned I = 0; I != N.Width; ++I) {
      std::optional<Bit> B = combine(N.Opcode, L[I], R[I]);
      if (!B)
        return std::nullopt;
      Result[I] = *B;
    }
    return Result;
  }
  if (isShift(N.Opcode)) {
    const unsigned Size = N.ElementBytes * 8;
    for (unsigned I = 0; I != N.Width; ++I) {
      const unsigned InElement = I % Size;
      if (N.Opcode == Op::RotateLeft) {
        Result[I] = L[rotateSource(N, I)];
      } else if (N.Opcode == Op::ShiftLeft) {
        if (InElement >= N.Amount)
          Result[I] = L[I - N.Amount];
      } else if (InElement + N.Amount < Size) {
        Result[I] = L[I + N.Amount];
      } else if (N.Opcode == Op::ShiftRightSigned) {
        Result[I] = L[I - InElement + Size - 1];
      }
    }
    return Result;
  }
  if (N.Opcode == Op::SignExtend) {
    for (unsigned I = 0; I != N.Width; ++I)
      Result[I] = L[signExtendSource(N, I)];
    return Result;
  }
  if (isMultiply(N.Opcode)) {
    // One of the factors is a constant.
    const bool IsKnownL = none_of(ArrayRef(L).take_front(N.Width),
                                  [](Bit B) { return B.Copies; });
    const BitMap &Factors = IsKnownL ? L : R;
    const BitMap &Others = IsKnownL ? R : L;
    const unsigned Size = N.ElementBytes * 8;
    for (unsigned First = 0; First != N.Width; First += Size) {
      uint32_t Factor = 0;
      for (unsigned I = 0; I != Size; ++I)
        Factor |= uint32_t(Factors[First + I].Flip) << I;
      if (!productMovesBits(N.Opcode, Factor))
        return std::nullopt; // adds different bits
      for (unsigned I = 0; I != Size; ++I)
        if (std::optional<unsigned> From = bitOfProduct(N.Opcode, Factor, I))
          Result[First + I] = Others[First + *From];
    }
    return Result;
  }
  const ByteMask Mask = hasPositions(N.Opcode)
                            ? positionSources(N, constantValue(*Positions))
                            : byteSources(N);
  for (unsigned I = 0; I != N.Width; ++I) {
    const unsigned Source = Mask[I / 8];
    if (Source != ZeroByte)
      Result[I] = (Source < FromRhs ? L : R)[Source % FromRhs * 8 + I % 8];
  }
  return Result;
}

/// A constant of which only some bits matter.
struct Pattern {
  ByteValue Value = {}; // 0 where Care is 0
  ByteValue Care = {};

  void set(unsigned I, bool Bit) {
    Value[I / 8] |= Bit << I % 8;
    Care[I / 8] |= 1u << I % 8;
  }
  bool matches(const ByteValue &Other) const {
    return all_of(seq(MaxBytes),
                  [&](unsigned I) { return (Other[I] & Care[I]) == Value[I]; });
  }
};

class BitRewriteFinder {
public:
  BitRewriteFinder(const EGraph &G, Dag &D, bool CanRotate,
                   SmallVectorImpl<Rewrite> &Rewrites)
      : G(G), D(D), CanRotate(CanRotate), Rewrites(Rewrites),
        Constants(G.idBound(), nullptr), Views(G.idBound()) {}

  void run() {
    for (ClassId C = 0; C != G.idBound(); ++C)
      Constants[C] = G.constant(C);
    addViews();
    for (ClassId C = 0; C != G.idBound(); ++C) {
      if (Constants[C])
        continue;
      for (const View &V : drop_begin(Views[C], Views[C].empty() ? 0 : 1))
        simplify(C, V);
      for (const Node &N : G.nodes(C)) {
        if (hasOperands(N.Opcode) &&
            all_of(operands(N), [&](ClassId O) { return Constants[O]; })) {
          fold(C, N);
        } else if (isArithmetic(N.Opcode)) {
          simplifySum(C, N);
        } else if (hasOperands(N.Opcode) && isBitwise(N.Opcode)) {
          moveShiftOutwards(C, N);
          useBlend(C, N);
        } else if (N.Opcode == Op::Blend) {
          simplifyBlend(C, N);
        } else if (N.Opcode == Op::Shuffle) {
          usePositions(C, N);
        } else if (N.Opcode == Op::SignExtend) {
          extendEarlier(C, N);
        } else if (isTest(N.Opcode)) {
          simplifyTest(C, N);
        }
      }
    }
  }

private:
  void add(ClassId C, NodeId From, NodeId To) {
    if (From != To)
      Rewrites.push_back({C, From, To});
  }

  NodeId leaf(ClassId C) {
    return Constants[C] ? D.withOperands(*Constants[C], 0, 0)
                        : D.input(C, G.width(C));
  }

  /// Replaces bits of \p Base that are known to be zero or one.
  BitMap withFacts(ClassId Base, BitMap Bits) const {
    if (const BitFacts *Facts = D.facts(Base))
      for (Bit &B : Bits)
        if (B.Copies && Facts->Same[B.Source] >= BitFacts::Zero) {
          B.Copies = false;
          B.Flip ^= Facts->Same[B.Source] == BitFacts::One;
        }
    return Bits;
  }

  /// Whether \p Bits has the same value as the class \p Base itself because of
  /// what is known about that.
  bool isBase(ClassId Base, const BitMap &Bits) const {
    const BitFacts *Facts = D.facts(Base);
    return Facts && all_of(seq(G.width(Base)), [&](unsigned I) {
             const Bit &B = Bits[I];
             const unsigned Same = Facts->Same[I];
             return B.Copies
                        ? !B.Flip && Facts->Same[B.Source] == Same
                        : Same == (B.Flip ? BitFacts::One : BitFacts::Zero);
           });
  }

  void addViews() {
    // Longer chains get shorter in several rounds. The limits only have to be
    // large enough for a chain that cannot be split into two improvements.
    constexpr unsigned MaxOps = 4;
    constexpr unsigned MaxViews = 8;
    for (ClassId C = 0; C != G.idBound(); ++C)
      // Narrower values are in general purpose registers.
      if (!G.nodes(C).empty() && !Constants[C] && G.width(C) >= 128)
        Views[C].push_back({C, 0, leaf(C), withFacts(C, identity(G.width(C)))});

    bool Changed;
    do {
      Changed = false;
      for (ClassId C = 0; C != G.idBound(); ++C) {
        if (Constants[C])
          continue;
        for (const Node &N : G.nodes(C)) {
          const bool HasView =
              isShift(N.Opcode) || N.Opcode == Op::Shuffle ||
              N.Opcode == Op::InsertVector || N.Opcode == Op::SignExtend ||
              (hasOperands(N.Opcode) && isBitwise(N.Opcode)) ||
              (hasPositions(N.Opcode) && !hasThird(N.Opcode) &&
               Constants[N.Rhs]) ||
              ((N.Opcode == Op::MultiplyLow || N.Opcode == Op::MultiplyHigh ||
                N.Opcode == Op::MultiplyHighSigned) &&
               (Constants[N.Lhs] || Constants[N.Rhs]));
          if (!HasView)
            continue;
          forEachOperandViews(N, [&](const View *L, const View *R) {
            const ClassId Base = (L ? L : R)->Base;
            const unsigned Ops = isInstruction(N) + (L ? L->Ops : 0) +
                                 (R && N.Lhs != N.Rhs ? R->Ops : 0);
            if (Ops > MaxOps || Views[C].size() == MaxViews ||
                any_of(Views[C], [&](const View &V) { return V.Base == Base; }))
              return;
            std::optional<BitMap> Bits =
                apply(N, L ? L->Bits : constantBits(*Constants[N.Lhs]),
                      R ? R->Bits : constantBits(*Constants[N.Rhs]),
                      Constants[N.Rhs]);
            if (!Bits)
              return;
            NodeId Expr = D.withOperands(N, L ? L->Expr : leaf(N.Lhs),
                                         R ? R->Expr : leaf(N.Rhs));
            New.push_back({Base, Ops, Expr, *Bits});
          });
          // Only now, because the callback has references to other views.
          for (View &V : New) {
            if (Views[C].size() == MaxViews ||
                any_of(Views[C],
                       [&](const View &O) { return O.Base == V.Base; }))
              continue;
            Views[C].push_back(std::move(V));
            Changed = true;
          }
          New.clear();
        }
      }
    } while (Changed);
  }

  /// Calls \p Visit with all views of the operands that have the same base, and
  /// with null for constant operands.
  void
  forEachOperandViews(const Node &N,
                      function_ref<void(const View *, const View *)> Visit) {
    if (Constants[N.Lhs] && Constants[N.Rhs])
      return;
    if (Constants[N.Lhs]) {
      for (const View &R : Views[N.Rhs])
        Visit(nullptr, &R);
      return;
    }
    for (const View &L : Views[N.Lhs]) {
      if (Constants[N.Rhs])
        Visit(&L, nullptr);
      else if (const View *R =
                   find_if(Views[N.Rhs],
                           [&](const View &R) { return R.Base == L.Base; });
               R != Views[N.Rhs].end())
        Visit(&L, R);
    }
  }

  /// What the sign extension \p N makes of a class, if that is a value that the
  /// graph has: for masks, packing and extending cancel each other.
  struct Extended {
    NodeId From, To;
  };
  std::optional<Extended> extended(const Node &N, ClassId C) {
    for (const View &V : Views[C]) {
      if (G.width(V.Base) != N.Width)
        continue;
      const std::optional<BitMap> Bits = apply(N, V.Bits, V.Bits, nullptr);
      if (isBase(V.Base, *Bits))
        return Extended{V.Expr, leaf(V.Base)};
    }
    return std::nullopt;
  }

  /// Logic of packed masks that are extended again is the logic of the masks.
  void extendEarlier(ClassId C, const Node &N) {
    for (const Node &Logic : G.nodes(N.Lhs)) {
      if (!hasOperands(Logic.Opcode) || !isBitwise(Logic.Opcode))
        continue;
      const std::optional<Extended> L = extended(N, Logic.Lhs),
                                    R = extended(N, Logic.Rhs);
      if (!L && !R)
        continue;
      auto Part = [&](const std::optional<Extended> &Known, ClassId Operand) {
        if (Known)
          return *Known;
        const NodeId Value = leaf(Operand);
        return Extended{Value, D.withOperands(N, Value, Value)};
      };
      const Extended A = Part(L, Logic.Lhs), B = Part(R, Logic.Rhs);
      const NodeId From = D.binary(Logic.Opcode, A.From, B.From);
      add(C, D.withOperands(N, From, From), D.binary(Logic.Opcode, A.To, B.To));
    }
  }

  void fold(ClassId C, const Node &N) {
    const NodeId From = D.withOperands(N, [&](ClassId O) { return leaf(O); });
    add(C, From, D.constant(N.Width, *evaluateConstant(D, From)));
  }

  /// A constant that matches \p P: one that the graph has, or a new one.
  NodeId constantFor(unsigned Width, const Pattern &P) {
    if (std::optional<NodeId> Known = knownConstant(Width, P))
      return *Known;
    return D.constant(Width, P.Value);
  }
  std::optional<NodeId> knownConstant(unsigned Width, const Pattern &P) {
    for (const Node *N : Constants)
      if (N && N->Width == Width && P.matches(constantValue(*N)))
        return D.withOperands(*N, 0, 0);
    return std::nullopt;
  }

  /// Tries to compute \p V with a single shift or shuffle of its base and then
  /// one operation with a constant, or two if that is not enough.
  void simplify(ClassId C, const View &V) {
    const unsigned Width = G.width(C);
    if (G.width(V.Base) == Width && isBase(V.Base, V.Bits))
      return add(C, V.Expr, leaf(V.Base));
    const auto Bits = ArrayRef(V.Bits).take_front(Width);
    if (none_of(Bits, [](const Bit &B) { return B.Copies; })) {
      Pattern P;
      for (unsigned I = 0; I != Width; ++I)
        P.set(I, Bits[I].Flip);
      add(C, V.Expr, D.constant(Width, P.Value));
      return;
    }
    // Bits that are masked out in the end can come from where they came from
    // before, which keeps the shuffle simple, or be zero right away, which can
    // make the mask unnecessary.
    SmallVector<NodeId> Movers;
    for (bool UseMaskedBits : {true, false})
      findMovers(V, Width, UseMaskedBits, Movers);
    for (NodeId Mover : Movers)
      applyConstants(C, V, Mover);
  }

  /// Appends expressions that move bits of the base to where \p V has them.
  void findMovers(const View &V, unsigned Width, bool UseMaskedBits,
                  SmallVectorImpl<NodeId> &Movers) {
    const NodeId Base = leaf(V.Base);
    const unsigned BaseWidth = G.width(V.Base);
    auto Add = [&](NodeId Id) {
      if (!is_contained(Movers, Id))
        Movers.push_back(Id);
    };

    SmallVector<std::pair<int, int>, MaxBits> Moves; // from, to
    for (unsigned I = 0; I != Width; ++I)
      if (const Bit &B = V.Bits[I]; B.Copies || (UseMaskedBits && B.HasSource))
        Moves.push_back({B.Source, I});

    auto Distance = [](const std::pair<int, int> &M) {
      return M.first - M.second;
    };
    const int First = Distance(Moves.front());
    const bool SameDistance =
        all_of(Moves, [&](const auto &M) { return Distance(M) == First; });
    if (BaseWidth == Width && SameDistance && First == 0) {
      Add(Base);
      if (UseMaskedBits)
        return;
    }

    ByteMask Mask;
    Mask.fill(ZeroByte);
    const bool MovesBytes = all_of(Moves, [&](const std::pair<int, int> &M) {
      uint8_t &Source = Mask[M.second / 8];
      if (M.first % 8 != M.second % 8 ||
          (Source != ZeroByte && Source != M.first / 8))
        return false;
      Source = M.first / 8;
      return true;
    });
    if (MovesBytes)
      Add(D.shuffle(Width, Mask, Base, Base));
    else if (BaseWidth == 128)
      for (unsigned Bytes : {2, 4, 8})
        for (unsigned From = 8; From != Bytes * 8; From *= 2) {
          if (Width / 8 / Bytes * From > BaseWidth)
            break; // not enough elements
          const NodeId Extended = D.signExtend(Width, Bytes, From, Base);
          if (all_of(Moves, [&](const std::pair<int, int> &M) {
                return int(signExtendSource(D[Extended], M.second)) == M.first;
              }))
            Add(Extended);
        }

    if (BaseWidth != Width || (SameDistance && First == 0))
      return;
    // The smallest elements that work. Others would compute the same.
    for (int Bytes : {2, 4, 8}) {
      const int Size = Bytes * 8;
      if (!all_of(Moves, [&](const std::pair<int, int> &M) {
            return M.first / Size == M.second / Size;
          }))
        continue;
      if (SameDistance)
        return Add(D.shift(First < 0 ? Op::ShiftLeft : Op::ShiftRight, Bytes,
                           std::abs(First), Base));
      // Copies of the sign bit move less than the others.
      int Amount = 0;
      for (const auto &M : Moves)
        Amount = std::max(Amount, Distance(M));
      if (Bytes != 8 && all_of(Moves, [&](const std::pair<int, int> &M) {
            return M.first % Size ==
                   std::min(M.second % Size + Amount, Size - 1);
          }))
        return Add(D.shift(Op::ShiftRightSigned, Bytes, Amount, Base));
    }
    if (CanRotate && !MovesBytes)
      for (int Bytes : {4, 8}) {
        const int Size = Bytes * 8, Amount = (Size - First % Size) % Size;
        if (all_of(Moves, [&](const std::pair<int, int> &M) {
              return M.first / Size == M.second / Size &&
                     (M.first + Amount) % Size == M.second % Size;
            }))
          return Add(D.shift(Op::RotateLeft, Bytes, Amount, Base));
      }
    if (!MovesBytes && !findMultiply(Moves, Width, Base, Movers))
      findSignedMultiply(Moves, Width, Base, Movers);
  }

  /// A multiplication by powers of two shifts every element by another
  /// distance: to the left, or to the right if we take the high half. Returns
  /// false if there is none.
  bool findMultiply(ArrayRef<std::pair<int, int>> Moves, unsigned Width,
                    NodeId Base, SmallVectorImpl<NodeId> &Movers) {
    const bool IsLeft = Moves.front().first <= Moves.front().second;
    // Zero where nothing moves. Reusing a constant with another number there
    // would add bits together.
    Pattern Factors;
    std::fill_n(Factors.Care.begin(), Width / 8, 0xff);
    BitVector IsKnown(Width / 16);
    for (const auto &[From, To] : Moves) {
      const int Element = To / 16, Distance = From - To;
      if (From / 16 != Element || (Distance <= 0) != IsLeft)
        return false;
      const uint16_t Factor = 1u << (IsLeft ? -Distance : 16 - Distance);
      uint8_t *Known = &Factors.Value[Element * 2];
      if (IsKnown[Element] && support::endian::read16le(Known) != Factor)
        return false;
      support::endian::write16le(Known, Factor);
      IsKnown.set(Element);
    }
    addMultiply(IsLeft ? Op::MultiplyLow : Op::MultiplyHigh, Width, Base,
                Factors, Movers);
    return true;
  }

  /// The same for signed shifts to the right, by 2 or more: the factor for 1
  /// would be negative.
  void findSignedMultiply(ArrayRef<std::pair<int, int>> Moves, unsigned Width,
                          NodeId Base, SmallVectorImpl<NodeId> &Movers) {
    // Copies of the sign bit move less than the others.
    SmallVector<int, MaxBytes / 2> Amounts(Width / 16, 0);
    for (const auto &[From, To] : Moves) {
      if (From / 16 != To / 16)
        return;
      Amounts[To / 16] = std::max(Amounts[To / 16], From - To);
    }
    Pattern Factors;
    std::fill_n(Factors.Care.begin(), Width / 8, 0xff);
    for (const auto &[From, To] : Moves) {
      const int Amount = Amounts[To / 16];
      if (Amount < 2 || From % 16 != std::min(To % 16 + Amount, 15))
        return;
      support::endian::write16le(&Factors.Value[To / 16 * 2],
                                 1u << (16 - Amount));
    }
    addMultiply(Op::MultiplyHighSigned, Width, Base, Factors, Movers);
  }

  void addMultiply(Op O, unsigned Width, NodeId Base, const Pattern &Factors,
                   SmallVectorImpl<NodeId> &Movers) {
    const NodeId Mover = D.arithmetic(O, 2, Base, constantFor(Width, Factors));
    if (!is_contained(Movers, Mover))
      Movers.push_back(Mover);
  }

  /// Computes \p V, which has bits that \p Mover does not clear, by clearing
  /// them before they move. That can be a blend with zero, which needs no load.
  /// \p Moved is where \p Mover takes its bits from.
  void clearBeforeMoving(ClassId C, const View &V, NodeId Mover,
                         const BitMap &Moved) {
    const Node M = D[Mover]; // by value, because D changes
    const unsigned Width = M.Width;
    if ((!isShift(M.Opcode) && !isMultiply(M.Opcode)) ||
        G.width(V.Base) != Width)
      return;
    BitVector IsNeeded(MaxBytes), IsUnwanted(MaxBytes); // bytes of the base
    for (unsigned I = 0; I != Width; ++I)
      if (Moved[I].Copies || Moved[I].Flip) // else, it is zero anyway
        (V.Bits[I].Copies || V.Bits[I].Flip ? IsNeeded : IsUnwanted)
            .set(Moved[I].Source / 8);
    // Instructions that blend with fixed positions have elements of 2 bytes or
    // more.
    for (unsigned Bytes : {8, 4, 2}) {
      ByteMask Mask = {};
      const bool Fits = all_of(seq(Width / 8 / Bytes), [&](unsigned Element) {
        const unsigned First = Element * Bytes, End = First + Bytes;
        const bool Clears = IsUnwanted.find_first_in(First, End) != -1;
        for (unsigned Byte = First; Byte != End; ++Byte)
          Mask[Byte] = Byte + (Clears ? FromRhs : 0);
        return !Clears || IsNeeded.find_first_in(First, End) == -1;
      });
      if (!Fits)
        continue;
      const NodeId Cleared =
          D.shuffle(Width, Mask, leaf(V.Base), D.constant(Op::Zero, Width));
      return add(
          C, V.Expr,
          D.withOperands(M, Cleared, isShift(M.Opcode) ? Cleared : M.Rhs));
    }
  }

  /// Computes \p V from \p Mover, which has all its bits in the right place.
  void applyConstants(ClassId C, const View &V, NodeId Mover) {
    const unsigned Width = G.width(C);
    const unsigned MoverOps = isInstruction(D[Mover]);
    if (MoverOps > V.Ops)
      return;
    const BitMap Base = withFacts(V.Base, identity(G.width(V.Base)));
    // Some have a constant as their second operand.
    const Node &M = D[Mover];
    const BitMap Moved =
        M.Opcode == Op::Input
            ? Base
            : *apply(M, Base,
                     isConstant(D[M.Rhs].Opcode) ? constantBits(D[M.Rhs])
                                                 : Base,
                     nullptr);
    // A constant for each operation, and whether that operation is enough.
    Pattern And, Or, Xor, AndN;
    Pattern XorAfterAnd; // if it takes both
    bool NeedsFlip = false;
    bool CanAnd = true, CanOr = true, CanXor = true, CanAndN = true;
    for (unsigned I = 0; I != Width; ++I) {
      const Bit &Want = V.Bits[I];
      const bool IsCopy = Moved[I].Copies;
      const bool IsCleared = IsCopy && !Want.Copies;
      if (!IsCopy && Moved[I].Flip) { // always one
        And.set(I, Want.Flip);
        Xor.set(I, !Want.Flip);
        XorAfterAnd.set(I, false);
        NeedsFlip |= !Want.Flip;
        CanOr &= Want.Flip;
        CanAndN &= !Want.Flip;
        continue;
      }
      if (IsCopy)
        And.set(I, Want.Copies);
      Or.set(I, Want.Flip);
      Xor.set(I, Want.Flip);
      XorAfterAnd.set(I, Want.Flip);
      AndN.set(I, Want.Flip);
      NeedsFlip |= Want.Flip;
      CanAnd &= !Want.Flip;
      CanOr &= Want.Copies ? !Want.Flip : !IsCleared || Want.Flip;
      CanXor &= !IsCleared;
      CanAndN &= Want.Copies ? Want.Flip : !IsCleared || !Want.Flip;
    }
    if (CanXor && !NeedsFlip)
      return add(C, V.Expr, Mover);
    if (MoverOps + 1 > V.Ops)
      return;
    if (CanAnd) {
      add(C, V.Expr, D.binary(Op::And, Mover, constantFor(Width, And)));
      // The other way to mask is only worth it if it saves a constant.
      Pattern Not = And;
      for (unsigned I = 0; I != MaxBytes; ++I)
        Not.Value[I] = ~And.Value[I] & And.Care[I];
      if (std::optional<NodeId> Known = knownConstant(Width, Not))
        add(C, V.Expr, D.binary(Op::AndN, *Known, Mover));
      clearBeforeMoving(C, V, Mover, Moved);
    }
    if (CanOr)
      add(C, V.Expr, D.binary(Op::Or, Mover, constantFor(Width, Or)));
    if (CanXor)
      add(C, V.Expr, D.binary(Op::Xor, Mover, constantFor(Width, Xor)));
    if (CanAndN)
      add(C, V.Expr, D.binary(Op::AndN, Mover, constantFor(Width, AndN)));
    if (CanAnd || CanOr || CanXor || CanAndN || MoverOps + 2 > V.Ops)
      return;
    const NodeId Masked = D.binary(Op::And, Mover, constantFor(Width, And));
    add(C, V.Expr, D.binary(Op::Xor, Masked, constantFor(Width, XorAfterAnd)));
  }

  /// A value as X + Constant or Constant - X.
  struct Offset {
    std::optional<ClassId> X; // nothing for 0
    bool IsNegated;
    NodeId Constant;
    NodeId Expr;
  };

  NodeId compute(Op O, unsigned ElementBytes, NodeId L, NodeId R) {
    const NodeId Id = D.arithmetic(O, ElementBytes, L, R);
    return D.constant(D[Id].Width, *evaluateConstant(D, Id));
  }

  SmallVector<Offset, 2> offsets(ClassId C, unsigned ElementBytes) {
    const NodeId Zero = D.constant(Op::Zero, G.width(C));
    if (Constants[C])
      return {{std::nullopt, false, leaf(C), leaf(C)}};
    SmallVector<Offset, 2> Result = {{C, false, Zero, leaf(C)}};
    for (const Node &N : G.nodes(C)) {
      if (!isArithmetic(N.Opcode) || N.ElementBytes != ElementBytes ||
          !Constants[N.Lhs] == !Constants[N.Rhs])
        continue;
      const bool IsLhs = Constants[N.Lhs];
      const bool IsSubtract = N.Opcode == Op::Subtract;
      NodeId Constant = leaf(IsLhs ? N.Lhs : N.Rhs);
      if (IsSubtract && !IsLhs)
        Constant = compute(Op::Subtract, ElementBytes, Zero, Constant);
      Result.push_back({IsLhs ? N.Rhs : N.Lhs, IsSubtract && IsLhs, Constant,
                        D.withOperands(N, leaf(N.Lhs), leaf(N.Rhs))});
    }
    return Result;
  }

  void simplifySum(ClassId C, const Node &N) {
    const unsigned Bytes = N.ElementBytes;
    if (N.Opcode == Op::Add) {
      if (N.Lhs == N.Rhs && Bytes > 1)
        add(C, D.withOperands(N, leaf(N.Lhs), leaf(N.Lhs)),
            D.shift(Op::ShiftLeft, Bytes, 1, leaf(N.Lhs)));
      addWithoutCarry(C, N);
    }
    moveShiftOutwards(C, N);

    const NodeId Zero = D.constant(Op::Zero, N.Width);
    auto Compute = [&](Op O, NodeId L, NodeId R) {
      return D.arithmetic(O, Bytes, L, R);
    };
    const SmallVector<Offset, 2> Rs = offsets(N.Rhs, Bytes);
    for (const Offset &L : offsets(N.Lhs, Bytes)) {
      for (const Offset &R : Rs) {
        const NodeId From = D.withOperands(N, L.Expr, R.Expr);
        const NodeId Constant =
            compute(N.Opcode, Bytes, L.Constant, R.Constant);
        SmallVector<NodeId, 2> Added, Subtracted;
        if (L.X)
          (L.IsNegated ? Subtracted : Added).push_back(leaf(*L.X));
        if (R.X)
          (R.IsNegated != (N.Opcode == Op::Subtract) ? Subtracted : Added)
              .push_back(leaf(*R.X));
        const bool HasTwo = Added.size() + Subtracted.size() == 2;
        // Moving a single constant to another place is left to orderSums.
        if (HasTwo && Constant != Zero &&
            (L.Constant == Zero || R.Constant == Zero))
          continue;

        if (Added.empty()) {
          const NodeId Sum =
              HasTwo ? Compute(Op::Add, Subtracted[0], Subtracted[1])
                     : Subtracted[0];
          add(C, From, Compute(Op::Subtract, Constant, Sum));
          continue;
        }
        NodeId Sum = Added[0];
        if (HasTwo)
          Sum = Subtracted.empty()
                    ? Compute(Op::Add, Added[0], Added[1])
                    : Compute(Op::Subtract, Added[0], Subtracted[0]);
        if (Constant == Zero) {
          add(C, From, Sum);
          continue;
        }
        add(C, From, Compute(Op::Add, Sum, Constant));
        // The other way round if that saves a constant.
        Pattern Negated;
        Negated.Value =
            constantValue(D[compute(Op::Subtract, Bytes, Zero, Constant)]);
        std::fill_n(Negated.Care.begin(), N.Width / 8, 0xff);
        if (std::optional<NodeId> Known = knownConstant(N.Width, Negated))
          add(C, From, Compute(Op::Subtract, Sum, *Known));
      }
    }
  }

  /// Additions are the same as OR if no bit is set in both operands.
  void addWithoutCarry(ClassId C, const Node &N) {
    auto IsClear = [](const Bit &B) { return !B.Copies && !B.Flip; };
    auto WithConstant = [&](ClassId Operand) {
      SmallVector<std::pair<NodeId, BitMap>, 0> Result;
      if (const Node *K = Constants[Operand])
        Result.push_back({leaf(Operand), constantBits(*K)});
      for (const View &V : Views[Operand])
        if (V.Ops || D.facts(Operand)) // else, every bit can be set
          Result.push_back({V.Expr, V.Bits});
      return Result;
    };
    const auto Rs = WithConstant(N.Rhs);
    if (Rs.empty())
      return;
    for (const auto &[L, LBits] : WithConstant(N.Lhs))
      for (const auto &[R, RBits] : Rs)
        if (all_of(seq<unsigned>(0, N.Width),
                   [&, &LBits = LBits, &RBits = RBits](unsigned I) {
                     return IsClear(LBits[I]) || IsClear(RBits[I]);
                   }))
          return add(C, D.withOperands(N, L, R), D.binary(Op::Or, L, R));
  }

  /// Shifting two values by the same amount can wait until after the operation.
  /// Bits that move to the right would lose the carry of an addition.
  void moveShiftOutwards(ClassId C, const Node &N) {
    for (const Node &L : G.nodes(N.Lhs)) {
      if (!isShift(L.Opcode) ||
          (isArithmetic(N.Opcode) &&
           (L.Opcode != Op::ShiftLeft || L.ElementBytes != N.ElementBytes)))
        continue;
      for (const Node &R : G.nodes(N.Rhs)) {
        if (R.Opcode != L.Opcode || R.ElementBytes != L.ElementBytes ||
            R.Amount != L.Amount)
          continue;
        const NodeId A = leaf(L.Lhs), B = leaf(R.Lhs);
        add(C,
            D.withOperands(N, D.withOperands(L, A, A), D.withOperands(R, B, B)),
            D.shift(L.Opcode, L.ElementBytes, L.Amount,
                    D.withOperands(N, A, B)));
      }
    }
  }

  /// A value as the AND of others, or the inverse of a value.
  struct Conjunction {
    NodeId Expr;
    SmallVector<std::pair<ClassId, bool>, 4> Terms; // whether it is inverted
  };

  /// The ways to see \p C, or its inverse, as an AND.
  SmallVector<Conjunction> conjunctions(ClassId C, bool IsInverted,
                                        unsigned Depth = 2) {
    constexpr unsigned MaxConjunctions = 8;
    SmallVector<Conjunction> Result;
    Result.push_back({leaf(C), {{C, IsInverted}}});
    if (Constants[C] || !Depth)
      return Result;
    for (const Node &N : G.nodes(C)) {
      if (N.Opcode == Op::Xor) {
        for (auto [Value, Ones] : {std::pair(N.Lhs, N.Rhs), {N.Rhs, N.Lhs}}) {
          if (!Constants[Ones] || Constants[Ones]->Opcode != Op::Ones)
            continue;
          for (const Conjunction &Part :
               conjunctions(Value, !IsInverted, Depth - 1))
            Result.push_back(
                {D.binary(Op::Xor, Part.Expr, leaf(Ones)), Part.Terms});
        }
      } else if (!IsInverted && (N.Opcode == Op::And || N.Opcode == Op::AndN)) {
        const auto Rs = conjunctions(N.Rhs, false, Depth - 1);
        for (const Conjunction &L :
             conjunctions(N.Lhs, N.Opcode == Op::AndN, Depth - 1))
          for (const Conjunction &R : Rs) {
            Conjunction Both{D.binary(N.Opcode, L.Expr, R.Expr), L.Terms};
            append_range(Both.Terms, R.Terms);
            Result.push_back(std::move(Both));
          }
      }
      if (Result.size() > MaxConjunctions)
        break;
    }
    return Result;
  }

  /// Tests compute the AND of their operands themselves, also with one of them
  /// inverted, and some only look at sign bits. The other flag can be the
  /// better one.
  void simplifyTest(ClassId C, const Node &N) {
    const auto Rs = conjunctions(N.Rhs, false);
    for (const Conjunction &L : conjunctions(N.Lhs, N.Opcode == Op::TestCarry))
      for (const Conjunction &R : Rs)
        if (N.Lhs != N.Rhs || N.Opcode != Op::TestZero || L.Expr == R.Expr)
          simplifyTest(C, N, L, R);
  }

  void simplifyTest(ClassId C, const Node &N, const Conjunction &L,
                    const Conjunction &R) {
    const unsigned Bytes = N.SourceBytes;
    // The bits that count if a test looks at elements of this size.
    auto BitsFor = [&](unsigned ElementBytes) {
      ByteValue Result = {};
      for (unsigned Byte = 0; Byte != Bytes; ++Byte) {
        if (ElementBytes == 0)
          Result[Byte] = 0xff;
        else if (Byte % ElementBytes == ElementBytes - 1)
          Result[Byte] = 0x80;
      }
      return Result;
    };
    ByteValue Counts = BitsFor(N.ElementBytes);
    SmallVector<ClassId, 4> Values[2]; // that are not constant, by inversion
    for (const Conjunction *Part : {&L, &R}) {
      for (auto [Term, IsInverted] : Part->Terms) {
        if (!Constants[Term]) {
          if (!is_contained(Values[IsInverted], Term))
            Values[IsInverted].push_back(Term);
          continue;
        }
        const ByteValue Mask = constantValue(*Constants[Term]);
        for (unsigned Byte = 0; Byte != Bytes; ++Byte)
          Counts[Byte] &= IsInverted ? ~Mask[Byte] : Mask[Byte];
      }
    }
    const unsigned NumPlain = Values[0].size(), NumInverted = Values[1].size();
    if (NumPlain == 0 || NumPlain + NumInverted > 2)
      return;
    for (unsigned ElementBytes : {0, 4, 8}) {
      if (Counts != BitsFor(ElementBytes))
        continue;
      const NodeId First = leaf(Values[0].front());
      const NodeId To = NumInverted ? D.test(Op::TestCarry, ElementBytes,
                                             leaf(Values[1].front()), First)
                                    : D.test(Op::TestZero, ElementBytes, First,
                                             leaf(Values[0].back()));
      return add(C, D.withOperands(N, L.Expr, R.Expr), To);
    }
  }

  /// The operation behind \p C if all bits of a byte are always the same, so
  /// that it does not matter which one selects.
  std::optional<NodeId> asSelector(ClassId C) {
    if (const BitFacts *Facts = D.facts(C))
      if (all_of(seq(G.width(C) / 8),
                 [&](unsigned Byte) { return Facts->areSame(Byte * 8, 8); }))
        return leaf(C);
    for (const Node &N : G.nodes(C))
      if (isCompare(N.Opcode) || (N.Opcode == Op::ShiftRightSigned &&
                                  N.Amount == N.ElementBytes * 8 - 1))
        return D.withOperands(N, [&](ClassId O) { return leaf(O); });
    return std::nullopt;
  }

  /// Finds logic that picks every byte from one of two values.
  void useBlend(ClassId C, const Node &N) {
    const NodeId Zero = D.constant(Op::Zero, N.Width);
    if (N.Opcode == Op::Or || N.Opcode == Op::Xor) {
      // (Selector & A) | (~Selector & B)
      for (auto [L, R] : {std::pair(N.Lhs, N.Rhs), {N.Rhs, N.Lhs}})
        for (const Node &IfSet : G.nodes(L))
          for (const Node &IfClear : G.nodes(R))
            for (auto [S, Set] :
                 {std::pair(IfSet.Lhs, IfSet.Rhs), {IfSet.Rhs, IfSet.Lhs}}) {
              if (IfSet.Opcode != Op::And || IfClear.Opcode != Op::AndN ||
                  IfClear.Lhs != S)
                continue;
              const std::optional<NodeId> Selector = asSelector(S);
              if (!Selector)
                continue;
              const NodeId A = leaf(Set), B = leaf(IfClear.Rhs);
              add(C,
                  D.binary(N.Opcode, D.binary(Op::And, *Selector, A),
                           D.binary(Op::AndN, *Selector, B)),
                  D.blend(1, B, A, *Selector));
            }
      return;
    }
    // A mask from the signs of bytes: the instruction looks at them itself.
    for (auto [S, Other] : {std::pair(N.Lhs, N.Rhs), {N.Rhs, N.Lhs}}) {
      for (const Node &Sign : G.nodes(S)) {
        if (Sign.Opcode != Op::CompareGreater || Sign.ElementBytes != 1 ||
            !Constants[Sign.Lhs] || Constants[Sign.Lhs]->Opcode != Op::Zero)
          continue;
        const NodeId Value = leaf(Other), Selector = leaf(Sign.Rhs);
        const NodeId Mask = D.withOperands(Sign, Zero, Selector);
        const bool IfSet = N.Opcode == Op::And;
        add(C, D.binary(N.Opcode, Mask, Value),
            D.blend(1, IfSet ? Zero : Value, IfSet ? Value : Zero, Selector));
      }
      if (N.Opcode == Op::AndN)
        return; // only the first operand is a mask
    }
  }

  void simplifyBlend(ClassId C, const Node &N) {
    const NodeId From = D.withOperands(N, [&](ClassId O) { return leaf(O); });
    if (N.Lhs == N.Rhs)
      return add(C, From, leaf(N.Lhs));
    if (!Constants[N.Third])
      return;
    const ByteValue Selector = constantValue(*Constants[N.Third]);
    ByteMask Mask = {};
    for (unsigned Byte = 0; Byte != N.Width / 8u; ++Byte) {
      const unsigned Sign = Byte / N.ElementBytes * N.ElementBytes +
                            N.ElementBytes - 1; // the byte that has it
      Mask[Byte] = Byte + (Selector[Sign] & 0x80 ? FromRhs : 0);
    }
    add(C, From, D.shuffle(N.Width, Mask, leaf(N.Lhs), leaf(N.Rhs)));
  }

  /// PSHUFB computes every shuffle of one operand within 16 bytes. It needs a
  /// constant, so it can only help if there are some already, and it is no
  /// better than a mask.
  void usePositions(ClassId C, const Node &N) {
    const unsigned Bytes = N.Width / 8;
    if (N.Lhs != N.Rhs || isLowHalf(N) || G.width(N.Lhs) < N.Width ||
        none_of(Constants,
                [](const Node *K) { return K && K->Opcode == Op::Const; }) ||
        any_of(G.nodes(C), [&](const Node &O) {
          return O.Opcode == Op::And && (O.Lhs == N.Lhs || O.Rhs == N.Lhs);
        }))
      return;
    Pattern Positions;
    ByteMask LowPart = {};
    for (unsigned Byte = 0; Byte != Bytes; ++Byte) {
      LowPart[Byte] = Byte;
      const unsigned Source = N.Mask[Byte];
      if (Source == ZeroByte) {
        Positions.Value[Byte] = Positions.Care[Byte] = 0x80;
        continue;
      }
      if (Source / 16 != Byte / 16)
        return;
      Positions.Value[Byte] = Source % 16;
      Positions.Care[Byte] = 0x8f;
    }
    const NodeId Operand = leaf(N.Lhs);
    add(C, D.withOperands(N, Operand, Operand),
        D.shuffleBytes(D.shuffle(N.Width, LowPart, Operand, Operand),
                       constantFor(N.Width, Positions)));
  }

  const EGraph &G;
  Dag &D;
  const bool CanRotate;
  SmallVectorImpl<Rewrite> &Rewrites;
  std::vector<const Node *> Constants;     // by class, null if not constant
  std::vector<SmallVector<View, 0>> Views; // by class, first the class itself
  SmallVector<View, 0> New;
};

} // namespace

void findBitRewrites(const EGraph &G, Dag &D, bool CanRotate,
                     SmallVectorImpl<Rewrite> &Rewrites) {
  // The other rules handle blocks without these.
  for (ClassId C = 0; C != G.idBound(); ++C)
    if (any_of(G.nodes(C), [](const Node &N) {
          return N.Opcode == Op::Const || isShift(N.Opcode) ||
                 isElementwise(N.Opcode) || N.Opcode == Op::MoveMask ||
                 isTest(N.Opcode) || hasPositions(N.Opcode) ||
                 hasThird(N.Opcode);
        }))
      return BitRewriteFinder(G, D, CanRotate, Rewrites).run();
}

} // namespace superopt
