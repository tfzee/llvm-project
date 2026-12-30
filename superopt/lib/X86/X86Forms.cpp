#include "X86Forms.h"
#include "MCTargetDesc/X86MCTargetDesc.h"
#include "X86Resources.h"
#include "superopt/X86Block.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVectorExtras.h"
#include "llvm/CodeGen/MachineBasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/Target/TargetMachine.h"

using namespace llvm;

namespace superopt {

const TargetRegisterClass *classFor(unsigned Width, const X86Subtarget &ST) {
  const bool IsLarge = usesEvex(ST);
  return Width == 32    ? &X86::GR32RegClass
         : Width == 64  ? &X86::GR64RegClass
         : Width == 128 ? IsLarge ? &X86::VR128XRegClass : &X86::VR128RegClass
         : Width == 512 ? &X86::VR512RegClass
         : IsLarge      ? &X86::VR256XRegClass
                        : &X86::VR256RegClass;
}

unsigned vectorWidth(const MachineOperand &MO, const MachineRegisterInfo &MRI) {
  if (!MO.isReg() || !MO.getReg().isVirtual() || MO.getSubReg() || MO.isUndef())
    return 0;
  const TargetRegisterClass *RC = MRI.getRegClassOrNull(MO.getReg());
  if (!RC)
    return 0;
  return X86::VR128XRegClass.hasSubClassEq(RC)   ? 128
         : X86::VR256XRegClass.hasSubClassEq(RC) ? 256
         : X86::VR512RegClass.hasSubClassEq(RC)  ? 512
                                                 : 0;
}

/// Appends the bytes of a constant in memory. Undefined ones become 0 and set
/// \p HasUndef. Returns false if the bytes are not known.
static bool appendBytes(const Constant *C, SmallVectorImpl<uint8_t> &Bytes,
                        bool &HasUndef) {
  if (auto *Ty = dyn_cast<FixedVectorType>(C->getType())) {
    // Elements smaller than a byte are packed.
    if (Ty->getScalarSizeInBits() % 8)
      return false;
    return all_of(seq(Ty->getNumElements()), [&](unsigned I) {
      const Constant *Element = C->getAggregateElement(I);
      return Element && appendBytes(Element, Bytes, HasUndef);
    });
  }
  const unsigned Bits = C->getType()->getPrimitiveSizeInBits();
  if (Bits == 0 || Bits % 8)
    return false;
  APInt Value(Bits, 0);
  if (isa<UndefValue>(C)) // or poison
    HasUndef = true;
  else if (auto *Int = dyn_cast<ConstantInt>(C))
    Value = Int->getValue();
  else if (auto *Float = dyn_cast<ConstantFP>(C))
    Value = Float->getValueAPF().bitcastToAPInt();
  else
    return false;
  for (unsigned I = 0; I != Bits; I += 8)
    Bytes.push_back(Value.extractBitsAsZExtValue(8, I));
  return true;
}

/// Whether loads from the constant pool need no base register that would have
/// to be computed first.
static bool canAddressConstants(const MachineFunction &MF) {
  const TargetMachine &TM = MF.getTarget();
  return MF.getSubtarget<X86Subtarget>().is64Bit()
             ? TM.getCodeModel() != CodeModel::Large
             : !TM.isPositionIndependent();
}

/// The constant that the memory operand of \p MI at \p FirstOperand refers to.
static std::optional<MemoryConstant> constantAt(const MachineInstr &MI,
                                                unsigned FirstOperand) {
  const MachineFunction &MF = *MI.getMF();
  if (!canAddressConstants(MF) ||
      MI.getNumOperands() < FirstOperand + X86::AddrNumOperands)
    return std::nullopt;
  auto Operand = [&](unsigned I) -> const MachineOperand & {
    return MI.getOperand(FirstOperand + I);
  };
  const MCRegister Base =
      MF.getSubtarget<X86Subtarget>().is64Bit() ? X86::RIP : X86::NoRegister;
  if (!Operand(X86::AddrBaseReg).isReg() ||
      Operand(X86::AddrBaseReg).getReg() != Base ||
      Operand(X86::AddrSegmentReg).getReg() ||
      Operand(X86::AddrDisp).getTargetFlags() != X86II::MO_NO_FLAG)
    return std::nullopt;
  const Constant *C = X86::getConstantFromPool(MI, FirstOperand);
  MemoryConstant Result;
  if (!C || !appendBytes(C, Result.Bytes, Result.HasUndef))
    return std::nullopt;
  return Result;
}

/// An opcode that stands for all sizes of an instruction: that of 256 bits for
/// those with 512, and without AVX-512 if possible. Shuffles can move bytes
/// anywhere in a register, so they have forms of their own.
static unsigned commonOpcode(unsigned Opcode, const X86Subtarget &ST) {
  if (const unsigned Vex = vexFor(Opcode, ST))
    return Vex;
  const unsigned Smaller = ymmFor(Opcode, ST);
  // The bytes of a shuffle depend on its width, so each has its own form.
  // Shifts are there as shuffles, too.
  const bool IsShuffle = findShuffleForm(Opcode) || findShuffleForm(Smaller);
  return Smaller && (!IsShuffle || findElementForm(Smaller)) ? Smaller : Opcode;
}

std::optional<LoadForm> loadForm(unsigned Opcode) {
  switch (Opcode) {
#define FULL_LOAD(NAME)                                                        \
  case X86::NAME##rm:                                                          \
  case X86::V##NAME##rm:                                                       \
    return LoadForm{16, true};                                                 \
  case X86::V##NAME##Yrm:                                                      \
    return LoadForm{32, true};
    FULL_LOAD(MOVAPS)
    FULL_LOAD(MOVAPD)
    FULL_LOAD(MOVUPS)
    FULL_LOAD(MOVUPD)
    FULL_LOAD(MOVDQA)
    FULL_LOAD(MOVDQU)
#undef FULL_LOAD
  case X86::VPBROADCASTBrm:
  case X86::VPBROADCASTBYrm:
    return LoadForm{1, true};
  case X86::VPBROADCASTWrm:
  case X86::VPBROADCASTWYrm:
    return LoadForm{2, true};
  case X86::VPBROADCASTDrm:
  case X86::VPBROADCASTDYrm:
  case X86::VBROADCASTSSrm:
  case X86::VBROADCASTSSYrm:
    return LoadForm{4, true};
  case X86::VPBROADCASTQrm:
  case X86::VPBROADCASTQYrm:
  case X86::VBROADCASTSDYrm:
  case X86::MOVDDUPrm:
  case X86::VMOVDDUPrm:
    return LoadForm{8, true};
  case X86::VBROADCASTF128rm:
  case X86::VBROADCASTI128rm:
    return LoadForm{16, true};
  case X86::MOVSSrm:
  case X86::VMOVSSrm:
  case X86::MOVDI2PDIrm:
  case X86::VMOVDI2PDIrm:
    return LoadForm{4, false};
  case X86::MOVSDrm:
  case X86::VMOVSDrm:
  case X86::MOVQI2PQIrm:
  case X86::VMOVQI2PQIrm:
    return LoadForm{8, false};
  default:
    return std::nullopt;
  }
}

std::optional<LoadForm> loadForm(unsigned Opcode, const X86Subtarget &ST) {
  if (Opcode == X86::VBROADCASTI64X4Zrm || Opcode == X86::VBROADCASTF64X4Zrm)
    return LoadForm{32, true};
  const unsigned Common = commonOpcode(Opcode, ST);
  std::optional<LoadForm> Form = loadForm(Common);
  if (Form && Form->Bytes == 32 && ymmFor(Opcode, ST))
    Form->Bytes = 64;
  return Form;
}

std::optional<LoadedConstant> loadedConstant(const MachineInstr &MI,
                                             const MachineRegisterInfo &MRI) {
  const std::optional<LoadForm> Form =
      loadForm(MI.getOpcode(), MI.getMF()->getSubtarget<X86Subtarget>());
  if (!Form)
    return std::nullopt;
  const unsigned Width = vectorWidth(MI.getOperand(0), MRI);
  std::optional<MemoryConstant> Memory = constantAt(MI, 1);
  if (!Width || !Memory || Memory->Bytes.size() < Form->Bytes)
    return std::nullopt;
  LoadedConstant Result{{}, Width, Memory->HasUndef};
  for (unsigned I = 0; I != Width / 8; ++I)
    if (Form->Repeats || I < Form->Bytes)
      Result.Value[I] = Memory->Bytes[I % Form->Bytes];
  return Result;
}

Operation::Operation(const MachineInstr &MI) : MI(MI), Opcode(MI.getOpcode()) {
  unfold();
  const X86Subtarget &ST = MI.getMF()->getSubtarget<X86Subtarget>();
  Form = findMaskedForm(Opcode, *ST.getInstrInfo());
  Common = commonOpcode(instruction(), ST);
}

void Operation::unfold() {
  const X86FoldTableEntry *Entry = lookupUnfoldTable(Opcode);
  if (!Entry && unfoldMaskedLoad())
    return;
  if (!Entry || !(Entry->Flags & TB_FOLDED_LOAD) ||
      Entry->Flags & (TB_FOLDED_STORE | TB_BCAST_MASK))
    return;
  const unsigned Index = Entry->Flags & TB_INDEX_MASK;
  if (Index == 0)
    return;
  const MCInstrDesc &Desc =
      MI.getMF()->getSubtarget().getInstrInfo()->get(Entry->DstOp);
  const int RegClass = Desc.operands()[Index].RegClass;
  const unsigned Width =
      RegClass == X86::VR128RegClassID || RegClass == X86::VR128XRegClassID
          ? 128
      : RegClass == X86::VR256RegClassID || RegClass == X86::VR256XRegClassID
          ? 256
      : RegClass == X86::VR512RegClassID ? 512
                                         : 0;
  std::optional<MemoryConstant> Memory = constantAt(MI, Index);
  if (!Width || !Memory)
    return;
  Opcode = Entry->DstOp;
  ConstantOperand = Index;
  // Instructions that load less ignore the rest of a register.
  Constant = {{}, Width, Memory->HasUndef};
  copy(ArrayRef(Memory->Bytes).take_front(Width / 8), Constant.Value.begin());
}

bool Operation::unfoldMaskedLoad() {
  const X86Subtarget &ST = MI.getMF()->getSubtarget<X86Subtarget>();
  const MaskedLoad *Load = findMaskedLoad(Opcode, *ST.getInstrInfo());
  if (!Load)
    return false;
  const std::optional<LoadForm> Form = loadForm(Load->Opcode, ST);
  std::optional<MemoryConstant> Memory = constantAt(MI, Load->Address);
  if (!Form || !Memory || Memory->Bytes.size() < Form->Bytes)
    return false;
  Opcode = Load->Move;
  ConstantOperand = Load->Address;
  Constant = {{}, Load->Width, Memory->HasUndef};
  for (unsigned I = 0; I != Load->Width / 8; ++I)
    if (Form->Repeats || I < Form->Bytes)
      Constant.Value[I] = Memory->Bytes[I % Form->Bytes];
  return true;
}

std::optional<Op> binaryOp(unsigned Opcode) {
  switch (Opcode) {
#define LOGIC_OP(NAME, OP)                                                     \
  case X86::P##NAME##rr:                                                       \
  case X86::NAME##PSrr:                                                        \
  case X86::NAME##PDrr:                                                        \
  case X86::VP##NAME##rr:                                                      \
  case X86::V##NAME##PSrr:                                                     \
  case X86::V##NAME##PDrr:                                                     \
  case X86::VP##NAME##Yrr:                                                     \
  case X86::V##NAME##PSYrr:                                                    \
  case X86::V##NAME##PDYrr:                                                    \
    return OP;
    LOGIC_OP(AND, Op::And)
    LOGIC_OP(OR, Op::Or)
    LOGIC_OP(XOR, Op::Xor)
    LOGIC_OP(ANDN, Op::AndN)
#undef LOGIC_OP
  default:
    return std::nullopt;
  }
}

static constexpr PermuteForm PermuteForms[] = {
    {Op::PermuteElements, 4, 256, {X86::VPERMDYrr, X86::VPERMPSYrr}},
    {Op::PermuteElements, 1, 128, {X86::VPERMBZ128rr}},
    {Op::PermuteElements, 1, 256, {X86::VPERMBZ256rr}},
    {Op::PermuteElements, 2, 128, {X86::VPERMWZ128rr}},
    {Op::PermuteElements, 2, 256, {X86::VPERMWZ256rr}},
    {Op::PermuteElements, 8, 256, {X86::VPERMQZ256rr, X86::VPERMPDZ256rr}},
#define PERMUTE_TWO(NAME) {X86::VPERMT2##NAME##rr, X86::VPERMI2##NAME##rr}
    {Op::PermuteTwo, 1, 128, PERMUTE_TWO(BZ128)},
    {Op::PermuteTwo, 1, 256, PERMUTE_TWO(BZ256)},
    {Op::PermuteTwo, 2, 128, PERMUTE_TWO(WZ128)},
    {Op::PermuteTwo, 2, 256, PERMUTE_TWO(WZ256)},
    {Op::PermuteTwo, 4, 128, PERMUTE_TWO(DZ128)},
    {Op::PermuteTwo, 4, 256, PERMUTE_TWO(DZ256)},
    {Op::PermuteTwo, 8, 128, PERMUTE_TWO(QZ128)},
    {Op::PermuteTwo, 8, 256, PERMUTE_TWO(QZ256)},
    {Op::PermuteTwo, 4, 128, PERMUTE_TWO(PSZ128)},
    {Op::PermuteTwo, 4, 256, PERMUTE_TWO(PSZ256)},
    {Op::PermuteTwo, 8, 128, PERMUTE_TWO(PDZ128)},
    {Op::PermuteTwo, 8, 256, PERMUTE_TWO(PDZ256)},
#undef PERMUTE_TWO
};

const PermuteForm *findPermuteForm(unsigned Opcode) {
  const auto *Form = find_if(PermuteForms, [&](const PermuteForm &F) {
    return Opcode && is_contained(F.Opcodes, Opcode);
  });
  return Form == std::end(PermuteForms) ? nullptr : Form;
}

bool isTernary(unsigned Opcode) {
  return is_contained({X86::VPTERNLOGDZ128rri, X86::VPTERNLOGDZ256rri,
                       X86::VPTERNLOGQZ128rri, X86::VPTERNLOGQZ256rri},
                      Opcode);
}

unsigned rotateRightBytes(unsigned Opcode) {
  if (is_contained({X86::VPRORDZ128ri, X86::VPRORDZ256ri, X86::VPRORDZri},
                   Opcode))
    return 4;
  return is_contained({X86::VPRORQZ128ri, X86::VPRORQZ256ri, X86::VPRORQZri},
                      Opcode)
             ? 8
             : 0;
}

static constexpr ScalarBroadcast ScalarBroadcasts[] = {
    {1, 128, X86::VPBROADCASTBrZ128rr}, {1, 256, X86::VPBROADCASTBrZ256rr},
    {1, 512, X86::VPBROADCASTBrZrr},    {2, 128, X86::VPBROADCASTWrZ128rr},
    {2, 256, X86::VPBROADCASTWrZ256rr}, {2, 512, X86::VPBROADCASTWrZrr},
    {4, 128, X86::VPBROADCASTDrZ128rr}, {4, 256, X86::VPBROADCASTDrZ256rr},
    {4, 512, X86::VPBROADCASTDrZrr},    {8, 128, X86::VPBROADCASTQrZ128rr},
    {8, 256, X86::VPBROADCASTQrZ256rr}, {8, 512, X86::VPBROADCASTQrZrr},
};

unsigned scalarBroadcast(unsigned ElementBytes, unsigned Width) {
  return find_if(ScalarBroadcasts,
                 [&](const ScalarBroadcast &F) {
                   return F.ElementBytes == ElementBytes && F.Width == Width;
                 })
      ->Opcode;
}
const ScalarBroadcast *findScalarBroadcast(unsigned Opcode) {
  const auto *Form = find_if(ScalarBroadcasts, [&](const ScalarBroadcast &F) {
    return F.Opcode == Opcode;
  });
  return Form == std::end(ScalarBroadcasts) ? nullptr : Form;
}

std::optional<Insert> insertOp(const Operation &I) {
  auto Imm = [&] { return I.immediate(3); };
  switch (I.opcode()) {
  case X86::PINSRBrri:
  case X86::VPINSRBrri:
    return Insert{Op::InsertScalar, 1, Imm() % 16};
  case X86::PINSRWrri:
  case X86::VPINSRWrri:
    return Insert{Op::InsertScalar, 2, Imm() % 8};
  case X86::PINSRDrri:
  case X86::VPINSRDrri:
    return Insert{Op::InsertScalar, 4, Imm() % 4};
  case X86::PINSRQrri:
  case X86::VPINSRQrri:
    return Insert{Op::InsertScalar, 8, Imm() % 2};
  case X86::INSERTPSrri:
  case X86::VINSERTPSrri:
    // Only without its extras: bits 0-3 clear elements of the result, bits 6-7
    // select an element other than the lowest.
    if (Imm() & 0xcf)
      return std::nullopt;
    return Insert{Op::InsertVector, 4, Imm() >> 4 & 3};
  case X86::VINSERTF128rri:
  case X86::VINSERTI128rri:
    return Insert{Op::InsertVector, 16, Imm() % 2};
  default:
    return std::nullopt;
  }
}

static constexpr MoveMaskForm MoveMaskForms[] = {
    {1, 128, X86::PMOVMSKBrr, X86::VPMOVMSKBrr},
    {1, 256, 0, X86::VPMOVMSKBYrr}, // needs AVX2
    {4, 128, X86::MOVMSKPSrr, X86::VMOVMSKPSrr},
    {4, 256, 0, X86::VMOVMSKPSYrr},
    {8, 128, X86::MOVMSKPDrr, X86::VMOVMSKPDrr},
    {8, 256, 0, X86::VMOVMSKPDYrr},
};

const MoveMaskForm *findMoveMaskForm(unsigned Opcode) {
  const auto *Form = find_if(MoveMaskForms, [&](const MoveMaskForm &F) {
    return F.SSE2 == Opcode || F.AVX == Opcode;
  });
  return Form == std::end(MoveMaskForms) ? nullptr : Form;
}

static constexpr ScalarForm ScalarForms[] = {
    {Op::ScalarToVector, 4, false, false, X86::MOVDI2PDIrr, X86::VMOVDI2PDIrr},
    {Op::ScalarToVector, 8, false, false, X86::MOV64toPQIrr,
     X86::VMOV64toPQIrr},
    {Op::ExtractScalar, 4, false, false, X86::MOVPDI2DIrr, X86::VMOVPDI2DIrr},
    {Op::ExtractScalar, 8, false, false, X86::MOVPQIto64rr, X86::VMOVPQIto64rr},
    {Op::ExtractScalar, 1, true, true, X86::PEXTRBrri, X86::VPEXTRBrri},
    {Op::ExtractScalar, 2, true, false, X86::PEXTRWrri, X86::VPEXTRWrri},
    {Op::ExtractScalar, 4, true, true, X86::PEXTRDrri, X86::VPEXTRDrri},
    {Op::ExtractScalar, 8, true, true, X86::PEXTRQrri, X86::VPEXTRQrri},
    {Op::ExtractScalar, 4, true, true, X86::EXTRACTPSrri, X86::VEXTRACTPSrri},
};

const ScalarForm *findScalarForm(unsigned Opcode) {
  const auto *Form = find_if(ScalarForms, [&](const ScalarForm &F) {
    return F.SSE == Opcode || F.AVX == Opcode;
  });
  return Form == std::end(ScalarForms) ? nullptr : Form;
}

const ScalarForm &scalarFormFor(const Node &N) {
  return *find_if(ScalarForms, [&](const ScalarForm &F) {
    return F.Opcode == N.Opcode && F.ElementBytes == N.ElementBytes &&
           (F.HasLane || N.Lane == 0);
  });
}

static constexpr ExtendForm ExtendForms[] = {
    {2, 8, X86::PMOVSXBWrr, X86::VPMOVSXBWrr, X86::VPMOVSXBWYrr},
    {4, 8, X86::PMOVSXBDrr, X86::VPMOVSXBDrr, X86::VPMOVSXBDYrr},
    {8, 8, X86::PMOVSXBQrr, X86::VPMOVSXBQrr, X86::VPMOVSXBQYrr},
    {4, 16, X86::PMOVSXWDrr, X86::VPMOVSXWDrr, X86::VPMOVSXWDYrr},
    {8, 16, X86::PMOVSXWQrr, X86::VPMOVSXWQrr, X86::VPMOVSXWQYrr},
    {8, 32, X86::PMOVSXDQrr, X86::VPMOVSXDQrr, X86::VPMOVSXDQYrr},
};

const ExtendForm *findExtendForm(unsigned Opcode) {
  const auto *Form = find_if(ExtendForms, [&](const ExtendForm &F) {
    return F.SSE41 == Opcode || F.AVX == Opcode || F.AVX2 == Opcode;
  });
  return Form == std::end(ExtendForms) ? nullptr : Form;
}

static constexpr TestForm TestForms[] = {
    {0, 128, X86::PTESTrr, X86::VPTESTrr}, {0, 256, 0, X86::VPTESTYrr},
    {4, 128, 0, X86::VTESTPSrr},           {4, 256, 0, X86::VTESTPSYrr},
    {8, 128, 0, X86::VTESTPDrr},           {8, 256, 0, X86::VTESTPDYrr},
};

const TestForm *findTestForm(unsigned Opcode) {
  const auto *Form = find_if(TestForms, [&](const TestForm &F) {
    return F.SSE41 == Opcode || F.AVX == Opcode;
  });
  return Form == std::end(TestForms) ? nullptr : Form;
}

std::optional<Op> flagAfter(const MachineInstr &Test,
                            const TargetRegisterInfo &TRI) {
  const MachineBasicBlock &MBB = *Test.getParent();
  std::optional<Op> Result;
  for (const MachineInstr &MI :
       make_range(std::next(Test.getIterator()), MBB.instr_end())) {
    if (MI.isDebugInstr())
      continue;
    if (MI.readsRegister(X86::EFLAGS, &TRI)) {
      Op Flag;
      switch (X86::getCondFromMI(MI)) {
      case X86::COND_E:
      case X86::COND_NE:
        Flag = Op::TestZero;
        break;
      case X86::COND_B:
      case X86::COND_AE:
        Flag = Op::TestCarry;
        break;
      default:
        return std::nullopt;
      }
      if (Result && *Result != Flag)
        return std::nullopt;
      Result = Flag;
    }
    if (MI.modifiesRegister(X86::EFLAGS, &TRI))
      return Result;
  }
  if (any_of(MBB.successors(), [](const MachineBasicBlock *Next) {
        return Next->isLiveIn(X86::EFLAGS);
      }))
    return std::nullopt;
  return Result;
}

void switchFlag(MachineInstr &Test, const TargetRegisterInfo &TRI) {
  auto Other = [](X86::CondCode Condition) {
    switch (Condition) {
    case X86::COND_E:
      return X86::COND_B;
    case X86::COND_NE:
      return X86::COND_AE;
    case X86::COND_B:
      return X86::COND_E;
    case X86::COND_AE:
      return X86::COND_NE;
    default:
      llvm_unreachable("reads another flag");
    }
  };
  for (MachineInstr &MI : make_range(std::next(Test.getIterator()),
                                     Test.getParent()->instr_end())) {
    if (MI.isDebugInstr())
      continue;
    if (MI.readsRegister(X86::EFLAGS, &TRI)) {
      const unsigned Operand =
          X86::getCondSrcNoFromDesc(MI.getDesc()) + MI.getDesc().getNumDefs();
      MI.getOperand(Operand).setImm(Other(X86::getCondFromMI(MI)));
    }
    if (MI.modifiesRegister(X86::EFLAGS, &TRI))
      return;
  }
}

static constexpr BlendForm BlendForms[] = {
    {1, 128, X86::VPBLENDVBrrr}, {1, 256, X86::VPBLENDVBYrrr}, // needs AVX2
    {4, 128, X86::VBLENDVPSrrr}, {4, 256, X86::VBLENDVPSYrrr},
    {8, 128, X86::VBLENDVPDrrr}, {8, 256, X86::VBLENDVPDYrrr},
};

const BlendForm *findBlendForm(unsigned Opcode) {
  const auto *Form =
      find_if(BlendForms, [&](const BlendForm &F) { return F.AVX == Opcode; });
  return Form == std::end(BlendForms) ? nullptr : Form;
}

unsigned operandWidth(const Node &N) {
  return N.SourceBytes ? N.SourceBytes * 8 : N.Width;
}

const ElementForm *findElementForm(unsigned Opcode) {
  for (const ElementForm &Form : elementForms())
    if (is_contained({Form.SSE2, Form.AVX, Form.AVX2}, Opcode))
      return &Form;
  return nullptr;
}

/// The same for 512 bits. Comparisons and blends need a mask register, see
/// exportBlock.
static unsigned opcodeFor512(const Node &N, const X86Subtarget &ST) {
  if (!usesEvex(ST))
    return 0;
  auto BySize = [&](unsigned B, unsigned W, unsigned D, unsigned Q) {
    return N.ElementBytes == 1   ? B
           : N.ElementBytes == 2 ? W
           : N.ElementBytes == 4 ? D
                                 : Q;
  };
  switch (N.Opcode) {
  case Op::Zero:
    return X86::V_SET0;
  case Op::Ones:
    return X86::AVX512_512_SETALLONES;
  case Op::Const:
    return X86::VMOVDQA64Zrm;
  case Op::CompareEqual:
  case Op::CompareGreater:
    return BySize(X86::VPCMPBZrri, X86::VPCMPWZrri, X86::VPCMPDZrri,
                  X86::VPCMPQZrri);
  case Op::CompareGreaterUnsigned:
    return BySize(X86::VPCMPUBZrri, X86::VPCMPUWZrri, X86::VPCMPUDZrri,
                  X86::VPCMPUQZrri);
  case Op::Blend:
    return BySize(X86::VPBLENDMBZrrk, X86::VPBLENDMWZrrk, X86::VPBLENDMDZrrk,
                  X86::VPBLENDMQZrrk);
  case Op::MoveMask:
  case Op::TestZero:
  case Op::TestCarry:
  case Op::InsertScalar:
  case Op::InsertVector:
  case Op::ScalarToVector:
  case Op::ExtractScalar:
    return 0;
  default: {
    Node Smaller = N;
    Smaller.Width = 256;
    return zmmFor(opcodeFor(Smaller, ST), ST);
  }
  }
}

unsigned opcodeFor(const Node &N, const X86Subtarget &ST) {
  if (operandWidth(N) == 512)
    return opcodeFor512(N, ST);
  if (isConstant(N.Opcode) && N.Width < 128)
    return N.Width == 32   ? X86::MOV32ri // leaves the flags alone
           : N.Width == 64 ? X86::MOV64ri
                           : 0;
  const bool Is256 = operandWidth(N) == 256;
  auto Pick = [&](unsigned SSE2, unsigned AVX, unsigned AVXY, unsigned AVX2Y) {
    if (Is256)
      return ST.hasAVX2() ? AVX2Y : ST.hasAVX() ? AVXY : 0;
    return ST.hasAVX() ? AVX : ST.hasSSE2() ? SSE2 : 0;
  };
  auto Pick41 = [&](unsigned SSE41, unsigned AVX) -> unsigned {
    return ST.hasAVX() ? AVX : ST.hasSSE41() ? SSE41 : 0;
  };
  switch (N.Opcode) {
  case Op::And:
    return Pick(X86::PANDrr, X86::VPANDrr, X86::VANDPSYrr, X86::VPANDYrr);
  case Op::Or:
    return Pick(X86::PORrr, X86::VPORrr, X86::VORPSYrr, X86::VPORYrr);
  case Op::Xor:
    return Pick(X86::PXORrr, X86::VPXORrr, X86::VXORPSYrr, X86::VPXORYrr);
  case Op::AndN:
    return Pick(X86::PANDNrr, X86::VPANDNrr, X86::VANDNPSYrr, X86::VPANDNYrr);
  case Op::Zero:
    // 256 bits: V_SET0 clears the whole register, see exportBlock.
    if (!(Is256 ? ST.hasAVX() : ST.hasSSE2()))
      return 0;
    return X86::V_SET0;
  case Op::Ones:
    if (Is256)
      return ST.hasAVX2() ? X86::AVX2_SETALLONES : 0;
    return ST.hasSSE2() ? X86::V_SETALLONES : 0;
  case Op::Const:
    return Pick(X86::MOVDQArm, X86::VMOVDQArm, X86::VMOVDQAYrm,
                X86::VMOVDQAYrm);
  case Op::ShiftLeft:
  case Op::ShiftRight:
  case Op::ShiftRightSigned:
  case Op::RotateLeft:
  case Op::Add:
  case Op::Subtract:
  case Op::CompareEqual:
  case Op::CompareGreater:
  case Op::MultiplyLow:
  case Op::MultiplyHigh:
  case Op::MultiplyHighSigned:
  case Op::MultiplyAddWords:
  case Op::MultiplyAddBytes:
  case Op::MultiplyHalves:
  case Op::MinUnsigned:
  case Op::MaxUnsigned:
  case Op::MinSigned:
  case Op::MaxSigned:
  case Op::Average:
  case Op::AddSaturated:
  case Op::SubtractSaturated:
  case Op::AddSaturatedSigned:
  case Op::SubtractSaturatedSigned:
  case Op::Absolute:
  case Op::SumOfDifferences:
  case Op::ShiftLeftVariable:
  case Op::ShiftRightVariable:
  case Op::PackSigned:
  case Op::PackUnsigned: {
    if (N.Opcode == Op::PackUnsigned && N.ElementBytes == 4 && !ST.hasSSE41())
      return 0;
    if (N.Opcode == Op::RotateLeft && !usesEvex(ST))
      return 0;
    if (isCompare(N.Opcode) && N.ElementBytes == 8 &&
        !(N.Opcode == Op::CompareEqual ? ST.hasSSE41() : ST.hasSSE42()))
      return 0;
    if ((N.Opcode == Op::MultiplyAddBytes || N.Opcode == Op::Absolute) &&
        !ST.hasSSSE3())
      return 0;
    if (N.Opcode == Op::MultiplyLow && N.ElementBytes == 4 && !ST.hasSSE41())
      return 0;
    // SSE2 only has those of unsigned bytes and signed words.
    if (isMinMax(N.Opcode) &&
        N.ElementBytes != (isSignedMinMax(N.Opcode) ? 2 : 1) && !ST.hasSSE41())
      return 0;
    if (isVariableShift(N.Opcode) && !ST.hasAVX2())
      return 0;
    const ElementForm *Form =
        find_if(elementForms(), [&](const ElementForm &F) {
          return F.Opcode == N.Opcode && F.ElementBytes == N.ElementBytes;
        });
    if (Form == elementForms().end())
      return 0;
    return Pick(Form->SSE2, Form->AVX, 0, Form->AVX2);
  }
  case Op::MoveMask: {
    const auto *Form = find_if(MoveMaskForms, [&](const MoveMaskForm &F) {
      return F.ElementBytes == N.ElementBytes && F.Width == N.SourceBytes * 8;
    });
    if (Is256 && N.ElementBytes == 1 && !ST.hasAVX2())
      return 0;
    return ST.hasAVX() ? Form->AVX : ST.hasSSE2() ? Form->SSE2 : 0;
  }
  case Op::TestZero:
  case Op::TestCarry: {
    const auto *Form = find_if(TestForms, [&](const TestForm &F) {
      return F.ElementBytes == N.ElementBytes && F.Width == N.SourceBytes * 8;
    });
    return ST.hasAVX() ? Form->AVX : ST.hasSSE41() ? Form->SSE41 : 0;
  }
  case Op::ShuffleBytes:
    if (Is256)
      return ST.hasAVX2() ? X86::VPSHUFBYrr : 0;
    return ST.hasAVX() ? X86::VPSHUFBrr : ST.hasSSSE3() ? X86::PSHUFBrr : 0;
  case Op::PermuteElements:
  case Op::PermuteTwo: {
    const auto *Form = find_if(PermuteForms, [&](const PermuteForm &F) {
      return F.Opcode == N.Opcode && F.ElementBytes == N.ElementBytes &&
             F.Width == N.Width;
    });
    if (Form == std::end(PermuteForms))
      return 0;
    if (Form->Opcodes[0] == X86::VPERMDYrr)
      return ST.hasAVX2() ? Form->Opcodes[0] : 0;
    return usesEvex(ST) && (N.ElementBytes != 1 || ST.hasVBMI())
               ? Form->Opcodes[0]
               : 0;
  }
  case Op::CompareGreaterUnsigned: // into a mask register, see exportBlock
    if (!usesEvex(ST))
      return 0;
    switch (N.ElementBytes) {
    case 1:
      return Is256 ? X86::VPCMPUBZ256rri : X86::VPCMPUBZ128rri;
    case 2:
      return Is256 ? X86::VPCMPUWZ256rri : X86::VPCMPUWZ128rri;
    case 4:
      return Is256 ? X86::VPCMPUDZ256rri : X86::VPCMPUDZ128rri;
    default:
      return Is256 ? X86::VPCMPUQZ256rri : X86::VPCMPUQZ128rri;
    }
  case Op::Ternary:
    return !usesEvex(ST) ? 0
           : Is256       ? X86::VPTERNLOGQZ256rri
                         : X86::VPTERNLOGQZ128rri;
  case Op::Blend: { // the forms without AVX need their selector in XMM0
    if (!ST.hasAVX())
      return 0;
    const auto *Form = find_if(BlendForms, [&](const BlendForm &F) {
      return F.ElementBytes == N.ElementBytes && F.Width == N.Width;
    });
    if (Form == std::end(BlendForms) ||
        (Is256 && N.ElementBytes == 1 && !ST.hasAVX2()))
      return 0;
    return Form->AVX;
  }
  case Op::SignExtend: {
    const ExtendForm &Form = *find_if(ExtendForms, [&](const ExtendForm &F) {
      return F.ElementBytes == N.ElementBytes && F.FromBits == N.Amount;
    });
    return Is256 ? Pick(0, 0, 0, Form.AVX2) : Pick41(Form.SSE41, Form.AVX);
  }
  case Op::ScalarToVector:
  case Op::ExtractScalar: {
    const ScalarForm &Form = scalarFormFor(N);
    if (N.ElementBytes == 8 && !ST.is64Bit())
      return 0;
    if (ST.hasAVX())
      return Form.AVX;
    return Form.NeedsSSE41 ? ST.hasSSE41() ? Form.SSE : 0
           : ST.hasSSE2()  ? Form.SSE
                           : 0;
  }
  case Op::InsertScalar:
    if (Is256)
      return 0;
    switch (N.ElementBytes) {
    case 1:
      return Pick41(X86::PINSRBrri, X86::VPINSRBrri);
    case 2:
      return Pick(X86::PINSRWrri, X86::VPINSRWrri, 0, 0);
    case 4:
      return Pick41(X86::PINSRDrri, X86::VPINSRDrri);
    case 8:
      return ST.is64Bit() ? Pick41(X86::PINSRQrri, X86::VPINSRQrri) : 0;
    }
    return 0;
  case Op::InsertVector:
    if (Is256)
      return N.ElementBytes == 16
                 ? Pick(0, 0, X86::VINSERTF128rri, X86::VINSERTI128rri)
                 : 0;
    return N.ElementBytes == 4 ? Pick41(X86::INSERTPSrri, X86::VINSERTPSrri)
                               : 0;
  case Op::Input:
  case Op::Shuffle:
    break;
  }
  llvm_unreachable("not computed by a fixed instruction");
}

bool startsUndefined(const MachineInstr &Insert,
                     const MachineRegisterInfo &MRI) {
  const MachineOperand &Old = Insert.getOperand(1);
  if (Old.isUndef())
    return true;
  const MachineInstr *Def =
      Old.getReg().isVirtual() ? MRI.getVRegDef(Old.getReg()) : nullptr;
  return Def && Def->isImplicitDef();
}

unsigned subregister(unsigned Width) {
  return Width == 128 ? X86::sub_xmm : X86::sub_ymm;
}

const MachineOperand *widenedValue(const MachineInstr &MI,
                                   const MachineRegisterInfo &MRI) {
  if (MI.getOpcode() != TargetOpcode::INSERT_SUBREG ||
      !vectorWidth(MI.getOperand(0), MRI) ||
      !vectorWidth(MI.getOperand(2), MRI) ||
      MI.getOperand(3).getImm() !=
          subregister(vectorWidth(MI.getOperand(2), MRI)) ||
      !startsUndefined(MI, MRI))
    return nullptr;
  return &MI.getOperand(2);
}

unsigned scalarWidth(Register Reg, const MachineRegisterInfo &MRI) {
  const TargetRegisterClass *RC =
      Reg.isVirtual() ? MRI.getRegClassOrNull(Reg) : nullptr;
  if (!RC)
    return 0;
  return X86::GR32RegClass.hasSubClassEq(RC)   ? 32
         : X86::GR64RegClass.hasSubClassEq(RC) ? 64
                                               : 0;
}

Register wholeScalar(Register Reg, const MachineRegisterInfo &MRI) {
  const MachineInstr *Insert = MRI.getVRegDef(Reg);
  if (!Insert || Insert->getOpcode() != TargetOpcode::INSERT_SUBREG ||
      !startsUndefined(*Insert, MRI))
    return Reg;
  const MachineOperand &Part = Insert->getOperand(2);
  if (!Part.getReg().isVirtual() || Part.getSubReg() || Part.isUndef())
    return Reg;
  const MachineInstr *Copy = MRI.getVRegDef(Part.getReg());
  if (!Copy || !Copy->isCopy())
    return Reg;
  const MachineOperand &Whole = Copy->getOperand(1);
  if (Whole.isUndef() ||
      Whole.getSubReg() != unsigned(Insert->getOperand(3).getImm()) ||
      scalarWidth(Whole.getReg(), MRI) != scalarWidth(Reg, MRI))
    return Reg;
  return Whole.getReg();
}

static bool isCoveredInRegisters(unsigned Opcode);

bool isSupported(unsigned Opcode, const X86Subtarget &ST) {
  const X86InstrInfo &TII = *ST.getInstrInfo();
  if (const MaskedForm *Form = findMaskedForm(Opcode, TII))
    return Form->IsMove || Form->IsBlend ||
           isCoveredInRegisters(commonOpcode(Form->Opcode, ST));
  return isCoveredInRegisters(commonOpcode(Opcode, ST)) ||
         findMaskOperation(Opcode, TII) || maskToVector(Opcode, TII);
}

/// The same for instructions without masks.
static bool isCoveredInRegisters(unsigned Opcode) {
  switch (Opcode) {
  case X86::PINSRBrri:
  case X86::VPINSRBrri:
  case X86::PINSRWrri:
  case X86::VPINSRWrri:
  case X86::PINSRDrri:
  case X86::VPINSRDrri:
  case X86::PINSRQrri:
  case X86::VPINSRQrri:
  case X86::PSHUFBrr:
  case X86::VPSHUFBrr:
  case X86::VPSHUFBYrr:
  case X86::V_SET0:
  case X86::V_SETALLONES:
  case X86::AVX2_SETALLONES:
  case X86::AVX512_512_SETALLONES:
    return true;
  default:
    return binaryOp(Opcode) || findElementForm(Opcode) ||
           findShuffleForm(Opcode) || findMoveMaskForm(Opcode) ||
           findTestForm(Opcode) || findBlendForm(Opcode) ||
           findScalarForm(Opcode) || findExtendForm(Opcode) ||
           findPermuteForm(Opcode) || isTernary(Opcode) ||
           rotateRightBytes(Opcode) || findScalarBroadcast(Opcode);
  }
}

bool isVector(const MachineOperand &MO, const MachineRegisterInfo &MRI) {
  if (!MO.isReg() || !MO.getReg().isVirtual())
    return false;
  const TargetRegisterClass *RC = MRI.getRegClassOrNull(MO.getReg());
  return RC && any_of(ArrayRef<const TargetRegisterClass *>(
                          {&X86::VR128XRegClass, &X86::VR256XRegClass,
                           &X86::VR512RegClass, &X86::FR16XRegClass,
                           &X86::FR32XRegClass, &X86::FR64XRegClass}),
                      [&](const TargetRegisterClass *Vector) {
                        return Vector->hasSubClassEq(RC);
                      });
}

bool isSupportedWithLoad(unsigned Opcode) {
  // The table from memory to registers does not have all of them.
  static const DenseSet<unsigned> Opcodes = [] {
    DenseSet<unsigned> Opcodes;
    for (unsigned Reg = 0; Reg != X86::INSTRUCTION_LIST_END; ++Reg)
      if (isCoveredInRegisters(Reg))
        for (unsigned Operand : {1, 2, 3})
          if (const X86FoldTableEntry *Entry = lookupFoldTable(Reg, Operand))
            Opcodes.insert(Entry->DstOp);
    return Opcodes;
  }();
  // Loads that also move bytes, like broadcasts, are shuffles for us.
  return Opcodes.contains(Opcode) || loadForm(Opcode) || findExtendLoad(Opcode);
}

bool isCovered(unsigned Opcode) {
  return isCoveredInRegisters(Opcode) || isSupportedWithLoad(Opcode);
}

bool canEmit(const Node &N, const MachineFunction &MF) {
  const X86Subtarget &ST = MF.getSubtarget<X86Subtarget>();
  if (N.Opcode == Op::Const && !canAddressConstants(MF))
    return false;
  if (N.Opcode != Op::Shuffle)
    return opcodeFor(N, ST) != 0;
  return isLowHalf(N) ||
         any_of(shuffleChoices(N),
                [&](ShuffleChoice C) {
                  return isAvailable(shuffleForms()[C.Form], ST);
                }) ||
         // With positions from memory, if these are no masks.
         (usesEvex(ST) && ST.hasVBMI() && resizedElements(N));
}

unsigned latencyFor(unsigned Opcode, const X86Subtarget &ST) {
  const MCSchedClassDesc *Class = schedClassFor(Opcode, ST);
  const int Latency =
      Class ? MCSchedModel::computeInstrLatency(ST, *Class) : -1;
  return Latency < 0 ? 1 : std::max(0, Latency + latencyCorrection(Opcode, ST));
}

SmallVector<unsigned> formLatencies(const X86Subtarget &ST) {
  return map_to_vector(shuffleForms(), [&](const ShuffleForm &Form) {
    return isAvailable(Form, ST) ? latencyFor(Form.Opcode, ST)
                                 : UnavailableForm;
  });
}

const ShuffleChoice *pickShuffle(const Node &N,
                                 ArrayRef<unsigned> FormLatencies) {
  // Registers of 512 bits are never faster, and can keep more units busy.
  auto Key = [&](const ShuffleChoice &C) {
    const ShuffleForm &Form = shuffleForms()[C.Form];
    return std::pair(Form.Width == 512 || Form.NarrowsLargest,
                     FormLatencies[C.Form]);
  };
  const ShuffleChoice *Best = nullptr;
  for (const ShuffleChoice &C : shuffleChoices(N))
    if (FormLatencies[C.Form] != UnavailableForm &&
        (!Best || Key(C) < Key(*Best)))
      Best = &C;
  return Best;
}

unsigned maskCompare(unsigned Width) {
  return Width == 512   ? X86::VPCMPEQDZrr
         : Width == 256 ? X86::VPCMPEQDZ256rr
                        : X86::VPCMPEQDZ128rr;
}

MaskModel maskModel(const X86Subtarget &ST) {
  if (!usesEvex(ST))
    return {};
  MaskModel Model;
  const SmallVector<unsigned> FormLatencies = formLatencies(ST);
  Model.CanMask = [&ST, FormLatencies](const Node &N, unsigned ElementBytes) {
    if (leavesVectors(N.Opcode))
      return false;
    unsigned Opcode = 0;
    if (N.Opcode != Op::Shuffle)
      Opcode = opcodeFor(N, ST);
    else if (const ShuffleChoice *C = pickShuffle(N, FormLatencies))
      Opcode = shuffleForms()[C->Form].Opcode;
    return Opcode && hasMaskedForm(Opcode, ElementBytes, ST);
  };
  Model.Latency = [Latencies = std::array{latencyFor(maskCompare(128), ST),
                                          latencyFor(maskCompare(256), ST),
                                          latencyFor(maskCompare(512), ST)}](
                      unsigned Width) {
    return Latencies[Width == 512 ? 2 : Width == 256];
  };
  Model.NeedsPositions = [FormLatencies](const Node &N) {
    return !isLowHalf(N) && !pickShuffle(N, FormLatencies);
  };
  return Model;
}

std::vector<ShuffleInstruction> shuffleInstructions(const MachineFunction &MF) {
  const X86Subtarget &ST = MF.getSubtarget<X86Subtarget>();
  const SmallVector<unsigned> FormLatencies = formLatencies(ST);
  std::vector<ShuffleInstruction> Result;
  for (const Node &N : allShuffles())
    if (const ShuffleChoice *C = pickShuffle(N, FormLatencies);
        C && !isLowHalf(N))
      Result.push_back({N, FormLatencies[C->Form]});
  for (uint16_t Width : {128, 256, 512})
    for (const Node &N :
         {Node{Op::ShuffleBytes, Width, 0, 0},
          Node{Op::PermuteElements, Width, 0, 0, /*ElementBytes=*/4}})
      if (canEmit(N, MF))
        Result.push_back({N, latencyFor(opcodeFor(N, ST), ST)});
  return Result;
}

std::vector<Node> elementInstructions(const MachineFunction &MF) {
  std::vector<Node> Result;
  auto Add = [&](const Node &N) {
    if (canEmit(N, MF))
      Result.push_back(N);
  };
  for (uint16_t Width : {128, 256, 512}) {
    for (Op O : {Op::And, Op::Or, Op::Xor, Op::AndN})
      Add({O, Width, 0, 0});
    for (const ElementForm &Form : elementForms())
      // Shifts have an amount, and every target has them, except for rotates.
      if (!isShift(Form.Opcode) || Form.Opcode == Op::RotateLeft)
        Add({Form.Opcode, Width, 0, 0, Form.ElementBytes});
    for (uint8_t Bytes : {1, 4, 8})
      Add({Op::Blend, Width, 0, 0, Bytes});
    for (uint8_t Bytes : {1, 2, 4, 8})
      Add({Op::CompareGreaterUnsigned, Width, 0, 0, Bytes});
  }
  return Result;
}

} // namespace superopt
