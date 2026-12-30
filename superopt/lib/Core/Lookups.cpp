// Finds values that PSHUFB can look up in a single table.
//
// A lookup in a constant table and the operations with constants around it are
// often a function of one byte at a time: masks and shifts of what comes out of
// the table, logic of two lookups at the same positions, or changes to the
// positions. Another table can have the results of all that. What the
// operations are does not matter, only what they compute.

#include "superopt/EGraph.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/Sequence.h"
#include "llvm/ADT/SetVector.h"
#include <random>

using namespace llvm;

namespace superopt {

namespace {

class LookupFinder {
public:
  LookupFinder(const EGraph &G, Dag &D, SmallVectorImpl<Rewrite> &Rewrites)
      : G(G), D(D), Rewrites(Rewrites) {}

  void run() {
    SmallSetVector<ClassId, 8> Bases;
    for (ClassId C = 0; C != G.idBound(); ++C)
      for (const Node &N : G.nodes(C))
        if (isLookup(N))
          Bases.insert(N.Rhs);
    // The positions may be computed from other ones. The set grows.
    constexpr unsigned MaxBases = 64;
    for (unsigned I = 0; I != Bases.size() && I < MaxBases; ++I)
      for (const Node &N : G.nodes(Bases[I]))
        if (isPossible(N) && (G.constant(N.Lhs) || G.constant(N.Rhs)))
          Bases.insert(G.constant(N.Lhs) ? N.Rhs : N.Lhs);
    for (ClassId Base : Bases)
      findTables(Base);
  }

private:
  /// A value that only depends on one other, the base, and on constants.
  struct View {
    NodeId Expr;
    unsigned Ops;
    bool HasLookup;
  };

  bool isLookup(const Node &N) const {
    return N.Opcode == Op::ShuffleBytes && G.constant(N.Lhs) &&
           !G.constant(N.Rhs);
  }

  /// Whether \p N can be a part of a function of bytes.
  bool isPossible(const Node &N) const {
    return hasOperands(N.Opcode) && N.Width >= 128 && !isInsert(N.Opcode) &&
           (!hasPositions(N.Opcode) || N.Opcode == Op::ShuffleBytes) &&
           !isPack(N.Opcode) && all_of(operands(N), [&](ClassId O) {
             return G.width(O) == N.Width;
           });
  }

  void findTables(ClassId Base) {
    // Longer chains get shorter in several rounds.
    constexpr unsigned MaxOps = 5;
    const unsigned Width = G.width(Base);
    DenseMap<ClassId, View> Views;
    Views[Base] = {D.input(Base, Width), 0, false};
    SmallVector<ClassId> Users; // of the base, in the order they were found
    bool Changed;
    do {
      Changed = false;
      for (ClassId C = 0; C != G.idBound(); ++C) {
        if (G.nodes(C).empty() || G.width(C) != Width || Views.contains(C) ||
            G.constant(C))
          continue;
        for (const Node &N : G.nodes(C)) {
          if (!isPossible(N) || !all_of(operands(N), [&](ClassId O) {
                return G.constant(O) || Views.contains(O);
              }))
            continue;
          View V{0, 1, isLookup(N)};
          const auto Operands = operands(N);
          for (auto [I, Operand] : enumerate(Operands)) {
            if (G.constant(Operand) ||
                is_contained(ArrayRef(Operands).take_front(I), Operand))
              continue;
            const View &Part = Views.find(Operand)->second;
            V.Ops += Part.Ops;
            V.HasLookup |= Part.HasLookup;
          }
          if (V.Ops > MaxOps)
            continue;
          V.Expr = D.withOperands(N, [&](ClassId O) {
            const Node *K = G.constant(O);
            return K ? D.withOperands(*K, 0, 0) : Views.find(O)->second.Expr;
          });
          Views[C] = V;
          Users.push_back(C);
          Changed = true;
          break;
        }
      }
    } while (Changed);

    for (ClassId C : Users) {
      const View &V = Views.find(C)->second;
      if (!V.HasLookup || V.Ops < 2)
        continue;
      if (std::optional<ByteValue> Table = tableFor(V.Expr))
        Rewrites.push_back(
            {C, V.Expr,
             D.shuffleBytes(D.constant(Width, *Table), D.input(Base, Width))});
    }
  }

  /// The table with which a lookup at the base computes \p Expr, if there seems
  /// to be one.
  std::optional<ByteValue> tableFor(NodeId Expr) {
    const unsigned Bytes = D[Expr].Width / 8;
    constexpr unsigned Words = MaxBytes / 8;
    auto Evaluate = [&](const ByteValue &Positions) {
      const SmallVector<uint64_t> Out =
          evaluate(D, Expr, Words, [&](uint32_t, unsigned Word) {
            uint64_t Result = 0;
            for (unsigned I = 0; I != 8; ++I)
              Result |= uint64_t(Positions[Word * 8 + I]) << I * 8;
            return Result;
          });
      ByteValue Result = {};
      for (unsigned I = 0; I != Bytes; ++I)
        Result[I] = Out[I / 8] >> I % 8 * 8 & 0xff;
      return Result;
    };

    ByteValue Table = {};
    for (unsigned Position = 0; Position != 16; ++Position) {
      ByteValue Positions;
      Positions.fill(Position);
      const ByteValue Out = Evaluate(Positions);
      for (unsigned I = 0; I != Bytes; ++I) {
        if (Out[I] != Out[I / 16 * 16])
          return std::nullopt;
        Table[I / 16 * 16 + Position] = Out[I];
      }
    }
    // Now with different positions next to each other, also those that select
    // zero and those with bits that a lookup ignores.
    std::minstd_rand Random(1);
    constexpr unsigned NumSamples = 8;
    for (unsigned Sample = 0; Sample != NumSamples; ++Sample) {
      ByteValue Positions;
      for (uint8_t &Position : Positions)
        Position = Random() >> 8;
      const ByteValue Out = Evaluate(Positions);
      for (unsigned I = 0; I != Bytes; ++I)
        if (Out[I] !=
            (Positions[I] & 0x80 ? 0 : Table[I / 16 * 16 + Positions[I] % 16]))
          return std::nullopt;
    }
    return Table;
  }

  const EGraph &G;
  Dag &D;
  SmallVectorImpl<Rewrite> &Rewrites;
};

} // namespace

void findLookupRewrites(const EGraph &G, Dag &D,
                        SmallVectorImpl<Rewrite> &Rewrites) {
  LookupFinder(G, D, Rewrites).run();
}

} // namespace superopt
