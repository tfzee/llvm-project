#ifndef SUPEROPT_LIB_CORE_VECTORS_H
#define SUPEROPT_LIB_CORE_VECTORS_H

#include "superopt/Dag.h"

namespace superopt {

// What a search needs to know about every operation: its result, what an
// operand has to be for a given result, and which constant explains a result.
// All of them work on many registers at once, one for each sample, that follow
// each other in memory. A register has 16 or 32 bytes.

/// The bits that a value needs to have. Value is 0 where Care is.
struct Wanted {
  const uint8_t *Care, *Value;
};

/// Computes \p N for \p Bytes bytes, a multiple of the size of a register. \p
/// Operands are in the order of operands(). Neither a flag nor a move-mask.
void applyOperation(const Node &N, llvm::ArrayRef<const uint8_t *> Operands,
                    uint8_t *Out, unsigned Bytes);

/// Computes what operand number \p Slot of \p N has to be for the result to be
/// \p Result, if the others are \p Operands. The entry for \p Slot is ignored.
/// Returns false if nothing makes that result.
///
/// What it returns is necessary, but not always enough: x > 5 says little about
/// the bits of x.
bool invertOperation(const Node &N, unsigned Slot,
                     llvm::ArrayRef<const uint8_t *> Operands, Wanted Result,
                     uint8_t *Care, uint8_t *Value, unsigned Bytes);

/// Appends constants for one operand of \p N that may give \p Result if the
/// other one is \p Known, which is Lhs if \p KnownIsLhs. They are guesses if
/// the result does not say enough, and there may be none. Not for blends and
/// fixed shuffles. For a fixed shift, it is the amount, in every element.
void solveConstant(const Node &N, bool KnownIsLhs, const uint8_t *Known,
                   Wanted Result, unsigned Bytes,
                   llvm::SmallVectorImpl<ByteValue> &Constants);

} // namespace superopt

#endif
