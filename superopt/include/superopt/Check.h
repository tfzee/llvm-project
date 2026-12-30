#ifndef SUPEROPT_CHECK_H
#define SUPEROPT_CHECK_H

#include "superopt/Dag.h"

namespace superopt {

enum class Verdict {
  Equal,     // proved for all inputs
  Different, // a counterexample exists
  Unknown, // too complex, or a shuffle that depends on the inputs; callers must
           // treat this as a rejection
};

constexpr unsigned DefaultMaxNodes = 1 << 16;
constexpr uint64_t DefaultMaxConflicts = 10000;

/// Decides whether \p A and \p B compute the same value for all inputs. Tries
/// several kinds of proofs, cheap ones first.
///
/// \p MaxNodes limits the size of decision diagrams, and \p MaxConflicts the
/// time of the SAT solver, which is not used for 0. If the values are different
/// and \p Counterexample is not null, it gets inputs, by key, that show it. All
/// others can be zero.
Verdict
checkEquivalent(const Dag &D, NodeId A, NodeId B,
                unsigned MaxNodes = DefaultMaxNodes,
                llvm::DenseMap<uint32_t, ByteValue> *Counterexample = nullptr,
                uint64_t MaxConflicts = DefaultMaxConflicts);

/// The same if \p A and \p B are large but should be equal because of what
/// happens in their last operations: starts with those, and treats everything
/// before them as unknown inputs.
///
/// \p MaxDepth is how many operations it looks at on every path.
Verdict checkLastOperations(const Dag &D, NodeId A, NodeId B,
                            unsigned MaxDepth = 32);

/// Compares every value of \p A with the one of \p B at the same position.
/// Meant for two versions of a large block. It finds values inside of them that
/// are equal and proves them one after the other, so it does not matter how
/// large the block is, only how different the versions are.
///
/// If \p EqualTo is not null, it gets a number for every value that \p A and \p
/// B need. Those with the same number are proved to be equal.
llvm::SmallVector<Verdict>
checkBlocks(const Dag &D, llvm::ArrayRef<NodeId> A, llvm::ArrayRef<NodeId> B,
            llvm::DenseMap<NodeId, unsigned> *EqualTo = nullptr);

/// Word \p Word of the truth table column of input number \p Input. Row R of
/// the table assigns bit I of R to input I, with 64 rows per word.
uint64_t truthTableWord(unsigned Input, unsigned Word);

} // namespace superopt

#endif
