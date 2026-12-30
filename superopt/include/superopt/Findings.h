#ifndef SUPEROPT_FINDINGS_H
#define SUPEROPT_FINDINGS_H

#include "superopt/Dag.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"

namespace superopt {

/// A small change that is true on its own, without the code around it.
struct Finding {
  Dag D; // inputs have the keys 0 .. NumInputs-1, in the order of their use
  NodeId Old = 0, New = 0;
  unsigned NumInputs = 0;
  /// Whether it is only true for what D assumes about the inputs.
  bool NeedsFacts = false;
};

/// Splits the change from \p Old to \p New into parts as small as possible.
/// Values with the same number in \p EqualTo are equal, see checkBlocks(). What
/// both sides need becomes an input, as long as the rest can be proved without
/// knowing how it is computed. Leaves out parts without such a proof.
llvm::SmallVector<Finding>
findDifferences(const Dag &D, llvm::ArrayRef<NodeId> Old,
                llvm::ArrayRef<NodeId> New,
                const llvm::DenseMap<NodeId, unsigned> &EqualTo);

} // namespace superopt

#endif
