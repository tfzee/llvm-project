// Finds packs that do not limit anything.
//
// If all numbers fit into half the size, a pack only moves the lower halves of
// its operands. Then it can be merged with the shuffles around it. That is the
// case for the results of comparisons, and behind masks, shifts and shuffles
// that clear the upper halves.

#include "superopt/EGraph.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/Sequence.h"
#include "llvm/Support/MathExtras.h"
#include <cstring>

using namespace llvm;

namespace superopt {

namespace {

class PackFinder {
public:
  PackFinder(const EGraph &G, Dag &D, SmallVectorImpl<Rewrite> &Rewrites)
      : G(G), D(D), Rewrites(Rewrites) {}

  void run() {
    for (ClassId C = 0; C != G.idBound(); ++C)
      for (const Node &N : G.nodes(C))
        if (isPack(N.Opcode))
          simplify(C, N);
  }

private:
  /// The numbers that a pack does not change.
  struct Range {
    unsigned Bytes; // of the operands' elements
    bool IsSigned;

    unsigned halfBits() const { return Bytes * 4; }
    uint64_t largest() const {
      return maskTrailingOnes<uint64_t>(halfBits() - IsSigned);
    }
  };

  void simplify(ClassId C, const Node &N) {
    const Range R = {N.ElementBytes, N.Opcode == Op::PackSigned};
    constexpr unsigned MaxDepth = 3;
    const std::optional<NodeId> Lhs = fitting(N.Lhs, R, MaxDepth);
    const std::optional<NodeId> Rhs = Lhs ? fitting(N.Rhs, R, MaxDepth) : Lhs;
    if (!Rhs)
      return;
    const unsigned Half = N.ElementBytes / 2;
    ByteMask Mask = {};
    for (unsigned Byte = 0; Byte != N.Width / 8u; ++Byte) {
      const PackedElement From = packedElement(N, Byte / Half);
      Mask[Byte] = From.Number * N.ElementBytes + Byte % Half +
                   (From.IsRhs ? FromRhs : 0);
    }
    Rewrites.push_back({C, D.arithmetic(N.Opcode, N.ElementBytes, *Lhs, *Rhs),
                        D.shuffle(N.Width, Mask, *Lhs, *Rhs)});
  }

  NodeId leaf(ClassId C) {
    const Node *K = G.constant(C);
    return K ? D.withOperands(*K, 0, 0) : D.input(C, G.width(C));
  }

  /// Whether \p Test is true for every element of a constant.
  template <typename Function>
  bool allElements(ClassId C, unsigned Bytes, Function Test) const {
    const Node *K = G.constant(C);
    if (!K)
      return false;
    const ByteValue Value = constantValue(*K);
    return all_of(seq(K->Width / 8 / Bytes), [&](unsigned I) {
      uint64_t Element = 0;
      std::memcpy(&Element, &Value[I * Bytes], Bytes);
      return Test(Element);
    });
  }

  /// An expression for \p C that shows that all its elements are in \p R.
  std::optional<NodeId> fitting(ClassId C, const Range &R, unsigned Depth) {
    if (G.constant(C))
      return allElements(C, R.Bytes,
                         [&](uint64_t Element) {
                           const int64_t Number =
                               SignExtend64(Element, R.Bytes * 8);
                           return R.IsSigned ? isIntN(R.halfBits(), Number)
                                             : Element <= R.largest();
                         })
                 ? std::optional(leaf(C))
                 : std::nullopt;
    if (Depth == 0)
      return std::nullopt;
    if (const BitFacts *Facts = G.facts(C)) {
      const unsigned Size = R.Bytes * 8, Half = R.halfBits();
      if (all_of(seq(G.width(C) / Size), [&](unsigned I) {
            return R.IsSigned
                       ? Facts->areSame(I * Size + Half - 1, Size - Half + 1)
                       : Facts->areZero(I * Size + Half, Size - Half);
          }))
        return leaf(C);
    }
    for (const Node &N : G.nodes(C)) {
      if (fitsAlone(N, R))
        return D.withOperands(N, [&](ClassId O) { return leaf(O); });
      if (!hasOperands(N.Opcode) || !isBitwise(N.Opcode))
        continue;
      const std::optional<NodeId> Lhs = fitting(N.Lhs, R, Depth - 1);
      const std::optional<NodeId> Rhs = fitting(N.Rhs, R, Depth - 1);
      // Without a sign, one operand is enough to clear the upper bits.
      const bool OneIsEnough =
          !R.IsSigned && ((N.Opcode == Op::And && (Lhs || Rhs)) ||
                          (N.Opcode == Op::AndN && Rhs));
      const bool HasNegation = N.Opcode == Op::AndN && !R.IsSigned;
      if (OneIsEnough || (Lhs && Rhs && !HasNegation))
        return D.binary(N.Opcode, Lhs ? *Lhs : leaf(N.Lhs),
                        Rhs ? *Rhs : leaf(N.Rhs));
    }
    return std::nullopt;
  }

  /// Whether the results of \p N are in \p R for any operands that are not
  /// constant.
  bool fitsAlone(const Node &N, const Range &R) const {
    const unsigned Half = R.halfBits();
    switch (N.Opcode) {
    case Op::Shuffle:
      // With zeros from the sign of the lower half on.
      return all_of(seq(N.Width / 8u), [&](unsigned Byte) {
        return Byte % R.Bytes < R.Bytes / 2 - R.IsSigned ||
               N.Mask[Byte] == ZeroByte;
      });
    case Op::ShiftRight:
      return N.ElementBytes == R.Bytes && N.Amount >= Half + R.IsSigned;
    case Op::ShiftRightSigned:
      return R.IsSigned && N.ElementBytes == R.Bytes && N.Amount >= Half;
    case Op::SignExtend:
      return R.IsSigned && N.ElementBytes == R.Bytes && N.Amount <= Half;
    case Op::CompareEqual:
    case Op::CompareGreater:
    case Op::CompareGreaterUnsigned:
      return R.IsSigned && N.ElementBytes >= R.Bytes;
    case Op::And:
    case Op::MinUnsigned:
      return (N.Opcode == Op::And || N.ElementBytes == R.Bytes) &&
             any_of(ArrayRef({N.Lhs, N.Rhs}), [&](ClassId Operand) {
               return allElements(Operand, R.Bytes, [&](uint64_t Element) {
                 return Element <= R.largest();
               });
             });
    default:
      return false;
    }
  }

  const EGraph &G;
  Dag &D;
  SmallVectorImpl<Rewrite> &Rewrites;
};

} // namespace

void findPackRewrites(const EGraph &G, Dag &D,
                      SmallVectorImpl<Rewrite> &Rewrites) {
  PackFinder(G, D, Rewrites).run();
}

} // namespace superopt
