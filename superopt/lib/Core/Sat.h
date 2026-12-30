#ifndef SUPEROPT_LIB_CORE_SAT_H
#define SUPEROPT_LIB_CORE_SAT_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include <cstdint>
#include <vector>

namespace superopt {

/// Decides whether a set of clauses can be true. Learns a clause from every
/// contradiction, so that it does not run into the same one again.
class SatSolver {
public:
  /// Twice the number of a variable, plus one if it is negated.
  using Literal = uint32_t;
  enum class Answer { Yes, No, Unknown };

  unsigned addVariable();
  /// At least one of \p Literals has to be true. Not during solve().
  void addClause(llvm::ArrayRef<Literal> Literals);

  /// Whether all clauses and \p Assumption can be true together. Gives up after
  /// \p MaxConflicts contradictions.
  Answer solve(Literal Assumption, uint64_t MaxConflicts);

  /// The value of a variable after solve() said yes.
  bool value(unsigned Variable) const { return Saved[Variable]; }
  uint64_t numConflicts() const { return Conflicts; }

private:
  static constexpr unsigned NoReason = ~0u;
  enum : uint8_t { IsFalse = 0, IsTrue = 1, IsOpen = 2 };

  uint8_t valueOf(Literal L) const {
    const uint8_t V = Values[L / 2];
    return V == IsOpen ? V : V ^ (L & 1);
  }
  unsigned level() const { return LevelStart.size(); }
  void assign(Literal L, unsigned Reason);
  /// Follows all clauses with one literal left. Returns a clause that is false,
  /// or NoReason.
  unsigned propagate();
  void undo(unsigned Level);
  /// Learns from the clause \p Conflict. Returns the level to go back to.
  unsigned analyze(unsigned Conflict, llvm::SmallVectorImpl<Literal> &Learned);
  void addWatches(unsigned Clause);
  void raise(unsigned Variable);

  // A heap of open variables, the most active one first. Others can be in it.
  void siftUp(unsigned Position);
  void siftDown(unsigned Position);
  void insert(unsigned Variable);
  unsigned removeTop();

  struct Clause {
    unsigned First, Size; // in Literals
  };
  struct Watch {
    unsigned Clause;
    Literal Other; // if this one is true, the clause does not matter
  };
  std::vector<Clause> Clauses;
  std::vector<Literal> Literals;
  std::vector<llvm::SmallVector<Watch, 4>> Watches; // by literal

  std::vector<uint8_t> Values, Saved; // by variable
  std::vector<unsigned> Reasons, Levels;
  std::vector<double> Activity;
  std::vector<int> HeapPosition;
  std::vector<bool> Seen;
  std::vector<unsigned> Heap;
  double Increment = 1;

  std::vector<Literal> Trail;
  std::vector<unsigned> LevelStart;
  size_t NextToPropagate = 0;
  bool IsContradictory = false;
  uint64_t Conflicts = 0;
};

} // namespace superopt

#endif
