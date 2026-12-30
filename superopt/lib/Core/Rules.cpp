#include "superopt/Check.h"
#include "superopt/EGraph.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Support/raw_ostream.h"
#include <array>

using namespace llvm;

namespace superopt {

namespace {

constexpr unsigned NumVariables = 3;

/// Rules are pairs of expressions in one Dag whose inputs are the variables.
/// Everything a rule says is that both sides are equal, so checkEquivalent can
/// prove it. Rules hold for all widths because all elements are treated alike.
///
/// Rules with additions are written for elements of 8 bytes and hold for
/// smaller ones, too: the low bits of the result only depend on the low bits of
/// the operands. That would not be true with shifts or shuffles. Rules with
/// comparisons are proved for every size.
struct RuleSet {
  struct Rule {
    NodeId From, To;
  };
  Dag D;
  SmallVector<Rule> Rules;

  RuleSet();
};

struct Expr {
  Dag *D;
  NodeId Id;

  Expr make(Op O, Expr Rhs) const { return {D, D->binary(O, Id, Rhs.Id)}; }
  Expr operator&(Expr R) const { return make(Op::And, R); }
  Expr operator|(Expr R) const { return make(Op::Or, R); }
  Expr operator^(Expr R) const { return make(Op::Xor, R); }
};

Expr andn(Expr L, Expr R) { return L.make(Op::AndN, R); }

Expr operator+(Expr L, Expr R) {
  return {L.D, L.D->arithmetic(Op::Add, 8, L.Id, R.Id)};
}
Expr operator-(Expr L, Expr R) {
  return {L.D, L.D->arithmetic(Op::Subtract, 8, L.Id, R.Id)};
}
Expr eq(Expr L, Expr R) {
  return {L.D, L.D->arithmetic(Op::CompareEqual, 8, L.Id, R.Id)};
}
Expr gt(Expr L, Expr R) {
  return {L.D, L.D->arithmetic(Op::CompareGreater, 8, L.Id, R.Id)};
}
Expr ugt(Expr L, Expr R) {
  return {L.D, L.D->arithmetic(Op::CompareGreaterUnsigned, 8, L.Id, R.Id)};
}
Expr umin(Expr L, Expr R) {
  return {L.D, L.D->arithmetic(Op::MinUnsigned, 8, L.Id, R.Id)};
}

/// Copies \p Id with another element size.
NodeId resize(const Dag &From, NodeId Id, unsigned ElementBytes, Dag &To) {
  Node N = From[Id];
  if (isElementwise(N.Opcode))
    N.ElementBytes = ElementBytes;
  return To.withOperands(
      N, [&](NodeId O) { return resize(From, O, ElementBytes, To); });
}

} // namespace

RuleSet::RuleSet() {
  constexpr unsigned AnyWidth = 64;
  Expr X{&D, D.input(0, AnyWidth)};
  Expr Y{&D, D.input(1, AnyWidth)};
  Expr Z{&D, D.input(2, AnyWidth)};
  Expr Zero{&D, D.constant(Op::Zero, AnyWidth)};
  Expr Ones{&D, D.constant(Op::Ones, AnyWidth)};

  // Commutative operands match in either order. There is deliberately no
  // associativity and no rule that multiplies terms out: they blow up the
  // graph.
  const std::pair<Expr, Expr> Table[] = {
      // Constants and repeated operands.
      {X & X, X},
      {X & Zero, Zero},
      {X & Ones, X},
      {X | X, X},
      {X | Zero, X},
      {X | Ones, Ones},
      {X ^ X, Zero},
      {X ^ Zero, X},
      {andn(X, X), Zero},
      {andn(X, Zero), Zero},
      {andn(X, Ones), X ^ Ones},
      {andn(Zero, X), X},
      {andn(Ones, X), Zero},

      // Negations.
      {(X ^ Ones) & Y, andn(X, Y)},
      {andn(X ^ Ones, Y), X & Y},
      {andn(X, Y ^ Ones), (X | Y) ^ Ones},
      {(X ^ Ones) | (Y ^ Ones), (X & Y) ^ Ones},
      {(X ^ Ones) ^ Y, (X ^ Y) ^ Ones},

      // Terms that cancel or absorb each other.
      {(X ^ Y) ^ Y, X},
      {X & (X | Y), X},
      {(X & Y) & Y, X & Y},
      {(X | Y) | Y, X | Y},
      {X | (X & Y), X},
      {X | andn(X, Y), X | Y},
      {X | andn(Y, X), X},
      {X | (X ^ Y), X | Y},
      {X & andn(X, Y), Zero},
      {X & andn(Y, X), andn(Y, X)},
      {X & (X ^ Y), andn(Y, X)},
      {X ^ (X & Y), andn(Y, X)},
      {X ^ (X | Y), andn(X, Y)},
      {X ^ andn(X, Y), X | Y},
      {X ^ andn(Y, X), X & Y},
      {andn(X, X | Y), andn(X, Y)},
      {andn(X, X & Y), Zero},
      {andn(X, X ^ Y), andn(X, Y)},
      {andn(X & Y, X), andn(Y, X)},
      {andn(X | Y, X), Zero},
      {andn(X ^ Y, X), X & Y},
      {andn(andn(X, Y), Y), X & Y},

      // Two operations on the same pair of values.
      {(X & Y) | andn(X, Y), Y},
      {(X & Y) ^ andn(X, Y), Y},
      {(X & Y) | (X ^ Y), X | Y},
      {(X & Y) ^ (X ^ Y), X | Y},
      {(X & Y) ^ (X | Y), X ^ Y},
      {(X ^ Y) ^ (X | Y), X & Y},
      {andn(X & Y, X | Y), X ^ Y},
      {andn(X, Y) | andn(Y, X), X ^ Y},
      {andn(X, Y) ^ andn(Y, X), X ^ Y},

      // Common operands move outwards, which saves an operation.
      {(X & Y) | (X & Z), X & (Y | Z)},
      {(X & Y) ^ (X & Z), X & (Y ^ Z)},
      {(X | Y) & (X | Z), X | (Y & Z)},
      {(X ^ Y) ^ (X ^ Z), Y ^ Z},
      {andn(X, Y) | andn(X, Z), andn(X, Y | Z)},
      {andn(X, Y) & andn(X, Z), andn(X, Y & Z)},
      {andn(X, Y) ^ andn(X, Z), andn(X, Y ^ Z)},
      {andn(X, Z) | andn(Y, Z), andn(X & Y, Z)},
      {andn(X, Z) & andn(Y, Z), andn(X | Y, Z)},
      {andn(X, Z) ^ andn(Y, Z), (X ^ Y) & Z},

      // Additions of nothing, and terms that cancel. Longer sums are sorted by
      // orderSums, constants are added up by findBitRewrites.
      {X + Zero, X},
      {X - Zero, X},
      {X - X, Zero},
      {(X + Y) - Y, X},
      {(X - Y) + Y, X},
      {X - (X - Y), Y},
      {X - (X + Y), Zero - Y},
      {(X - Y) - X, Zero - Y},
      {X + (Zero - Y), X - Y},
      {X - (Zero - Y), X + Y},
      {(X + Y) - (X + Z), Y - Z},
      {(X + Y) - (X - Z), Y + Z},
      {(X - Y) - (X - Z), Z - Y},
      {(X - Z) - (Y - Z), X - Y},
      {(X - Y) + (Y - Z), X - Z},
      {(X - Y) + (Y + Z), X + Z},

      // Negations: ~x is -x - 1.
      {Ones - X, X ^ Ones},
      {(X ^ Ones) - Ones, Zero - X},
      {((X ^ Ones) + Y) ^ Ones, X - Y},
      {(X ^ Ones) - (Y ^ Ones), Y - X},

      // Additions without a carry, and logic that adds.
      {(X & Y) + andn(X, Y), Y},
      {(X & Y) + (X ^ Y), X | Y},
      {(X & Y) + (X | Y), X + Y},
      {X + andn(X, Y), X | Y},
      {andn(X, Y) + andn(Y, X), X ^ Y},
      {X - (X & Y), andn(Y, X)},
      {(X | Y) - X, andn(X, Y)},
      {(X | Y) - (X & Y), X ^ Y},
      {(X | Y) - (X ^ Y), X & Y},
      {(X + Y) - (X | Y), X & Y},
      {(X + Y) - (X & Y), X | Y},

      // Comparisons.
      {eq(X, X), Ones},
      {gt(X, X), Zero},
      {eq(X ^ Y, Zero), eq(X, Y)},
      {eq(X - Y, Zero), eq(X, Y)},
      {eq(X ^ Z, Y ^ Z), eq(X, Y)},
      {eq(X + Z, Y + Z), eq(X, Y)},
      {eq(X - Z, Y - Z), eq(X, Y)},
      {eq(Z - X, Z - Y), eq(X, Y)},
      {gt(X ^ Ones, Y ^ Ones), gt(Y, X)},
      {eq(X, Y) & gt(X, Y), Zero},
      {ugt(X, X), Zero},
      {ugt(Zero, X), Zero},
      {ugt(X, Ones), Zero},
      {ugt(X, Zero), eq(X, Zero) ^ Ones},
      {ugt(X ^ Ones, Y ^ Ones), ugt(Y, X)},
      {ugt(X, Y) & ugt(Y, X), Zero},
      {ugt(X, Y) & eq(X, Y), Zero},
      {ugt(X, Y) | eq(X, Y), ugt(Y, X) ^ Ones},
      {ugt(X, Y), eq(umin(X, Y), X) ^ Ones}, // where the target lacks it
      {gt(X, Y) & gt(Y, X), Zero},
      {eq(X, Y) | gt(X, Y), gt(Y, X) ^ Ones},
      {eq(eq(X, Y), Zero), eq(X, Y) ^ Ones},
      {eq(gt(X, Y), Zero), gt(X, Y) ^ Ones},

      // Several comparisons with the same number, or only of the sign.
      {eq(X, Zero) & eq(Y, Zero), eq(X | Y, Zero)},
      {eq(X, Ones) & eq(Y, Ones), eq(X & Y, Ones)},
      {gt(Zero, X) & gt(Zero, Y), gt(Zero, X & Y)},
      {gt(Zero, X) | gt(Zero, Y), gt(Zero, X | Y)},
      {gt(Zero, X) ^ gt(Zero, Y), gt(Zero, X ^ Y)},
      {andn(gt(Zero, X), gt(Zero, Y)), gt(Zero, andn(X, Y))},
      {gt(X, Ones) & gt(Y, Ones), gt(X | Y, Ones)},
      {gt(X, Ones) | gt(Y, Ones), gt(X & Y, Ones)},
      {gt(X, Ones) ^ gt(Y, Ones), gt(Zero, X ^ Y)},
  };
  for (auto [From, To] : Table) {
    const bool Compares = any_of(D.reachable(From.Id), [&](NodeId Id) {
      return isCompare(D[Id].Opcode);
    });
    bool IsProved = checkEquivalent(D, From.Id, To.Id) == Verdict::Equal;
    for (unsigned ElementBytes : {1, 2, 4}) {
      if (!Compares)
        break;
      Dag Resized;
      const NodeId L = resize(D, From.Id, ElementBytes, Resized);
      const NodeId R = resize(D, To.Id, ElementBytes, Resized);
      IsProved &= checkEquivalent(Resized, L, R) == Verdict::Equal;
    }
    if (!IsProved)
      report_fatal_error("superopt: rewrite rule " + Twine(Rules.size()) +
                         " is wrong");
    Rules.push_back({From.Id, To.Id});
  }
}

namespace {

constexpr ClassId Unbound = ~ClassId(0);
struct Substitution {
  std::array<ClassId, NumVariables> Classes;
  uint8_t ElementBytes = 0; // of all operations, 0 if there was none so far
};

struct Matcher {
  const EGraph &G;
  const Dag &Patterns;

  /// Appends every extension of \p S under which \p Pattern describes a node
  /// of class \p C.
  void match(NodeId Pattern, ClassId C, Substitution S,
             SmallVectorImpl<Substitution> &Out) const {
    const Node &P = Patterns[Pattern];
    if (P.Opcode == Op::Input) {
      ClassId &Bound = S.Classes[P.Lhs];
      if (Bound != Unbound && Bound != C)
        return;
      Bound = C;
      Out.push_back(S);
      return;
    }
    for (const Node &N : G.nodes(C)) {
      if (N.Opcode != P.Opcode)
        continue;
      if (!hasOperands(P.Opcode)) {
        Out.push_back(S);
        continue;
      }
      Substitution New = S;
      if (isElementwise(N.Opcode)) {
        if (S.ElementBytes && S.ElementBytes != N.ElementBytes)
          continue;
        New.ElementBytes = N.ElementBytes;
      }
      matchOperands(P, N.Lhs, N.Rhs, New, Out);
      if (isCommutative(P.Opcode) && N.Lhs != N.Rhs)
        matchOperands(P, N.Rhs, N.Lhs, New, Out);
    }
  }

private:
  void matchOperands(const Node &P, ClassId Lhs, ClassId Rhs, Substitution S,
                     SmallVectorImpl<Substitution> &Out) const {
    SmallVector<Substitution, 4> Partial;
    match(P.Lhs, Lhs, S, Partial);
    for (const Substitution &L : Partial)
      match(P.Rhs, Rhs, L, Out);
  }
};

ClassId instantiate(EGraph &G, const Dag &Patterns, NodeId Pattern,
                    const Substitution &S, unsigned Width) {
  Node N = Patterns[Pattern];
  if (N.Opcode == Op::Input)
    return S.Classes[N.Lhs];
  N.Width = Width;
  if (isElementwise(N.Opcode)) {
    assert(S.ElementBytes && "a rule needs a size");
    N.ElementBytes = S.ElementBytes;
  }
  return G.add(mapOperands(
      N, [&](NodeId O) { return instantiate(G, Patterns, O, S, Width); }));
}

/// Adds an expression whose inputs are classes.
ClassId instantiate(EGraph &G, const Dag &D, NodeId Id) {
  const Node &N = D[Id];
  if (N.Opcode == Op::Input)
    return G.find(N.Lhs);
  return G.add(mapOperands(N, [&](NodeId O) { return instantiate(G, D, O); }));
}

} // namespace

/// Proves \p Rewrites and adds them to \p G, until that has \p MaxNodes nodes.
/// Returns whether any was new.
static bool applyRewrites(EGraph &G, const Dag &D, ArrayRef<Rewrite> Rewrites,
                          unsigned MaxNodes) {
  bool Changed = false;
  for (const Rewrite &R : Rewrites) {
    if (G.numNodes() >= MaxNodes)
      break;
    ClassId To = instantiate(G, D, R.To);
    if (G.find(To) == G.find(R.Class))
      continue; // most are found again in every round
    // They follow from what the operations do, so this is easy to prove.
    const Verdict V = checkEquivalent(D, R.From, R.To, DefaultMaxNodes, nullptr,
                                      /*MaxConflicts=*/0);
    if (V == Verdict::Different) {
      std::string Text;
      raw_string_ostream OS(Text);
      print(OS, D, R.From);
      OS << " is not ";
      print(OS, D, R.To);
      report_fatal_error("superopt: wrong rewrite: " + Twine(Text));
    }
    if (V == Verdict::Unknown)
      continue;
    G.merge(R.Class, To);
    Changed = true;
  }
  return Changed;
}

/// Assumes in \p D what \p G knows about its classes.
static void addFacts(const EGraph &G, Dag &D) {
  for (ClassId C = 0; C != G.idBound(); ++C)
    if (G.find(C) == C)
      if (const BitFacts *Facts = G.facts(C))
        D.assume(C, *Facts);
}

bool saturate(EGraph &G, unsigned MaxNodes,
              function_ref<bool(const Node &)> IsSupported) {
  static const RuleSet Set;

  struct Match {
    NodeId To;
    ClassId Class;
    Substitution S;
  };
  SmallVector<Match> Matches;
  SmallVector<Rewrite> Rewrites;
  SmallVector<Substitution> Found;
  Substitution Empty;
  Empty.Classes.fill(Unbound);

  G.rebuild();
  // Earlier calls added these. They do not count, or nothing would be left for
  // the other rules.
  for (ClassId C = 0; C != G.idBound(); ++C)
    MaxNodes += count_if(G.nodes(C), [](const Node &N) {
      return N.Opcode == Op::Ternary || N.Opcode == Op::PermuteTwo;
    });
  Node Rotate{Op::RotateLeft, 128, 0, 0, 4};
  Rotate.Amount = 1;
  const bool CanRotate = IsSupported && IsSupported(Rotate);
  bool Changed;
  do {
    // Find all matches before applying any, so that rule order is irrelevant.
    Matches.clear();
    Matcher M{G, Set.D};
    for (ClassId C = 0; C != G.idBound(); ++C) {
      for (const RuleSet::Rule &R : Set.Rules) {
        Found.clear();
        M.match(R.From, C, Empty, Found);
        for (const Substitution &S : Found)
          Matches.push_back({R.To, C, S});
      }
    }
    Rewrites.clear();
    Dag RewriteDag;
    addFacts(G, RewriteDag);
    findShuffleRewrites(G, RewriteDag, Rewrites);
    findBitRewrites(G, RewriteDag, CanRotate, Rewrites);
    findLookupRewrites(G, RewriteDag, Rewrites);
    findLimitRewrites(G, RewriteDag, Rewrites);
    findPackRewrites(G, RewriteDag, Rewrites);
    findSimplerRewrites(G, RewriteDag, Rewrites);

    Changed = false;
    for (const Match &Match : Matches) {
      if (G.numNodes() >= MaxNodes)
        break;
      ClassId To =
          instantiate(G, Set.D, Match.To, Match.S, G.width(Match.Class));
      Changed |= G.merge(Match.Class, To);
    }
    Changed |= applyRewrites(G, RewriteDag, Rewrites, MaxNodes);
    G.rebuild();
  } while (Changed && G.numNodes() < MaxNodes);

  if (IsSupported) {
    Rewrites.clear();
    Dag RewriteDag;
    addFacts(G, RewriteDag);
    findUnsignedRewrites(G, RewriteDag, IsSupported, Rewrites);
    findTernaryRewrites(G, RewriteDag, IsSupported, Rewrites);
    findPermuteRewrites(G, RewriteDag, IsSupported, Rewrites);
    applyRewrites(G, RewriteDag, Rewrites, ~0u);
    G.rebuild();
  }
  return !Changed;
}

} // namespace superopt
