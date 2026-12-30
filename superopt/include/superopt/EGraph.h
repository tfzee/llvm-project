#ifndef SUPEROPT_EGRAPH_H
#define SUPEROPT_EGRAPH_H

#include "superopt/Dag.h"

namespace superopt {

using ClassId = uint32_t;

/// Sets of expressions known to be equal. Uses Node with class ids as operands.
/// As in a Dag, a+b and b+a are the same node.
class EGraph {
public:
  ClassId add(Node N);

  /// Records that two classes are equal. Returns false if that was known.
  /// Call rebuild() before reading nodes again.
  bool merge(ClassId A, ClassId B);

  /// Restores the invariants after merges: canonical and deduplicated
  /// nodes, with equal nodes in the same class.
  void rebuild();

  /// The form in which a node is stored. Its operands can be any classes.
  Node canonicalize(Node N) const;

  ClassId find(ClassId C) const {
    while (Parent[C] != C)
      C = Parent[C];
    return C;
  }

  /// Class ids are below this bound. Merged classes have no nodes.
  unsigned idBound() const { return Classes.size(); }
  llvm::ArrayRef<Node> nodes(ClassId C) const { return Classes[C]; }
  unsigned width(ClassId C) const { return Classes[find(C)].front().Width; }
  unsigned numNodes() const { return Memo.size(); }
  /// The node of a class that is known to be constant, or null.
  const Node *constant(ClassId C) const;

  /// Adds something that is true for all values of a class.
  void assume(ClassId C, const BitFacts &New);
  /// What is known about the values of a class, or null.
  const BitFacts *facts(ClassId C) const {
    auto It = Facts.find(find(C));
    return It == Facts.end() ? nullptr : &It->second;
  }

private:
  llvm::SmallVector<ClassId> Parent;
  llvm::SmallVector<llvm::SmallVector<Node, 2>> Classes;
  llvm::DenseMap<Node, ClassId, NodeInfo> Memo;
  llvm::DenseMap<ClassId, BitFacts> Facts;
};

/// Something about a class that is not from a fixed list of rules: \p From
/// describes a value of \p Class, and \p To should be equal to it. The inputs
/// of both are classes, and what is known about those is assumed.
struct Rewrite {
  ClassId Class;
  NodeId From, To;
};

/// Finds shuffles that can be merged with the operations around them. The
/// expressions are added to \p D. They are not proved yet.
void findShuffleRewrites(const EGraph &G, Dag &D,
                         llvm::SmallVectorImpl<Rewrite> &Rewrites);

/// Finds simpler expressions for values of which every bit is a bit of one
/// other value, its inverse or a constant, however many shifts, shuffles and
/// operations with constants compute them. Also computes constants, and
/// simplifies sums with them. The
/// expressions are added to \p D. They are not proved yet.
void findBitRewrites(const EGraph &G, Dag &D, bool CanRotate,
                     llvm::SmallVectorImpl<Rewrite> &Rewrites);

/// Finds functions of single bytes that PSHUFB can look up in a constant table,
/// from operations around another such lookup. The expressions are added to \p
/// D. They are not proved yet.
void findLookupRewrites(const EGraph &G, Dag &D,
                        llvm::SmallVectorImpl<Rewrite> &Rewrites);

/// Finds simpler versions of comparisons of unsigned numbers with constants,
/// also where only the signs of the result matter, and of numbers that are 1 if
/// another one is not zero. The expressions are added to \p D. They are not
/// proved yet.
void findLimitRewrites(const EGraph &G, Dag &D,
                       llvm::SmallVectorImpl<Rewrite> &Rewrites);

/// Finds packs of numbers that all fit, which only move bytes. The expressions
/// are added to \p D. They are not proved yet.
void findPackRewrites(const EGraph &G, Dag &D,
                      llvm::SmallVectorImpl<Rewrite> &Rewrites);

/// Shows what every Ternary consists of, and what a PermuteTwo with known
/// positions does, so that other rules can use it. The expressions are added to
/// \p D. They are not proved yet.
void findSimplerRewrites(const EGraph &G, Dag &D,
                         llvm::SmallVectorImpl<Rewrite> &Rewrites);

/// Finds logic of three values that one Ternary computes. The expressions are
/// added to \p D. They are not proved yet.
void findTernaryRewrites(const EGraph &G, Dag &D,
                         llvm::function_ref<bool(const Node &)> IsSupported,
                         llvm::SmallVectorImpl<Rewrite> &Rewrites);

/// Finds unsigned comparisons that are computed in another way. The expressions
/// are added to \p D. They are not proved yet.
void findUnsignedRewrites(const EGraph &G, Dag &D,
                          llvm::function_ref<bool(const Node &)> IsSupported,
                          llvm::SmallVectorImpl<Rewrite> &Rewrites);

/// Finds shuffles for which the target has no instruction, but one that gets
/// the positions from a register. The expressions are added to \p D. They are
/// not proved yet.
void findPermuteRewrites(const EGraph &G, Dag &D,
                         llvm::function_ref<bool(const Node &)> IsSupported,
                         llvm::SmallVectorImpl<Rewrite> &Rewrites);

/// Applies the built-in rules until nothing changes or the graph has
/// \p MaxNodes nodes. Returns false in the second case.
///
/// Only after that, looks once for instructions that do several things, if \p
/// IsSupported says that the target has them. These are only choices for the
/// result, and no other rule looks at them. Otherwise, rules that combine and
/// rules that take apart would make the graph grow without end.
bool saturate(EGraph &G, unsigned MaxNodes,
              llvm::function_ref<bool(const Node &)> IsSupported = nullptr);

} // namespace superopt

#endif
