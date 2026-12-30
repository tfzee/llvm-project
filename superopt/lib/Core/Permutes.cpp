// Shuffles with their positions in a register.
//
// AVX-512 has instructions that move elements from anywhere in two registers to
// any place. They need a constant, so they only help if nothing simpler does
// the same. The costs know.

#include "superopt/EGraph.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/Sequence.h"

using namespace llvm;

namespace superopt {

namespace {

class PermuteFinder {
public:
  PermuteFinder(const EGraph &G, Dag &D,
                function_ref<bool(const Node &)> IsSupported,
                SmallVectorImpl<Rewrite> &Rewrites)
      : G(G), D(D), IsSupported(IsSupported), Rewrites(Rewrites) {}

  void run() {
    for (ClassId C = 0; C != G.idBound(); ++C)
      for (const Node &N : G.nodes(C))
        if (N.Opcode == Op::Shuffle)
          usePositions(C, N);
  }

private:
  NodeId leaf(ClassId C) {
    const Node *N = G.constant(C);
    return N ? D.withOperands(*N, 0, 0) : D.input(C, G.width(C));
  }

  void usePositions(ClassId C, const Node &N) {
    if (G.width(N.Lhs) != N.Width || G.width(N.Rhs) != N.Width ||
        (!resizedElements(N) && IsSupported(N)))
      return;
    const auto Mask = ArrayRef(N.Mask).take_front(N.Width / 8);
    const bool HasZeros = is_contained(Mask, ZeroByte);
    const bool HasTwo = N.Lhs != N.Rhs;
    if (HasZeros && HasTwo) // would need a third register
      return;
    Node Permute{HasTwo || HasZeros ? Op::PermuteTwo : Op::PermuteElements,
                 N.Width, 0, 1};
    Permute.Third = 2;
    for (unsigned Size : {8, 4, 2, 1}) { // large ones are faster
      Permute.ElementBytes = Size;
      if (!IsSupported(Permute))
        continue;
      ByteValue Positions = {};
      if (!all_of(seq(unsigned(Mask.size() / Size)), [&](unsigned I) {
            const auto Element = Mask.slice(I * Size, Size);
            const unsigned First = Element.front();
            Positions[I * Size] =
                First == ZeroByte
                    ? N.Width / 8 / Size
                    : First % FromRhs / Size +
                          (First < FromRhs ? 0 : N.Width / 8 / Size);
            return (First == ZeroByte || First % Size == 0) &&
                   all_of(seq(Size), [&](unsigned J) {
                     return Element[J] ==
                            (First == ZeroByte ? First : First + J);
                   });
          }))
        continue;
      const NodeId Lhs = leaf(N.Lhs), Rhs = leaf(N.Rhs),
                   Where = D.constant(N.Width, Positions);
      Rewrites.push_back(
          {C, D.withOperands(N, Lhs, Rhs),
           Permute.Opcode == Op::PermuteElements
               ? D.permuteElements(Lhs, Where, Size)
               : D.permuteTwo(Size, Lhs, Where,
                              HasZeros ? D.constant(Op::Zero, N.Width) : Rhs)});
      return;
    }
  }

  const EGraph &G;
  Dag &D;
  function_ref<bool(const Node &)> IsSupported;
  SmallVectorImpl<Rewrite> &Rewrites;
};

} // namespace

void findPermuteRewrites(const EGraph &G, Dag &D,
                         function_ref<bool(const Node &)> IsSupported,
                         SmallVectorImpl<Rewrite> &Rewrites) {
  Node Example{Op::PermuteTwo, 128, 0, 0};
  Example.ElementBytes = 4;
  if (IsSupported(Example))
    PermuteFinder(G, D, IsSupported, Rewrites).run();
}

} // namespace superopt
