#ifndef SUPEROPT_OPTIMIZE_H
#define SUPEROPT_OPTIMIZE_H

#include "superopt/Dag.h"
#include "superopt/Selection.h"
#include "llvm/ADT/DenseSet.h"
#include <functional>
#include <optional>

namespace llvm {
class ThreadPoolInterface;
}

namespace superopt {

class WindowSolver;
struct WindowCache;

/// How the iterations of a loop depend on each other and overlap.
struct LoopModel {
  /// From a root, by index, to an input that is computed from it outside of the
  /// Dag, possibly in other blocks.
  struct Dependency {
    unsigned Root;
    unsigned Input; // index in Inputs
    unsigned Latency;
    bool IsNextIteration; // or later in the same one
  };
  llvm::SmallVector<uint32_t> Inputs; // keys
  llvm::SmallVector<Dependency> Dependencies;
  /// The time that the front end needs to fill the buffer for out of order
  /// execution, in units of CostModel. 0 if there is no limit.
  unsigned BufferSize = 0;
};

/// What the target needs to compute a block, in cycles.
struct CostModel {
  /// From the operands of an instruction to its result.
  std::function<unsigned(const Node &)> Latency = [](const Node &) {
    return 1u;
  };
  /// When inputs are available, by input key. Others are available at cycle 0.
  llvm::DenseMap<uint32_t, unsigned> InputReady = {};
  /// Constants that are in a register before the block starts.
  llvm::DenseSet<Node, NodeInfo> Available = {};
  /// Inputs, by key, that a load in this block computes. They cost nothing as
  /// long as they are a part of the instruction that uses them. If a load does
  /// not fill a vector register, the value is how many bytes it reads, and 0
  /// otherwise. Then only instructions that extend as many bytes have room for
  /// it, or that insert them if the input is narrower than a vector.
  llvm::DenseMap<uint32_t, unsigned> FoldableInputs = {};
  /// Whether the block runs in a loop, so that a later pass computes constants
  /// once before it. Then they need no instruction in the block, not even zero.
  bool ConstantsBeforeLoop = false;

  MaskModel Masks = {};

  /// For how long an instruction keeps each part of the CPU busy: the front
  /// end, which comes first, and every group of execution units. A cycle has
  /// UnitsPerCycle units. Without it, there is always enough of everything.
  std::function<llvm::ArrayRef<unsigned>(const Node &)> Usage = nullptr;
  /// The same for all other code that runs whenever the block does.
  llvm::SmallVector<unsigned> OtherUsage = {};
  unsigned UnitsPerCycle = 1;

  std::optional<LoopModel> InLoop = std::nullopt; // if the block is in one

  /// Whether \p N is a constant that has to come from memory. Numbers in
  /// general purpose registers are part of an instruction.
  bool needsLoad(const Node &N) const {
    return N.Opcode == Op::Const && N.Width >= 128 && !Available.contains(N);
  }

  /// Whether the block has to compute \p N with an instruction.
  bool needsInstruction(const Node &N) const {
    if (!isInstruction(N))
      return false;
    return !isConstant(N.Opcode) ||
           !(Available.contains(N) || (ConstantsBeforeLoop && N.Width >= 128));
  }

  /// From the operands of any node to its result, or when an input is ready.
  unsigned delay(const Node &N) const {
    if (N.Opcode == Op::Input)
      return InputReady.lookup(N.Lhs);
    return needsInstruction(N) ? Latency(N) : 0;
  }
};

/// The cycle in which \p Roots and everything they depend on are available, if
/// there are always enough execution units.
llvm::DenseMap<NodeId, unsigned>
readyTimes(const Dag &D, llvm::ArrayRef<NodeId> Roots, const CostModel &Costs);

/// A version is cheaper if it has fewer operations, loads fewer constants or a
/// root is ready earlier, and nothing gets worse. OptimizeOptions::isCheaper
/// also looks at Time, and trades one for another where that pays off.
struct Cost {
  /// Values used more than once count once. Includes loads of inputs that
  /// cannot be a part of another instruction.
  unsigned Ops = 0;
  llvm::SmallVector<unsigned, 4> Ready; // one for each root
  unsigned Constants = 0; // loads; counted in Ops, too, unless they are outside
                          // of a loop
  /// How often the block accesses the stack for lack of registers. That depends
  /// on where the code goes, so only OptimizeOptions::costOf knows it.
  unsigned Spills = 0;
  /// A lower bound for how long the block takes, or in a loop, each iteration.
  /// In units, see CostModel::Usage. It is the largest of
  /// - the time that the busiest part of the CPU needs,
  /// - in a loop, the latency of values that the next iteration waits for,
  /// - the latency of the block. Iterations overlap as far as the buffer for
  /// out
  ///   of order execution allows, so in a loop this is only a fraction of it.
  unsigned Time = 0;

  /// A partial order: neither of two versions may be cheaper. Ignores Spills
  /// and Time.
  bool operator<(const Cost &O) const;
};

/// Whether no element of \p A is larger than the same element of \p B.
bool noneLater(llvm::ArrayRef<unsigned> A, llvm::ArrayRef<unsigned> B);

Cost cost(const Dag &D, llvm::ArrayRef<NodeId> Roots,
          const CostModel &Costs = {});

/// Why the search may have missed something, to decide what to improve next.
struct SearchReport {
  bool UnsupportedByTarget = false; // could not even compute the block as it is
  bool GraphFull = false;           // the rules stopped at the node limit
  bool WindowsLeftOut = false;      // more windows than we try
  bool OnlyParts = false;           // the block is too large for the solvers
  unsigned OutOfBudget = 0;         // windows
  unsigned MaybeSlow = 0; // windows without a search for a faster order

  /// The fewest operations of a version that was not taken because a value
  /// would be ready later, Cost::Time is longer, it loads more constants, or it
  /// breaks a constraint of the block.
  static constexpr unsigned None = ~0u;
  unsigned TooLate = None, TooSlow = None, TooManyConstants = None,
           Invalid = None, TooManySpills = None;
};

struct OptimizeOptions {
  /// Whether the target has an instruction for a non-input node.
  std::function<bool(const Node &)> IsSupported;
  /// Whether the block can compute these roots, if there are constraints that
  /// the Dag does not show.
  std::function<bool(llvm::ArrayRef<NodeId>)> IsValid = nullptr;
  CostModel Costs = {};
  /// Estimates Cost::Spills for these roots. Without it, registers are free.
  std::function<unsigned(llvm::ArrayRef<NodeId>)> CountSpills = nullptr;
  /// For each root of a block in a loop, whether only Cost::Time matters and
  /// not when the root itself is ready. Empty if that is so for no root.
  llvm::SmallVector<bool> CanWait = {};
  /// Tried in this order on what the rewrite rules leave over.
  llvm::SmallVector<WindowSolver *> Solvers = {};
  uint64_t WindowSteps = 1000000;
  /// How many windows to try for each operation that is the first one of a
  /// window, and each size. Large blocks have far more.
  unsigned Windows = 50;
  /// How many versions of a block to search. Each one but the first starts by
  /// replacing something in another way than an earlier one.
  unsigned Versions = 4;
  /// Remembers windows from one block to the next if it is not null.
  WindowCache *Cache = nullptr;
  /// To solve several windows at the same time. Does not change the result.
  llvm::ThreadPoolInterface *Threads = nullptr;
  llvm::raw_ostream *Log = nullptr;
  SearchReport *Report = nullptr;

  /// Whether code that costs \p New is better than code that costs \p Best. A
  /// partial order: it needs fewer operations or less time, and not more of the
  /// other. That makes up for roots that can wait, and each operation for a
  /// constant that is loaded before the loop.
  bool isCheaper(const Cost &New, const Cost &Best) const;

  /// The cost of \p Roots with everything that we can estimate.
  Cost costOf(const Dag &D, llvm::ArrayRef<NodeId> Roots) const;

  /// Whether to replace code that costs \p Best, from costOf, by \p Roots,
  /// which cost \p New. The spills of \p New are only computed here. More of
  /// them have to save at least as many operations and one more.
  bool accepts(llvm::ArrayRef<NodeId> Roots, const Cost &New,
               const Cost &Best) const;
};

/// What is known about the bits of everything that \p Values need, except for
/// constants, where there is anything. Relies on what \p D assumes about its
/// inputs.
llvm::DenseMap<NodeId, BitFacts> bitFacts(Dag &D,
                                          llvm::ArrayRef<NodeId> Values);

/// Finds values that are computed with larger elements than they need, often in
/// several registers, where the same operation exists for the small ones.
/// Appends proved equalities between \p Roots, or what they are computed from,
/// and shorter code. \p Tried has the values that do not need another look.
/// \p NotNarrower remembers hashes of what no short code computes, and can be
/// shared between blocks.
void narrowElements(
    Dag &D, llvm::ArrayRef<NodeId> Roots, const OptimizeOptions &Options,
    llvm::DenseSet<NodeId> &Tried, llvm::DenseSet<uint64_t> &NotNarrower,
    llvm::SmallVectorImpl<std::pair<NodeId, NodeId>> &Equalities);

/// Replaces values by others that only differ in bits that no root depends on:
/// constants, or something that the block computes on the way. Returns the new
/// roots, which may cost more. Also appends all proved equalities between old
/// and new values.
llvm::SmallVector<NodeId>
dropUnusedBits(Dag &D, llvm::ArrayRef<NodeId> Roots, const CostModel &Costs,
               llvm::SmallVectorImpl<std::pair<NodeId, NodeId>> &Equalities);

/// Looks for cheaper expressions that compute the same root values together.
/// Returns one node per root, or nothing if no cheaper version was found.
std::optional<llvm::SmallVector<NodeId>>
optimize(Dag &D, llvm::ArrayRef<NodeId> Roots, const OptimizeOptions &Options);

} // namespace superopt

#endif
