#ifndef SUPEROPT_LIB_X86_X86MASKS_H
#define SUPEROPT_LIB_X86_X86MASKS_H

#include "superopt/Dag.h"
#include "superopt/Selection.h"
#include "superopt/X86Block.h"
#include "llvm/CodeGen/MachineBasicBlock.h"
#include "llvm/CodeGen/Register.h"

namespace llvm {
class MachineRegisterInfo;
class X86InstrInfo;
class X86Subtarget;
} // namespace llvm

namespace superopt {

/// Instructions are found by name: all sizes and forms follow the same scheme,
/// and there are thousands. Returns 0 if there is none.
unsigned opcodeByName(const llvm::Twine &Name, const llvm::X86InstrInfo &TII);

/// How many bits a mask register has, or 0 if \p Reg is anything else.
unsigned maskBits(llvm::Register Reg, const llvm::MachineRegisterInfo &MRI);

/// An instruction that only changes some elements of its result.
struct MaskedForm {
  unsigned Opcode; // without a mask
  unsigned Mask;   // operand
  unsigned ElementBytes;
  /// What the other elements are: an operand, or 0 for zero.
  unsigned Others;
  /// The operand that is number \p I without a mask.
  unsigned operand(unsigned I) const {
    return IsOthersExtra ? I + 2 : I < Mask ? I : I + 1;
  }
  bool IsOthersExtra;
  bool IsMove;  // that copies its operand
  bool IsBlend; // of its two operands
  bool IsZeroing;
};
/// Returns null if \p Opcode is not one of them.
const MaskedForm *findMaskedForm(unsigned Opcode,
                                 const llvm::X86InstrInfo &TII);

/// An instruction that loads, and only changes some elements of its result.
struct MaskedLoad {
  unsigned Opcode;  // without a mask
  unsigned Move;    // the masked move from a register with the same elements
  unsigned Address; // first operand
  unsigned Width;
};
/// Returns null if \p Opcode is not one of them.
const MaskedLoad *findMaskedLoad(unsigned Opcode,
                                 const llvm::X86InstrInfo &TII);

/// An instruction that computes a mask.
struct MaskOperation {
  enum Kind : uint8_t {
    Compare, // with a predicate
    Equal,   // these two have none
    Greater,
    TestNotZero, // whether L & R is not zero
    TestZero,
    FromVector, // the signs
    Logic,      // And, Or, Xor and AndN
    Not,
    NotXor,
    Unpack, // puts two masks next to each other
  };
  Kind What;
  bool IsUnsigned = false; // of a Compare
  bool IsMasked = false;   // then the first operand is another mask
  uint8_t ElementBytes = 0;
  uint16_t Width = 0; // of the operands
  Op Opcode = Op::And;
};
const MaskOperation *findMaskOperation(unsigned Opcode,
                                       const llvm::X86InstrInfo &TII);

/// If \p Opcode makes a vector from a mask, the size of the elements, or else
/// 0.
unsigned maskToVector(unsigned Opcode, const llvm::X86InstrInfo &TII);

/// The same elements in other sizes: every byte of the result is from the
/// element of \p Value with the same number.
NodeId resizeMask(Dag &D, const X86Block::MaskValue &Value,
                  unsigned ElementBytes, unsigned Width);

/// Writes the code that a Selection wants for masks.
class MaskWriter {
public:
  /// \p RegOf returns the vector register for a value that is needed in one.
  MaskWriter(llvm::MachineBasicBlock &MBB, const Dag &D,
             llvm::function_ref<llvm::Register(NodeId)> RegOf);

  /// Everything that \p Step needs has to be written already.
  void write(llvm::MachineInstr &Pos, const Selection::MaskStep &Step);
  /// The register for a mask that was written.
  llvm::Register get(const Selection::Mask &M) const;
  /// Puts \p M into a vector register with \p Width bits.
  void expand(llvm::MachineInstr &Pos, const Selection::Mask &M, unsigned Width,
              llvm::Register Dst);
  /// \p IfSet where \p M is set, and else \p IfClear, or zero if that is no
  /// register.
  void select(llvm::MachineInstr &Pos, const Selection::Mask &M, unsigned Width,
              llvm::Register IfClear, llvm::Register IfSet, llvm::Register Dst);

private:
  llvm::Register compare(llvm::MachineInstr &Pos, const Node &N,
                         bool IsInverted, llvm::Register Where);
  llvm::Register copy(llvm::MachineInstr &Pos, llvm::Register Mask,
                      unsigned Bits);

  llvm::MachineBasicBlock &MBB;
  const Dag &D;
  llvm::function_ref<llvm::Register(NodeId)> RegOf;
  llvm::MachineRegisterInfo &MRI;
  const llvm::X86InstrInfo &TII;
  /// By value, size of elements, and whether it is inverted.
  llvm::DenseMap<std::tuple<NodeId, unsigned, unsigned>, llvm::Register> Masks;
};

/// Whether \p Opcode, which has no mask, can become a part of a masked move of
/// elements with this size.
bool hasMaskedForm(unsigned Opcode, unsigned ElementBytes,
                   const llvm::X86Subtarget &ST);

/// Makes an operation a part of the masked move of its result, where nothing
/// else needs that.
void foldIntoMaskedMoves(llvm::MachineBasicBlock &MBB);

} // namespace superopt

#endif
