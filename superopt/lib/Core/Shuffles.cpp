#include "superopt/EGraph.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/Sequence.h"
#include "llvm/Support/MathExtras.h"
#include <map>
#include <optional>

using namespace llvm;

namespace superopt {

namespace {

/// One way to get the value of a class: every byte is zero or a byte of one of
/// two other classes.
struct View {
  // An operation that moves bytes, a constant, or null for the class itself.
  const Node *N;
  ClassId Sources[2];
  ByteMask Mask;
};

/// Collects where the bytes of a new shuffle come from.
struct Composer {
  ClassId Sources[2];
  unsigned NumSources = 0;
  ByteMask Mask = {};

  /// Returns false if the shuffle would need a third operand.
  bool set(unsigned Byte, const View &V, unsigned ViewByte) {
    unsigned Source = V.Mask[ViewByte];
    if (Source == ZeroByte) {
      Mask[Byte] = ZeroByte;
      return true;
    }
    ClassId From = V.Sources[Source / FromRhs];
    unsigned I = find(ArrayRef(Sources, NumSources), From) - Sources;
    if (I == 2)
      return false;
    if (I == NumSources)
      Sources[NumSources++] = From;
    Mask[Byte] = I * FromRhs + Source % FromRhs;
    return true;
  }
};

class RewriteFinder {
public:
  RewriteFinder(const EGraph &G, Dag &D, SmallVectorImpl<Rewrite> &Rewrites)
      : G(G), D(D), Rewrites(Rewrites), Views(G.idBound()) {}

  void run() {
    for (ClassId C = 0; C != G.idBound(); ++C)
      if (!G.nodes(C).empty())
        addViews(C);
    addCopies();
    for (ClassId C = 0; C != G.idBound(); ++C) {
      for (const Node &N : G.nodes(C)) {
        if (!hasOperands(N.Opcode))
          continue;
        if (N.Opcode == Op::InsertScalar)
          insertCopy(C, N);
        if (N.Opcode == Op::ScalarToVector)
          moveRepeatedMask(C, N);
        if (movesBytes(N.Opcode))
          composeShuffles(C, N);
        else if (isBitwise(N.Opcode) || isElementwise(N.Opcode))
          mergeWithOperation(C, N);
      }
    }
  }

private:
  void addViews(ClassId C) {
    const unsigned Width = G.width(C);
    View Self{nullptr, {C, C}, {}};
    for (unsigned Byte = 0; Byte != Width / 8; ++Byte)
      Self.Mask[Byte] = Byte;
    if (const Node *Constant = G.constant(C)) {
      // Nothing else can be simpler.
      Self.N = Constant;
      const ByteValue Value = constantValue(*Constant);
      for (unsigned Byte = 0; Byte != Width / 8; ++Byte)
        if (Value[Byte] == 0)
          Self.Mask[Byte] = ZeroByte;
      Views[C] = {Self};
      return;
    }
    for (const Node &N : G.nodes(C)) {
      if (movesBytes(N.Opcode))
        Views[C].push_back({&N, {N.Lhs, N.Rhs}, byteSources(N)});
    }
    Views[C].push_back(Self);
  }

  /// Finds the vectors that only have bytes of one general purpose register.
  void addCopies() {
    bool Changed;
    do {
      Changed = false;
      for (ClassId C = 0; C != G.idBound(); ++C) {
        for (const Node &N : G.nodes(C)) {
          if (Copies.count(C))
            break;
          if (N.Opcode == Op::ScalarToVector) {
            const NodeId Scalar = leaf(N.Lhs);
            Copies[C] = {N.Lhs, D.withOperands(N, Scalar, Scalar),
                         byteSources(N)};
            Changed = true;
          } else if (N.Opcode == Op::Shuffle && N.Lhs == N.Rhs) {
            auto It = Copies.find(N.Lhs);
            if (It == Copies.end())
              continue;
            Copy New = It->second; // before the map grows
            const ByteMask Before = New.Mask;
            New.Expr = D.withOperands(N, New.Expr, New.Expr);
            for (unsigned Byte = 0; Byte != N.Width / 8u; ++Byte)
              New.Mask[Byte] =
                  N.Mask[Byte] == ZeroByte ? ZeroByte : Before[N.Mask[Byte]];
            Copies[C] = New;
            Changed = true;
          }
        }
      }
    } while (Changed);
  }

  /// An insert from a general purpose register is a shuffle if a vector has the
  /// element already. In the same place, that is a blend.
  void insertCopy(ClassId C, const Node &N) {
    for (const auto &[Id, V] : Copies) {
      if (V.Scalar != N.Rhs)
        continue;
      auto HasElement = [&, &V = V](unsigned First) {
        return all_of(seq(unsigned(N.ElementBytes)),
                      [&](unsigned I) { return V.Mask[First + I] == I; });
      };
      const bool IsInPlace = HasElement(N.firstByte());
      if (!IsInPlace && !HasElement(0))
        continue;
      ByteMask Mask = byteSources(N);
      for (unsigned I = 0; I != N.ElementBytes; ++I)
        Mask[N.firstByte() + I] = FromRhs + (IsInPlace ? N.firstByte() : 0) + I;
      const NodeId Vector = leaf(N.Lhs);
      Rewrites.push_back({C, D.withOperands(N, Vector, leaf(N.Rhs)),
                          D.shuffle(N.Width, Mask, Vector, V.Expr)});
    }
  }

  /// If both halves of a register are the same, so are those of its PMOVMSKB.
  /// Then one of them is enough, and a shuffle repeats it.
  void moveRepeatedMask(ClassId C, const Node &N) {
    for (const Node &M : G.nodes(N.Lhs)) {
      if (M.Opcode != Op::MoveMask || M.ElementBytes != 1 ||
          M.SourceBytes != 32)
        continue;
      for (const Node &S : G.nodes(M.Lhs)) {
        if (!movesBytes(S.Opcode))
          continue;
        const ByteMask Sources = byteSources(S);
        if (!std::equal(Sources.begin(), Sources.begin() + 16,
                        Sources.begin() + 16))
          continue;
        const NodeId Lhs = leaf(S.Lhs), Rhs = leaf(S.Rhs);
        ByteMask Low = {};
        std::copy_n(Sources.begin(), 16, Low.begin());
        const NodeId Mask =
            D.scalarToVector(D.moveMask(1, D.shuffle(128, Low, Lhs, Rhs)));
        ByteMask Twice;
        Twice.fill(ZeroByte);
        for (unsigned Byte = 0; Byte != 4; ++Byte)
          Twice[Byte] = Byte % 2;
        Rewrites.push_back(
            {C, D.scalarToVector(D.moveMask(1, D.withOperands(S, Lhs, Rhs))),
             D.shuffle(128, Twice, Mask, Mask)});
      }
    }
  }

  NodeId leaf(ClassId C) {
    if (const Node *Constant = G.constant(C))
      return D.withOperands(*Constant, 0, 0);
    return D.input(C, G.width(C));
  }

  NodeId describe(ClassId C, const View &V) {
    if (!V.N)
      return leaf(C);
    return D.withOperands(*V.N, [&](ClassId O) { return leaf(O); });
  }

  std::optional<NodeId> build(unsigned Width, const Composer &New) {
    if (New.NumSources == 0)
      return D.constant(Op::Zero, Width);
    const ClassId First = New.Sources[0];
    const unsigned FirstWidth = G.width(First);
    if (New.NumSources == 1 && (Width < 128 || FirstWidth < 128))
      return buildScalarMove(Width, First, New.Mask);
    if (Width < 128)
      return std::nullopt;
    for (ClassId Source : ArrayRef(New.Sources, New.NumSources))
      if (G.width(Source) < 128)
        return std::nullopt; // a general purpose register
    return D.shuffle(Width, New.Mask, leaf(New.Sources[0]),
                     leaf(New.Sources[New.NumSources - 1]));
  }

  /// Takes bytes from a register, where that or the result is a general purpose
  /// register.
  std::optional<NodeId> buildScalarMove(unsigned Width, ClassId Source,
                                        const ByteMask &Mask) {
    const unsigned SourceWidth = G.width(Source);
    const auto Used = ArrayRef(Mask).take_front(Width / 8);
    const unsigned Size =
        find(Used, ZeroByte) - Used.begin(); // of the element that moves
    if (Size == 0 || !isPowerOf2_32(Size) || Mask[0] % Size ||
        !all_of(seq(Size),
                [&](unsigned I) { return Mask[I] == Mask[0] + I; }) ||
        !all_of(Used.drop_front(Size), [](uint8_t S) { return S == ZeroByte; }))
      return std::nullopt;
    if (SourceWidth < 128) { // all of it
      if (Size * 8 != SourceWidth)
        return std::nullopt;
      if (Width == SourceWidth)
        return leaf(Source);
      return Width == 128 ? std::optional(D.scalarToVector(leaf(Source)))
                          : std::nullopt;
    }
    if (Size > 8 || Width != (Size == 8 ? 64 : 32))
      return std::nullopt;
    NodeId Vector = leaf(Source);
    if (SourceWidth != 128) {
      ByteMask Half = {};
      for (unsigned Byte = 0; Byte != 16; ++Byte)
        Half[Byte] = Mask[0] / 16 * 16 + Byte;
      Vector = D.shuffle(128, Half, Vector, Vector);
    }
    return D.extract(Size, Mask[0] % 16 / Size, Vector);
  }

  /// Shuffles of shuffles are one shuffle if that needs at most two operands.
  void composeShuffles(ClassId C, const Node &N) {
    const ByteMask Mask = byteSources(N);
    for (const View &L : Views[N.Lhs]) {
      for (const View &R : Views[N.Rhs]) {
        if (N.Lhs == N.Rhs && &L != &R)
          continue;
        Composer New;
        bool Fits = all_of(seq(N.Width / 8u), [&](unsigned Byte) {
          unsigned Source = Mask[Byte];
          if (Source == ZeroByte) {
            New.Mask[Byte] = ZeroByte;
            return true;
          }
          return New.set(Byte, Source < FromRhs ? L : R, Source % FromRhs);
        });
        if (!Fits)
          continue;
        if (std::optional<NodeId> To = build(N.Width, New))
          Rewrites.push_back(
              {C, D.withOperands(N, describe(N.Lhs, L), describe(N.Rhs, R)),
               *To});
      }
    }
  }

  void mergeWithOperation(ClassId C, const Node &N) {
    for (const View &L : Views[N.Lhs]) {
      for (const View &R : Views[N.Rhs]) {
        if (!L.N && !R.N)
          continue;
        std::optional<NodeId> To;
        if (isBitwise(N.Opcode))
          To = mergeBytes(N, L, R);
        if (!To)
          To = moveOutwards(N, L, R);
        if (To)
          Rewrites.push_back(
              {C, applyTo(N, describe(N.Lhs, L), describe(N.Rhs, R)), *To});
      }
    }
  }

  /// A bitwise operation is a shuffle if every byte of its result is zero or
  /// one of the operands: (a << 32) | (b >> 96), for example.
  std::optional<NodeId> mergeBytes(const Node &N, const View &L,
                                   const View &R) {
    Composer New;
    for (unsigned Byte = 0; Byte != N.Width / 8u; ++Byte) {
      auto SourceOf = [&](const View &V) -> std::pair<ClassId, unsigned> {
        unsigned Source = V.Mask[Byte];
        return {V.Sources[Source / FromRhs % 2], Source % FromRhs};
      };
      const bool ZeroL = L.Mask[Byte] == ZeroByte;
      const bool ZeroR = R.Mask[Byte] == ZeroByte;
      const bool Same = ZeroL == ZeroR && (ZeroL || SourceOf(L) == SourceOf(R));
      const View *Result; // null for zero
      switch (N.Opcode) {
      case Op::And:
        if (!ZeroL && !ZeroR && !Same)
          return std::nullopt;
        Result = Same ? &L : nullptr;
        break;
      case Op::AndN:
        if (!ZeroL && !ZeroR && !Same)
          return std::nullopt;
        Result = ZeroL ? &R : nullptr;
        break;
      case Op::Or:
      case Op::Xor:
        if (!ZeroL && !ZeroR && !Same)
          return std::nullopt;
        if (ZeroL || ZeroR)
          Result = ZeroL ? &R : &L;
        else
          Result = N.Opcode == Op::Or ? &L : nullptr;
        break;
      default:
        llvm_unreachable("not a bitwise operation");
      }
      if (!Result)
        New.Mask[Byte] = ZeroByte;
      else if (!New.set(Byte, *Result, Byte))
        return std::nullopt;
    }
    return build(N.Width, New);
  }

  /// The operation \p N on other operands, which can have another width.
  NodeId applyTo(const Node &N, NodeId Lhs, NodeId Rhs) {
    return isElementwise(N.Opcode)
               ? D.arithmetic(N.Opcode, N.ElementBytes, Lhs, Rhs)
               : D.binary(N.Opcode, Lhs, Rhs);
  }

  static bool movesWholeElements(const ByteMask &Mask, unsigned Width,
                                 unsigned ElementBytes) {
    return all_of(seq(Width / 8), [&](unsigned Byte) {
      const unsigned InElement = Byte % ElementBytes;
      const unsigned First = Mask[Byte - InElement];
      return Mask[Byte] == (First == ZeroByte ? First : First + InElement) &&
             (First == ZeroByte || First % ElementBytes == 0);
    });
  }

  /// Two equal shuffles of different values are one shuffle behind the
  /// operation. With two operands, only one of them may differ: otherwise it
  /// would take two operations in front to save one shuffle.
  std::optional<NodeId> moveOutwards(const Node &N, const View &L,
                                     const View &R) {
    if (!L.N || !R.N || !movesBytes(L.N->Opcode) || !movesBytes(R.N->Opcode) ||
        L.Mask != R.Mask)
      return std::nullopt;
    if (isElementwise(N.Opcode) &&
        !movesWholeElements(L.Mask, N.Width, N.ElementBytes))
      return std::nullopt;
    // Elements that become zero would be equal.
    if (isCompare(N.Opcode) &&
        is_contained(ArrayRef(L.Mask).take_front(N.Width / 8), ZeroByte))
      return std::nullopt;
    NodeId Sources[2];
    ByteMask Mask = L.Mask;
    unsigned NumDifferent = 0;
    for (unsigned I : {0, 1}) {
      ClassId A = L.Sources[I], B = R.Sources[I];
      if (G.width(A) != G.width(B) || G.width(A) < 128)
        return std::nullopt;
      if (A != B) {
        Sources[I] = applyTo(N, leaf(A), leaf(B));
        ++NumDifferent;
        continue;
      }
      Sources[I] = leaf(A);
      if (N.Opcode == Op::Add || isCompare(N.Opcode) || isMultiply(N.Opcode) ||
          N.Opcode == Op::AddSaturated || N.Opcode == Op::AddSaturatedSigned ||
          N.Opcode == Op::Absolute || isVariableShift(N.Opcode))
        return std::nullopt;
      if (N.Opcode == Op::Xor || N.Opcode == Op::AndN ||
          N.Opcode == Op::Subtract || N.Opcode == Op::SubtractSaturated ||
          N.Opcode == Op::SubtractSaturatedSigned ||
          N.Opcode == Op::SumOfDifferences)
        for (uint8_t &Source : Mask)
          if (Source / FromRhs == I)
            Source = ZeroByte;
    }
    const bool OneOperand =
        L.Sources[0] == L.Sources[1] && R.Sources[0] == R.Sources[1];
    if (NumDifferent == 2 && !OneOperand)
      return std::nullopt;
    return D.shuffle(N.Width, Mask, Sources[0], Sources[1]);
  }

  const EGraph &G;
  Dag &D;
  SmallVectorImpl<Rewrite> &Rewrites;
  std::vector<SmallVector<View, 1>> Views; // by class
  /// A vector of which every byte is zero or from a general purpose register.
  struct Copy {
    ClassId Scalar;
    NodeId Expr;
    ByteMask Mask;
  };
  std::map<ClassId, Copy> Copies; // by class
};

} // namespace

void findShuffleRewrites(const EGraph &G, Dag &D,
                         SmallVectorImpl<Rewrite> &Rewrites) {
  // Most blocks have only bitwise operations.
  for (ClassId C = 0; C != G.idBound(); ++C)
    if (any_of(G.nodes(C), [](const Node &N) { return movesBytes(N.Opcode); }))
      return RewriteFinder(G, D, Rewrites).run();
}

} // namespace superopt
