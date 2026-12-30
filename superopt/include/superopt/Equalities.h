#ifndef SUPEROPT_EQUALITIES_H
#define SUPEROPT_EQUALITIES_H

#include "superopt/Dag.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Support/Error.h"
#include <vector>

namespace superopt {

class EGraph;

/// Proved equalities that hold for any inputs, to use what was found in one
/// place everywhere else. They must not depend on facts about their inputs.
///
/// An equality has the operations and constants of the window that it is from,
/// but not the order of commutative operands, when inputs are ready, or what
/// uses the result.
class Equalities {
public:
  /// Remembers that \p From can be computed as \p To, which has to be proved.
  /// Does nothing if that follows from the others.
  void add(const Dag &D, NodeId From, NodeId To);

  /// Adds the right side of every equality to \p G where it has the left one.
  /// Stops when it has \p MaxNodes nodes. Returns how many were new. Proves
  /// equalities from a file before it uses them for the first time.
  unsigned apply(EGraph &G, unsigned MaxNodes);

  /// Drops what is of no use anymore: equalities that follow from others, and
  /// those for which there is a version that is better on every CPU.
  void prune();

  /// Adds the equalities in \p Text, which print() has written. They are not
  /// trusted, see apply().
  llvm::Error read(llvm::StringRef Text);
  /// Writes one equality in each line, sorted. Leaves out those between
  /// registers of different widths, and those that turned out to be wrong.
  void print(llvm::raw_ostream &OS) const;

  /// Reads \p Path if it exists.
  llvm::Error load(llvm::StringRef Path);
  /// Adds everything to the file \p Path, or creates it. Other processes can do
  /// the same at the same time. Does nothing if there is nothing new.
  llvm::Error save(llvm::StringRef Path);

  size_t size() const { return All.size(); }

private:
  enum class State : uint8_t { Proved, Unchecked, Rejected };
  struct Equality {
    Dag D; // the inputs have the keys 0 .. NumInputs-1
    NodeId From, To;
    unsigned NumInputs;
    State IsProved;
  };

  static std::string describe(const Equality &E);
  void insert(Equality E);
  bool isProved(Equality &E);
  /// Like apply(), but only with equalities for which \p IsUsed is true.
  unsigned apply(EGraph &G, unsigned MaxNodes,
                 llvm::function_ref<bool(unsigned)> IsUsed);
  /// Whether \p E follows from those for which \p IsUsed is true.
  bool follows(const Equality &E, llvm::function_ref<bool(unsigned)> IsUsed);

  std::vector<Equality> All;
  bool IsChanged = false;  // since load()
  llvm::StringSet<> Known; // by describe()
  /// By the last operation of From, without its operands.
  llvm::DenseMap<Node, llvm::SmallVector<unsigned, 2>, NodeInfo> ByOperation;
};

} // namespace superopt

#endif
