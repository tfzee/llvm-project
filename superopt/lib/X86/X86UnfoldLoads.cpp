// Splits operands in memory from the instructions, and joins them again.

#include "MCTargetDesc/X86MCTargetDesc.h"
#include "X86Forms.h"
#include "superopt/X86Block.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/CodeGen/MachineBasicBlock.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"

using namespace llvm;

namespace superopt {

/// Instructions that read a number of \p Bytes bytes from memory, and how to
/// do that in two steps.
struct ScalarLoad {
  unsigned Memory, Register;
  unsigned Load; // to a general purpose register
  unsigned Bytes;
  bool IsInsert; // the others have no operand in front of the number
};

static constexpr ScalarLoad ScalarLoads[] = {
    {X86::PINSRBrmi, X86::PINSRBrri, X86::MOVZX32rm8, 1, true},
    {X86::VPINSRBrmi, X86::VPINSRBrri, X86::MOVZX32rm8, 1, true},
    {X86::PINSRWrmi, X86::PINSRWrri, X86::MOVZX32rm16, 2, true},
    {X86::VPINSRWrmi, X86::VPINSRWrri, X86::MOVZX32rm16, 2, true},
    {X86::PINSRDrmi, X86::PINSRDrri, X86::MOV32rm, 4, true},
    {X86::VPINSRDrmi, X86::VPINSRDrri, X86::MOV32rm, 4, true},
    {X86::PINSRQrmi, X86::PINSRQrri, X86::MOV64rm, 8, true},
    {X86::VPINSRQrmi, X86::VPINSRQrri, X86::MOV64rm, 8, true},
    {X86::MOVDI2PDIrm, X86::MOVDI2PDIrr, X86::MOV32rm, 4, false},
    {X86::VMOVDI2PDIrm, X86::VMOVDI2PDIrr, X86::MOV32rm, 4, false},
    {X86::MOVQI2PQIrm, X86::MOV64toPQIrr, X86::MOV64rm, 8, false},
    {X86::VMOVQI2PQIrm, X86::VMOV64toPQIrr, X86::MOV64rm, 8, false},
};

/// Splits an instruction that extends a part of a register from memory. Returns
/// nothing if \p MI is no such instruction.
static std::optional<UnfoldedLoad> unfoldExtendLoad(MachineInstr &MI) {
  MachineBasicBlock &MBB = *MI.getParent();
  MachineFunction &MF = *MBB.getParent();
  const X86Subtarget &ST = MF.getSubtarget<X86Subtarget>();
  const ExtendLoad *Form = findExtendLoad(MI.getOpcode());
  // Whole registers are in the tables of LLVM.
  if (!Form || Form->Bytes >= 16 || MI.hasOrderedMemoryRef() ||
      !MI.hasOneMemOperand())
    return std::nullopt;
  const unsigned Move =
      Form->Bytes == 8 ? (ST.hasAVX() ? X86::VMOVQI2PQIrm : X86::MOVQI2PQIrm)
                       : (ST.hasAVX() ? X86::VMOVDI2PDIrm : X86::MOVDI2PDIrm);
  const X86InstrInfo &TII = *ST.getInstrInfo();
  const Register Reg = MF.getRegInfo().createVirtualRegister(classFor(128, ST));
  auto Load = BuildMI(MBB, MI, MI.getDebugLoc(), TII.get(Move), Reg);
  for (unsigned I = 1; I <= X86::AddrNumOperands; ++I)
    Load.add(MI.getOperand(I));
  Load.cloneMemRefs(MI);
  MachineInstr *User =
      BuildMI(MBB, MI, MI.getDebugLoc(), TII.get(Form->Register),
              MI.getOperand(0).getReg())
          .addReg(Reg);
  MI.removeFromParent();
  return UnfoldedLoad{&MI, Load, User, Form->Bytes};
}

/// Splits an instruction that inserts a number from memory. Returns nothing if
/// \p MI is no such instruction.
static std::optional<UnfoldedLoad> unfoldInsertLoad(MachineInstr &MI) {
  const auto *Form = find_if(ScalarLoads, [&](const ScalarLoad &F) {
    return F.IsInsert && F.Memory == MI.getOpcode();
  });
  if (Form == std::end(ScalarLoads) || MI.hasOrderedMemoryRef() ||
      !MI.hasOneMemOperand())
    return std::nullopt;
  MachineBasicBlock &MBB = *MI.getParent();
  MachineFunction &MF = *MBB.getParent();
  const X86InstrInfo &TII = *MF.getSubtarget<X86Subtarget>().getInstrInfo();
  const Register Number = MF.getRegInfo().createVirtualRegister(
      Form->Bytes == 8 ? &X86::GR64RegClass : &X86::GR32RegClass);
  constexpr unsigned Address = 2;
  auto Load = BuildMI(MBB, MI, MI.getDebugLoc(), TII.get(Form->Load), Number);
  for (unsigned I = 0; I != X86::AddrNumOperands; ++I)
    Load.add(MI.getOperand(Address + I));
  Load.cloneMemRefs(MI);
  MachineInstr *User =
      BuildMI(MBB, MI, MI.getDebugLoc(), TII.get(Form->Register),
              MI.getOperand(0).getReg())
          .add(MI.getOperand(1))
          .addReg(Number)
          .add(MI.getOperand(Address + X86::AddrNumOperands));
  MI.removeFromParent();
  return UnfoldedLoad{&MI, Load, User, Form->Bytes};
}

/// Splits an AVX-512 instruction that repeats a number from memory. Returns
/// nothing if \p MI is no such instruction or the model does not cover it.
static std::optional<UnfoldedLoad> unfoldBroadcast(MachineInstr &MI) {
  const X86FoldTableEntry *Entry = lookupUnfoldTable(MI.getOpcode());
  MachineBasicBlock &MBB = *MI.getParent();
  MachineFunction &MF = *MBB.getParent();
  const X86Subtarget &ST = MF.getSubtarget<X86Subtarget>();
  const X86InstrInfo &TII = *ST.getInstrInfo();
  if (!Entry || !(Entry->Flags & TB_FOLDED_LOAD) ||
      !(Entry->Flags & TB_BCAST_MASK) || MI.hasOrderedMemoryRef() ||
      !MI.hasOneMemOperand())
    return std::nullopt;
  if (!isSupported(Entry->DstOp, ST))
    return std::nullopt;
  const TargetRegisterClass *RC =
      TII.getRegClass(TII.get(Entry->DstOp), Entry->Flags & TB_INDEX_MASK);
  SmallVector<MachineInstr *, 2> New;
  if (!TII.unfoldMemoryOperand(MF, MI,
                               MF.getRegInfo().createVirtualRegister(RC),
                               /*UnfoldLoad=*/true, /*UnfoldStore=*/false, New))
    return std::nullopt;
  for (MachineInstr *Part : New) {
    MBB.insert(MI, Part);
    if (const unsigned Opcode = vexFor(Part->getOpcode(), ST))
      Part->setDesc(TII.get(Opcode));
  }
  MI.removeFromParent();
  const bool IsConstant = loadedConstant(*New[0], MF.getRegInfo()).has_value();
  return UnfoldedLoad{&MI, New[0], New[1], 0, IsConstant};
}

SmallVector<UnfoldedLoad> unfoldLoads(MachineBasicBlock &MBB) {
  MachineFunction &MF = *MBB.getParent();
  MachineRegisterInfo &MRI = MF.getRegInfo();
  const X86Subtarget &ST = MF.getSubtarget<X86Subtarget>();
  const X86InstrInfo &TII = *ST.getInstrInfo();
  SmallVector<UnfoldedLoad> Loads;
  for (MachineInstr &MI : make_early_inc_range(MBB)) {
    std::optional<UnfoldedLoad> L = unfoldExtendLoad(MI);
    if (!L)
      L = unfoldInsertLoad(MI);
    if (!L)
      L = unfoldBroadcast(MI);
    if (L) {
      Loads.push_back(*L);
      continue;
    }
    const X86FoldTableEntry *Entry = lookupUnfoldTable(MI.getOpcode());
    if (!Entry || !(Entry->Flags & TB_FOLDED_LOAD) ||
        Entry->Flags & (TB_FOLDED_STORE | TB_BCAST_MASK) ||
        !isSupported(Entry->DstOp, ST) || MI.hasOrderedMemoryRef() ||
        !MI.hasOneMemOperand())
      continue;
    // Elements that are not loaded may not even be in memory.
    if (const MaskedForm *Form = findMaskedForm(Entry->DstOp, TII);
        Form && Form->IsMove)
      continue;
    // The importer handles constants itself.
    if (Operation(MI).constant())
      continue;
    const TargetRegisterClass *RC =
        TII.getRegClass(TII.get(Entry->DstOp), Entry->Flags & TB_INDEX_MASK);
    const LocationSize Size = (*MI.memoperands_begin())->getSize();
    const unsigned Bytes = X86::VR128XRegClass.hasSubClassEq(RC)   ? 16
                           : X86::VR256XRegClass.hasSubClassEq(RC) ? 32
                           : X86::VR512RegClass.hasSubClassEq(RC)  ? 64
                                                                   : 0;
    if (!Bytes || !Size.hasValue() || Size.getValue() != Bytes)
      continue;
    SmallVector<MachineInstr *, 2> New;
    if (!TII.unfoldMemoryOperand(MF, MI, MRI.createVirtualRegister(RC),
                                 /*UnfoldLoad=*/true, /*UnfoldStore=*/false,
                                 New))
      continue;
    for (MachineInstr *Part : New)
      MBB.insert(MI, Part);
    MI.removeFromParent();
    Loads.push_back({&MI, New[0], New[1]});
  }
  return Loads;
}

void restoreLoads(MachineBasicBlock &MBB, ArrayRef<UnfoldedLoad> Loads) {
  for (const UnfoldedLoad &L : Loads) {
    MBB.insert(L.User, L.Original);
    L.User->eraseFromParent();
    L.Load->eraseFromParent();
  }
}

/// The same as foldIntoUser(), for a load to a general purpose register.
static MachineInstr *foldIntoInsert(const UnfoldedLoad &L,
                                    const X86InstrInfo &TII,
                                    MachineRegisterInfo &MRI,
                                    MachineInstr *&User) {
  const Register Reg = L.Load->getOperand(0).getReg();
  if (!MRI.hasOneNonDBGUse(Reg))
    return nullptr;
  MachineOperand &Use = *MRI.use_nodbg_begin(Reg);
  User = Use.getParent();
  const auto *Form = find_if(ScalarLoads, [&](const ScalarLoad &F) {
    return F.Register == User->getOpcode() && F.Load == L.Load->getOpcode() &&
           F.Bytes == L.Bytes;
  });
  if (Form == std::end(ScalarLoads) || Use.getSubReg())
    return nullptr;
  auto New = BuildMI(*User->getParent(), User, User->getDebugLoc(),
                     TII.get(Form->Memory), User->getOperand(0).getReg());
  if (Form->IsInsert)
    New.add(User->getOperand(1));
  for (unsigned I = 1; I <= X86::AddrNumOperands; ++I)
    New.add(L.Load->getOperand(I));
  if (Form->IsInsert)
    New.add(User->getOperand(3));
  New.cloneMemRefs(*L.Load);
  return New;
}

/// The same for a load that does not fill the register.
static MachineInstr *foldIntoExtend(const UnfoldedLoad &L,
                                    const X86InstrInfo &TII,
                                    MachineRegisterInfo &MRI,
                                    MachineInstr *&User) {
  const Register Reg = L.Load->getOperand(0).getReg();
  if (!MRI.hasOneNonDBGUse(Reg))
    return nullptr;
  User = &*MRI.use_instr_nodbg_begin(Reg);
  const auto *Form = find_if(extendLoads(), [&](const ExtendLoad &F) {
    return F.Register == User->getOpcode() && F.Bytes == L.Bytes;
  });
  if (Form == extendLoads().end())
    return nullptr;
  auto New = BuildMI(*User->getParent(), User, User->getDebugLoc(),
                     TII.get(Form->Memory), User->getOperand(0).getReg());
  for (unsigned I = 1; I <= X86::AddrNumOperands; ++I)
    New.add(L.Load->getOperand(I));
  New.cloneMemRefs(*L.Load);
  return New;
}

MachineInstr *foldIntoUser(MachineInstr &Load, const X86InstrInfo &TII,
                           MachineRegisterInfo &MRI, MachineInstr *&User) {
  const Register Reg = Load.getOperand(0).getReg();
  // EvexForms folds those that repeat a number.
  const std::optional<LoadForm> Form =
      loadForm(Load.getOpcode(), Load.getMF()->getSubtarget<X86Subtarget>());
  if (!Load.canFoldAsLoad() || !MRI.hasOneNonDBGUse(Reg) ||
      (Form && Form->Repeats &&
       Form->Bytes * 8 != vectorWidth(Load.getOperand(0), MRI)))
    return nullptr;
  MachineOperand &Use = *MRI.use_nodbg_begin(Reg);
  User = Use.getParent();
  if (User->isCopyLike() || User->isInsertSubreg() || User->isPHI())
    return nullptr;
  MachineInstr *CopyMI = nullptr;
  return TII.foldMemoryOperand(*User, {User->getOperandNo(&Use)}, Load, CopyMI);
}

void foldLoads(MachineBasicBlock &MBB, ArrayRef<UnfoldedLoad> Loads) {
  MachineFunction &MF = *MBB.getParent();
  MachineRegisterInfo &MRI = MF.getRegInfo();
  const X86InstrInfo &TII = *MF.getSubtarget<X86Subtarget>().getInstrInfo();
  for (const UnfoldedLoad &L : Loads) {
    MF.deleteMachineInstr(L.Original);
    if (L.IsConstant)
      continue;
    const Register Reg = L.Load->getOperand(0).getReg();
    if (MRI.use_nodbg_empty(Reg)) {
      MRI.markUsesInDebugValueAsUndef(Reg);
      L.Load->eraseFromParent();
      continue;
    }
    // The load happens where its user is, so it must not see later stores.
    MachineBasicBlock::iterator Pos = std::next(L.Load->getIterator());
    while (Pos != MBB.end() && !Pos->isLoadFoldBarrier() &&
           !Pos->readsVirtualRegister(Reg))
      ++Pos;
    if (Pos == MBB.end() || !Pos->readsVirtualRegister(Reg))
      continue;
    MachineInstr *User = nullptr;
    if (!(!vectorWidth(L.Load->getOperand(0), MRI)
              ? foldIntoInsert(L, TII, MRI, User)
          : L.Bytes ? foldIntoExtend(L, TII, MRI, User)
                    : foldIntoUser(*L.Load, TII, MRI, User)))
      continue;
    for (const MachineOperand &MO : L.Load->explicit_uses())
      if (MO.isReg() && MO.getReg().isVirtual())
        MRI.clearKillFlags(MO.getReg());
    MRI.markUsesInDebugValueAsUndef(Reg);
    User->eraseFromParent();
    L.Load->eraseFromParent();
  }
}

} // namespace superopt
