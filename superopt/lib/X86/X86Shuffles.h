#ifndef SUPEROPT_LIB_X86_X86SHUFFLES_H
#define SUPEROPT_LIB_X86_X86SHUFFLES_H

#include "superopt/Dag.h"

namespace llvm {
class X86Subtarget;
} // namespace llvm

namespace superopt {

/// The instruction set that an instruction needs. The SSE encodings are only
/// used without AVX.
enum class Isa : uint8_t { SSE2, SSE3, SSSE3, SSE41, AVX, AVX2, AVX512 };

/// A shuffle instruction with register operands. If it has an immediate, it is
/// the last operand.
struct ShuffleForm {
  unsigned Opcode;
  Isa Needs;
  uint16_t Width; // of the result
  uint8_t NumSources;
  /// Immediates are below this bound; 0 if there is no immediate. Larger ones
  /// have the same effect as a smaller one, or are not worth supporting.
  uint16_t NumImms;
  /// Appends one entry for each element, in the format of X86ShuffleDecode.h.
  void (*Decode)(unsigned Imm, llvm::SmallVectorImpl<int> &Mask);
  /// Whether Decode counts the last operand as the first source.
  bool SwapSources = false;
  /// What an immediate has to be multiplied by. 8 for shifts, which are only
  /// shuffles if they move whole bytes.
  uint8_t ImmScale = 1;
  /// For those with a smaller result: whether the operand has 512 bits.
  bool NarrowsLargest = false;

  /// The bytes of the result, with the first operand as Lhs. Not normalized.
  ByteMask mask(unsigned Imm) const;
};

llvm::ArrayRef<ShuffleForm> shuffleForms();

/// The instructions that shift every element by an immediate, or add, subtract,
/// compare or pack elements. Comparisons of 8 bytes need SSE4.1 or SSE4.2,
/// unsigned packs and products of 4 bytes SSE4.1, and absolute values SSSE3.
struct ElementForm {
  Op Opcode;
  uint8_t ElementBytes;
  unsigned SSE2, AVX, AVX2; // the last one is for 256 bits
};
llvm::ArrayRef<ElementForm> elementForms();

/// An instruction that loads small numbers and makes them larger, and the same
/// for a register.
struct ExtendLoad {
  unsigned Memory, Register;
  uint8_t Bytes; // in memory
};
/// Those that load at least 4 bytes: there is no other instruction that loads
/// less into a vector register and clears the rest.
llvm::ArrayRef<ExtendLoad> extendLoads();
/// Returns null if \p Opcode is not one of them, with an operand in memory.
const ExtendLoad *findExtendLoad(unsigned Opcode);

/// Returns null if \p Opcode is not a shuffle that we model.
const ShuffleForm *findShuffleForm(unsigned Opcode);

bool isAvailable(const ShuffleForm &Form, const llvm::X86Subtarget &ST);

/// How an instruction computes a shuffle node.
struct ShuffleChoice {
  uint8_t Form; // index in shuffleForms()
  uint8_t Imm;
  bool UsesRhs[2]; // for each source, whether it is Rhs of the node
};

/// All instructions that compute \p N, a normalized shuffle, on any CPU. The
/// widths of its operands do not matter: registers can be used in part, and
/// instructions do not read bytes that a narrow operand does not have.
llvm::ArrayRef<ShuffleChoice> shuffleChoices(const Node &N);

/// Every normalized shuffle that some CPU can do in one instruction, with
/// meaningless operands.
llvm::SmallVector<Node, 0> allShuffles();

} // namespace superopt

#endif
