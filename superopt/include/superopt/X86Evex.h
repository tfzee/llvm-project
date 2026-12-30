#ifndef SUPEROPT_X86EVEX_H
#define SUPEROPT_X86EVEX_H

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/CodeGen/Register.h"
#include <cstdint>

namespace llvm {
class MachineFunction;
class MachineInstr;
class X86Subtarget;
} // namespace llvm

namespace superopt {

/// Whether AVX-512 forms replace those of AVX2. They reach 32 registers. CPUs
/// with only a part of AVX-512 use AVX2.
bool usesEvex(const llvm::X86Subtarget &ST);

/// Whether the model covers \p Opcode, maybe with an operand in memory.
bool isCovered(unsigned Opcode);

/// The instruction without AVX-512 that does the same as \p Evex, with the same
/// operands except for immediates, or 0.
unsigned vexFor(unsigned Evex, const llvm::X86Subtarget &ST);

/// The instruction for 512 bits that does the same as \p Opcode for 256, in
/// every 16 bytes or every element, and the other way around. Returns 0 if
/// there is none. Those for 256 bits are of AVX2 where that has them.
unsigned zmmFor(unsigned Opcode, const llvm::X86Subtarget &ST);
unsigned ymmFor(unsigned Opcode, const llvm::X86Subtarget &ST);

/// What its immediate \p Imm has to become for that.
int64_t vexImmediate(unsigned Evex, int64_t Imm);

/// Most AVX-512 instructions for 128 and 256 bits do the same as one of AVX2.
/// The model only knows the latter, so they are replaced before it sees them,
/// and back at the end. In between, registers can be in classes that the
/// instructions cannot encode.
class EvexForms {
public:
  /// Replaces them in all of \p MF.
  explicit EvexForms(llvm::MachineFunction &MF);

  /// Uses AVX-512 forms again where there is one. Instructions that did not
  /// change get exactly the old one.
  void restore() const;

  /// Does that only while \p Run looks at the function. That replaces all
  /// instructions by copies.
  void whileRestored(llvm::function_ref<void()> Run) const;

private:
  struct Form {
    unsigned Opcode;
    int64_t Imm; // the last operand, or 0
  };
  using FormMap = llvm::DenseMap<llvm::Register, Form>; // by result

  llvm::MachineFunction &MF;
  FormMap Old;
};

} // namespace superopt

#endif
