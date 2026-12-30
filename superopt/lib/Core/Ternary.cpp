// Finds logic that VPTERNLOG computes at once.
//
// This is how logic is mapped to the lookup tables of an FPGA: for every value,
// collect the sets of at most three others that it can be computed from, and
// with which table. However many operations are in between, one is enough.

#include "superopt/EGraph.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/Sequence.h"
#include <array>

using namespace llvm;

namespace superopt {

namespace {

/// A shortest way to compute each table with two operands at a time.
struct Formula {
  Op Opcode = Op::Input;    // or a constant
  uint8_t Lhs = 0, Rhs = 0; // tables
  unsigned Ops = ~0u;
};

const std::array<Formula, 256> &formulas() {
  static const std::array<Formula, 256> Formulas = [] {
    std::array<Formula, 256> Result;
    Result[0] = {Op::Zero, 0, 0, 0};
    // Needs an instruction, and there may be a version without it.
    Result[0xff] = {Op::Ones, 0, 0, 1};
    for (uint8_t Table : TernaryOperands)
      Result[Table] = {Op::Input, 0, 0, 0};
    bool Changed;
    do {
      Changed = false;
      for (unsigned L = 0; L != 256; ++L)
        for (unsigned R = 0; R != 256; ++R) {
          if (Result[L].Ops == ~0u || Result[R].Ops == ~0u)
            continue;
          const unsigned Ops = Result[L].Ops + Result[R].Ops + 1;
          for (Op O : {Op::And, Op::Or, Op::Xor, Op::AndN}) {
            Formula &F = Result[evalWord(O, L, R) & 0xff];
            if (Ops >= F.Ops)
              continue;
            F = {O, uint8_t(L), uint8_t(R), Ops};
            Changed = true;
          }
        }
    } while (Changed);
    return Result;
  }();
  return Formulas;
}

class TernaryFinder {
public:
  TernaryFinder(const EGraph &G, Dag &D, SmallVectorImpl<Rewrite> &Rewrites)
      : G(G), D(D), Rewrites(Rewrites), Cuts(G.idBound()) {}

  /// Shows what every Ternary consists of, unless there is such a version
  /// already.
  void expand() {
    for (ClassId C = 0; C != G.idBound(); ++C)
      for (const Node &N : G.nodes(C)) {
        if (any_of(G.nodes(C), [](const Node &O) {
              return hasOperands(O.Opcode) && isBitwise(O.Opcode);
            }))
          break;
        if (N.Opcode != Op::Ternary)
          continue;
        const NodeId Operands[] = {leaf(N.Lhs), leaf(N.Rhs), leaf(N.Third)};
        add(C, D.withOperands(N, [&](ClassId O) { return leaf(O); }),
            build(N.Amount, Operands, N.Width));
      }
  }

  void combine() {
    for (ClassId C = 0; C != G.idBound(); ++C)
      if (!G.nodes(C).empty())
        Cuts[C].push_back(wholeClass(C));
    bool Changed;
    do {
      Changed = false;
      for (ClassId C = 0; C != G.idBound(); ++C)
        for (const Node &N : G.nodes(C))
          if (hasOperands(N.Opcode) && isLogic(N.Opcode))
            Changed |= addCuts(C, N);
    } while (Changed);

    for (ClassId C = 0; C != G.idBound(); ++C)
      for (const Cut &T : Cuts[C]) {
        if (T.Ops < 2)
          continue;
        NodeId Operands[3];
        if (T.Leaves.empty()) {
          add(C, T.Expr, D.constant(T.Table ? Op::Ones : Op::Zero, G.width(C)));
          continue;
        }
        for (unsigned I = 0; I != 3; ++I)
          Operands[I] = leaf(I < T.Leaves.size() ? T.Leaves[I] : T.Leaves[0]);
        add(C, T.Expr,
            D.ternary(T.Table, Operands[0], Operands[1], Operands[2]));
      }
  }

private:
  /// A way to compute a class from others.
  struct Cut {
    SmallVector<ClassId, 3> Leaves; // sorted
    uint8_t Table; // for these operands; it does not depend on missing ones
    unsigned Ops;
    NodeId Expr;
  };

  void add(ClassId C, NodeId From, NodeId To) {
    if (From != To)
      Rewrites.push_back({C, From, To});
  }

  NodeId leaf(ClassId C) {
    const Node *N = G.constant(C);
    return N ? D.withOperands(*N, 0, 0) : D.input(C, G.width(C));
  }

  /// The formula for \p Table.
  NodeId build(uint8_t Table, ArrayRef<NodeId> Operands, unsigned Width) {
    const Formula &F = formulas()[Table];
    if (F.Opcode == Op::Input)
      return Operands[find(TernaryOperands, Table) - TernaryOperands];
    if (!hasOperands(F.Opcode))
      return D.constant(F.Opcode, Width);
    return D.binary(F.Opcode, build(F.Lhs, Operands, Width),
                    build(F.Rhs, Operands, Width));
  }

  Cut wholeClass(ClassId C) {
    const Node *N = G.constant(C);
    if (N && N->Opcode != Op::Const)
      return {{}, uint8_t(N->Opcode == Op::Ones ? 0xff : 0), 0, leaf(C)};
    return {{C}, TernaryOperands[0], 0, leaf(C)};
  }

  /// The table of \p T if its leaves are at the places they have in \p Leaves.
  static uint8_t spread(const Cut &T, ArrayRef<ClassId> Leaves) {
    uint8_t Operands[3] = {};
    for (auto [I, Leaf] : enumerate(T.Leaves))
      Operands[I] = TernaryOperands[find(Leaves, Leaf) - Leaves.begin()];
    return evalTernary(T.Table, Operands[0], Operands[1], Operands[2]);
  }

  /// Combines what the operands of \p N can be computed from.
  bool addCuts(ClassId C, const Node &N) {
    // Of large expressions, the first ones are those with the fewest
    // operations. More of them only repeat what the other rules do.
    constexpr unsigned MaxCuts = 8;
    const auto Operands = operands(N);
    SmallVector<Cut> New;
    const Cut *Parts[3];
    auto Combine = [&](auto &Self, unsigned Index) -> void {
      if (Index != Operands.size()) {
        for (const Cut &T : Cuts[Operands[Index]]) {
          // The same operand has to be the same expression.
          const auto Before = ArrayRef(Operands).take_front(Index);
          const auto *Same = find(Before, Operands[Index]);
          if (Same != Before.end() && Parts[Same - Before.begin()] != &T)
            continue;
          Parts[Index] = &T;
          Self(Self, Index + 1);
        }
        return;
      }
      if (Cuts[C].size() + New.size() >= MaxCuts)
        return;
      SmallVector<ClassId, 9> Leaves;
      unsigned Ops = 1;
      for (const Cut *T : ArrayRef(Parts, Operands.size())) {
        append_range(Leaves, T->Leaves);
        Ops += T->Ops;
      }
      sort(Leaves);
      Leaves.erase(unique(Leaves), Leaves.end());
      if (Leaves.size() > 3 || is_contained(Leaves, C) ||
          any_of(Cuts[C], [&](const Cut &T) { return T.Leaves == Leaves; }) ||
          any_of(New, [&](const Cut &T) { return T.Leaves == Leaves; }))
        return;
      uint8_t Tables[3] = {};
      for (unsigned I = 0; I != Operands.size(); ++I)
        Tables[I] = spread(*Parts[I], Leaves);
      const uint8_t Table = evalElements(N, Tables[0], Tables[1], Tables[2]);
      const NodeId Expr = D.withOperands(N, [&](ClassId O) {
        return Parts[find(Operands, O) - Operands.begin()]->Expr;
      });
      New.push_back({SmallVector<ClassId, 3>(Leaves.begin(), Leaves.end()),
                     Table, Ops, Expr});
    };
    Combine(Combine, 0);
    append_range(Cuts[C], New);
    return !New.empty();
  }

  const EGraph &G;
  Dag &D;
  SmallVectorImpl<Rewrite> &Rewrites;
  std::vector<SmallVector<Cut, 0>> Cuts; // by class, first the class itself
};

} // namespace

void findSimplerRewrites(const EGraph &G, Dag &D,
                         SmallVectorImpl<Rewrite> &Rewrites) {
  TernaryFinder(G, D, Rewrites).expand();
  for (ClassId C = 0; C != G.idBound(); ++C)
    for (const Node &N : G.nodes(C)) {
      const Node *Positions =
          N.Opcode == Op::PermuteTwo ? G.constant(N.Rhs) : nullptr;
      if (!Positions)
        continue;
      auto Leaf = [&](ClassId O) {
        const Node *K = G.constant(O);
        return K ? D.withOperands(*K, 0, 0) : D.input(O, N.Width);
      };
      Rewrites.push_back(
          {C, D.withOperands(N, Leaf),
           D.shuffle(N.Width, positionSources(N, constantValue(*Positions)),
                     Leaf(N.Lhs), Leaf(N.Third))});
    }
}

void findTernaryRewrites(const EGraph &G, Dag &D,
                         function_ref<bool(const Node &)> IsSupported,
                         SmallVectorImpl<Rewrite> &Rewrites) {
  if (IsSupported({Op::Ternary, 128, 0, 0}))
    TernaryFinder(G, D, Rewrites).combine();
}

} // namespace superopt
