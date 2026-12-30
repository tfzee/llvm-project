#ifndef SUPEROPT_LIB_X86_X86FORMS_H
#define SUPEROPT_LIB_X86_X86FORMS_H

#include "X86InstrFoldTables.h"
#include "X86InstrInfo.h"
#include "X86Masks.h"
#include "X86Shuffles.h"
#include "X86Subtarget.h"
#include "superopt/Dag.h"
#include "superopt/Selection.h"
#include "superopt/X86Evex.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include <array>
#include <optional>

// Which X86 instructions the model covers, and what they do. Reading and
// writing code, loads and costs all go through this.

namespace superopt {

struct X86Block;

/// The class for new registers.
const llvm::TargetRegisterClass *classFor(unsigned Width,
                                          const llvm::X86Subtarget &ST);

/// Width of a full vector register, or 0 if \p MO is anything else.
unsigned vectorWidth(const llvm::MachineOperand &MO,
                     const llvm::MachineRegisterInfo &MRI);

struct MemoryConstant {
  llvm::SmallVector<uint8_t, MaxBytes> Bytes;
  bool HasUndef = false;
};

/// Instructions that only load a vector register.
struct LoadForm {
  unsigned Bytes;
  bool Repeats; // to fill the register; the rest is 0 otherwise
};

std::optional<LoadForm> loadForm(unsigned Opcode);

/// The same for instructions with 512 bits, too.
std::optional<LoadForm> loadForm(unsigned Opcode, const llvm::X86Subtarget &ST);

struct LoadedConstant {
  ByteValue Value = {};
  unsigned Width;
  /// Then other passes may assume another value than 0 for some bytes.
  bool HasUndef;
};

/// The constant that \p MI loads, if it does nothing else.
std::optional<LoadedConstant>
loadedConstant(const llvm::MachineInstr &MI,
               const llvm::MachineRegisterInfo &MRI);

/// An instruction as if its operands were in registers, even if one is a
/// constant in memory.
class Operation {
public:
  explicit Operation(const llvm::MachineInstr &MI);

  /// Without a mask, see commonOpcode().
  unsigned opcode() const { return Common; }
  /// Exactly the one for this size.
  unsigned instruction() const { return Form ? Form->Opcode : Opcode; }
  /// How it uses a mask, or null if it does not.
  const MaskedForm *form() const { return Form; }
  /// The constant that replaces an operand, or null.
  const LoadedConstant *constant() const {
    return ConstantOperand ? &Constant : nullptr;
  }
  /// The same, but only for operand \p I.
  const LoadedConstant *constant(unsigned I) const {
    return ConstantOperand && number(I) == ConstantOperand ? &Constant
                                                           : nullptr;
  }
  /// Any other operand.
  const llvm::MachineOperand &operand(unsigned I) const {
    return explicitOperand(number(I));
  }
  /// The same with those that are only there because of a mask.
  const llvm::MachineOperand &explicitOperand(unsigned I) const {
    const bool IsBehind = ConstantOperand && I > ConstantOperand;
    return MI.getOperand(IsBehind ? I + llvm::X86::AddrNumOperands - 1 : I);
  }
  /// Some are printed as signed bytes, and some AVX-512 forms have others.
  unsigned immediate(unsigned I) const {
    const int64_t Imm = operand(I).getImm();
    return (Form ? vexImmediate(Form->Opcode, Imm) : Imm) & 0xff;
  }

private:
  unsigned number(unsigned I) const { return Form ? Form->operand(I) : I; }

  void unfold();

  /// A load of which a mask clears or keeps elements. Returns false if it is
  /// anything else, or if the constant is not known.
  bool unfoldMaskedLoad();

  const llvm::MachineInstr &MI;
  unsigned Opcode; // if all operands were in registers
  const MaskedForm *Form = nullptr;
  unsigned Common;
  unsigned ConstantOperand = 0;
  LoadedConstant Constant = {{}, 0, false};
};

// The integer and floating point forms compute the same bits. Later passes
// (ExecutionDomainFix) pick the cheaper domain.
std::optional<Op> binaryOp(unsigned Opcode);

/// The instructions that get positions in whole registers from another one.
/// Those for 4 and 8 bytes move the same bits as integers or not.
struct PermuteForm {
  Op Opcode;
  uint8_t ElementBytes;
  uint16_t Width;
  unsigned Opcodes[3]; // the first one is for new code
  /// Whether the second register is the one with the positions of a PermuteTwo,
  /// and not the first one.
  static bool hasPositionsSecond(unsigned Opcode) {
    switch (Opcode) {
#define PERMUTE_TWO(NAME)                                                      \
  case llvm::X86::VPERMT2##NAME##Z128rr:                                       \
  case llvm::X86::VPERMT2##NAME##Z256rr:
      PERMUTE_TWO(B)
      PERMUTE_TWO(W)
      PERMUTE_TWO(D)
      PERMUTE_TWO(Q)
      PERMUTE_TWO(PS)
      PERMUTE_TWO(PD)
#undef PERMUTE_TWO
      return true;
    default:
      return false;
    }
  }
};

const PermuteForm *findPermuteForm(unsigned Opcode);

bool isTernary(unsigned Opcode);

/// The instructions that rotate to the right, which the model only has to the
/// left. Returns the size of the elements, or 0 for anything else.
unsigned rotateRightBytes(unsigned Opcode);

/// The instructions that repeat a number from a general purpose register.
struct ScalarBroadcast {
  unsigned ElementBytes, Width;
  unsigned Opcode;
};

/// The one for these elements and a result of \p Width bits.
unsigned scalarBroadcast(unsigned ElementBytes, unsigned Width);
/// Returns null if \p Opcode is not one of them.
const ScalarBroadcast *findScalarBroadcast(unsigned Opcode);

/// The element that an instruction replaces. Its operands are the vector, the
/// new element and an immediate.
struct Insert {
  Op Opcode;
  unsigned ElementBytes;
  unsigned Lane;
};

std::optional<Insert> insertOp(const Operation &I);

/// The instructions that collect sign bits in a general purpose register.
struct MoveMaskForm {
  uint8_t ElementBytes;
  uint16_t Width; // of the operand
  unsigned SSE2, AVX;
};

const MoveMaskForm *findMoveMaskForm(unsigned Opcode);

/// The instructions that move one element between a vector register and a
/// general purpose register.
struct ScalarForm {
  Op Opcode;
  uint8_t ElementBytes;
  bool HasLane; // as an immediate; it is the lowest one otherwise
  bool NeedsSSE41;
  unsigned SSE, AVX;
};

const ScalarForm *findScalarForm(unsigned Opcode);

/// The best one for \p N: only small elements need a lane for the lowest one.
const ScalarForm &scalarFormFor(const Node &N);

/// The instructions that make signed numbers larger.
struct ExtendForm {
  uint8_t ElementBytes, FromBits;
  unsigned SSE41, AVX, AVX2; // AVX2: to 256 bits
};

const ExtendForm *findExtendForm(unsigned Opcode);

/// The instructions that only set flags.
struct TestForm {
  uint8_t ElementBytes; // 0 if all bits count
  uint16_t Width;
  unsigned SSE41, AVX;
};

const TestForm *findTestForm(unsigned Opcode);

/// The operation that computes the flag that is read after \p Test, or nothing
/// if that is more than one flag or not known.
std::optional<Op> flagAfter(const llvm::MachineInstr &Test,
                            const llvm::TargetRegisterInfo &TRI);

/// Makes everything that reads a flag after \p Test read the other one, the
/// carry flag instead of the zero flag or the other way around. Only if
/// flagAfter knows which one it is.
void switchFlag(llvm::MachineInstr &Test, const llvm::TargetRegisterInfo &TRI);

/// The instructions that pick elements by the signs of a register.
struct BlendForm {
  uint8_t ElementBytes;
  uint16_t Width;
  unsigned AVX;
};

const BlendForm *findBlendForm(unsigned Opcode);

/// The width of the operands of the instruction for \p N.
unsigned operandWidth(const Node &N);

/// Returns null if \p Opcode is not in the table.
const ElementForm *findElementForm(unsigned Opcode);

/// The instruction computing a non-input node other than a Shuffle, or 0 if
/// \p ST has none.
unsigned opcodeFor(const Node &N, const llvm::X86Subtarget &ST);

/// Whether the register that an INSERT_SUBREG starts with is undefined.
bool startsUndefined(const llvm::MachineInstr &Insert,
                     const llvm::MachineRegisterInfo &MRI);

/// The part of a vector register with \p Width bits.
unsigned subregister(unsigned Width);

/// If \p MI only makes a value usable as a larger register with an undefined
/// upper part, returns that value.
const llvm::MachineOperand *widenedValue(const llvm::MachineInstr &MI,
                                         const llvm::MachineRegisterInfo &MRI);

/// Width of a general purpose register, or 0 if \p Reg is anything else.
unsigned scalarWidth(llvm::Register Reg, const llvm::MachineRegisterInfo &MRI);

/// A small number in a larger register can have undefined upper bits. If it is
/// the lower part of another register of the same size, returns that one: its
/// upper bits are as good as any.
llvm::Register wholeScalar(llvm::Register Reg,
                           const llvm::MachineRegisterInfo &MRI);

/// Whether the model has the operation of \p Opcode, for some operands.
bool isSupported(unsigned Opcode, const llvm::X86Subtarget &ST);

/// Whether \p MO is a virtual register that will be a vector register.
bool isVector(const llvm::MachineOperand &MO,
              const llvm::MachineRegisterInfo &MRI);

/// Whether \p Opcode is a supported operation with an operand in memory.
bool isSupportedWithLoad(unsigned Opcode);

/// Tries to make \p Load a part of its only user. Returns the new instruction,
/// but leaves the old ones in place.
llvm::MachineInstr *foldIntoUser(llvm::MachineInstr &Load,
                                 const llvm::X86InstrInfo &TII,
                                 llvm::MachineRegisterInfo &MRI,
                                 llvm::MachineInstr *&User);

/// Latency of an instruction, or 1 if \p ST does not know it.
unsigned latencyFor(unsigned Opcode, const llvm::X86Subtarget &ST);

/// The latency of every shuffleForms() entry, or UnavailableForm.
constexpr unsigned UnavailableForm = ~0u;

llvm::SmallVector<unsigned> formLatencies(const llvm::X86Subtarget &ST);

/// A comparison into a mask register. All of them, and those that get the
/// signs, are about as fast.
unsigned maskCompare(unsigned Width);

/// What \p ST can do with mask registers, except for the inputs and roots of a
/// block. False if it has none.
MaskModel maskModel(const llvm::X86Subtarget &ST);
/// The same with them.
MaskModel maskModel(const X86Block &Block, const Dag &D,
                    const llvm::X86Subtarget &ST);

/// The fastest instruction for the shuffle \p N, or null if there is none.
const ShuffleChoice *pickShuffle(const Node &N,
                                 llvm::ArrayRef<unsigned> FormLatencies);

} // namespace superopt

#endif
