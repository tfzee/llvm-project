#include "superopt/X86Evex.h"
#include "MCTargetDesc/X86BaseInfo.h"
#include "X86InstrFoldTables.h"
#include "X86InstrInfo.h"
#include "X86Masks.h"
#include "X86Subtarget.h"
#include "superopt/FinalCode.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include <memory>

using namespace llvm;

namespace superopt {

namespace {
#define GET_X86_COMPRESS_EVEX_TABLE
#include "X86GenInstrMapping.inc"
} // namespace

bool usesEvex(const X86Subtarget &ST) {
  return ST.hasVLX() && ST.hasBWI() && ST.hasDQI();
}

int64_t vexImmediate(unsigned Evex, int64_t Imm) {
  switch (Evex) {
  case X86::VALIGNDZ128rri:
  case X86::VALIGNDZ128rmi:
    return (Imm & 3) * 4;
  case X86::VALIGNQZ128rri:
  case X86::VALIGNQZ128rmi:
    return (Imm & 1) * 8;
  case X86::VSHUFF32X4Z256rmi:
  case X86::VSHUFF32X4Z256rri:
  case X86::VSHUFF64X2Z256rmi:
  case X86::VSHUFF64X2Z256rri:
  case X86::VSHUFI32X4Z256rmi:
  case X86::VSHUFI32X4Z256rri:
  case X86::VSHUFI64X2Z256rmi:
  case X86::VSHUFI64X2Z256rri:
    return 0x20 | (Imm & 2) << 3 | (Imm & 1);
  default:
    return Imm;
  }
}

/// The immediate that vexImmediate() makes into \p Imm.
static std::optional<int64_t> evexImmediate(unsigned Evex, int64_t Imm) {
  for (int64_t Result : {(Imm >> 3 & 2) | (Imm & 1), Imm})
    if (vexImmediate(Evex, Result) == Imm)
      return Result;
  return std::nullopt;
}

static bool hasEncoding(unsigned Opcode, uint64_t Encoding,
                        const X86InstrInfo &TII) {
  return (TII.get(Opcode).TSFlags & X86II::EncodingMask) == Encoding;
}

unsigned vexFor(unsigned Evex, const X86Subtarget &ST) {
  switch (Evex) {
  case X86::AVX512_128_SET0:
    return X86::V_SET0;
  case X86::AVX512_128_SETALLONES:
    return X86::V_SETALLONES;
  case X86::AVX512_256_SETALLONES:
    return X86::AVX2_SETALLONES;
  default: {
    const auto *It = lower_bound(X86CompressEVEXTable, Evex);
    if (It == std::end(X86CompressEVEXTable) || It->OldOpc != Evex ||
        !hasEncoding(It->NewOpc, X86II::VEX, *ST.getInstrInfo()) ||
        !checkPredicate(It->NewOpc, &ST) || !isCovered(It->NewOpc))
      return 0;
    return It->NewOpc;
  }
  }
}

/// The other way around.
static unsigned evexFor(unsigned Vex, const X86Subtarget &ST) {
  if (Vex == X86::V_SET0) // works without the rest, too
    return ST.hasAVX512() ? X86::AVX512_128_SET0 : 0;
  if (!usesEvex(ST))
    return 0;
  static const DenseMap<unsigned, unsigned> Forms = [&] {
    const X86InstrInfo &TII = *ST.getInstrInfo();
    DenseMap<unsigned, unsigned> Forms = {
        {X86::V_SETALLONES, X86::AVX512_128_SETALLONES},
        {X86::AVX2_SETALLONES, X86::AVX512_256_SETALLONES}};
    for (const X86TableEntry &Entry : X86CompressEVEXTable) {
      if (!hasEncoding(Entry.NewOpc, X86II::VEX, TII) ||
          !isCovered(Entry.NewOpc) ||
          // VPALIGNR has a form of its own.
          vexImmediate(Entry.OldOpc, 1) == 4 ||
          vexImmediate(Entry.OldOpc, 1) == 8)
        continue;
      // Without a mask, the size of the elements does not matter. Prefer the
      // one that instruction selection uses, with 8 bytes.
      // But not for halves of a register: those have no patterns, so LLVM does
      // not know that they access memory, and fails when it spills the result.
      const bool IsLarge = TII.get(Entry.OldOpc).TSFlags & X86II::REX_W &&
                           !TII.getName(Entry.OldOpc).contains("64X2");
      auto [It, Inserted] = Forms.try_emplace(Entry.NewOpc, Entry.OldOpc);
      if (!Inserted && IsLarge)
        It->second = Entry.OldOpc;
    }
    return Forms;
  }();
  return Forms.lookup(Vex);
}

unsigned zmmFor(unsigned Opcode, const X86Subtarget &ST) {
  const X86InstrInfo &TII = *ST.getInstrInfo();
  const unsigned Evex = evexFor(Opcode, ST);
  const auto [Start, End] = TII.getName(Evex ? Evex : Opcode).split("Z256");
  return End.empty() ? 0 : opcodeByName(Start + Twine('Z') + End, TII);
}

unsigned ymmFor(unsigned Opcode, const X86Subtarget &ST) {
  static const DenseMap<unsigned, unsigned> Forms = [&] {
    const X86InstrInfo &TII = *ST.getInstrInfo();
    DenseMap<unsigned, unsigned> Result;
    for (unsigned Evex = 0; Evex != X86::INSTRUCTION_LIST_END; ++Evex) {
      const auto [Start, End] = TII.getName(Evex).split("Z256");
      if (End.empty())
        continue;
      if (const unsigned Large = opcodeByName(Start + Twine('Z') + End, TII)) {
        const unsigned Vex = vexFor(Evex, ST);
        Result[Large] = Vex ? Vex : Evex;
      }
    }
    return Result;
  }();
  return Forms.lookup(Opcode);
}

static MachineOperand *immediate(MachineInstr &MI) {
  // Inline assembly has more operands than its description.
  const unsigned Number = MI.getDesc().getNumOperands();
  if (Number == 0 || MI.getNumExplicitOperands() != Number)
    return nullptr;
  MachineOperand &Last = MI.getOperand(Number - 1);
  return Last.isImm() && MI.getDesc().operands()[Number - 1].OperandType ==
                             MCOI::OPERAND_IMMEDIATE
             ? &Last
             : nullptr;
}

EvexForms::EvexForms(MachineFunction &MF) : MF(MF) {
  const X86Subtarget &ST = MF.getSubtarget<X86Subtarget>();
  const X86InstrInfo &TII = *ST.getInstrInfo();
  if (!ST.hasAVX512())
    return;
  for (MachineBasicBlock &MBB : MF)
    for (MachineInstr &MI : MBB) {
      const unsigned Opcode = MI.getOpcode(), New = vexFor(Opcode, ST);
      if (!New || !MI.getOperand(0).isReg() || !MI.getOperand(0).isDef() ||
          !MI.getOperand(0).getReg().isVirtual())
        continue;
      MachineOperand *Imm = immediate(MI);
      Old[MI.getOperand(0).getReg()] = {Opcode, Imm ? Imm->getImm() : 0};
      if (Imm)
        Imm->setImm(vexImmediate(Opcode, Imm->getImm()));
      MI.setDesc(TII.get(New));
    }
}

/// Makes broadcasts from memory a part of the only instruction that uses them.
static void foldBroadcasts(MachineBasicBlock &MBB, const X86InstrInfo &TII) {
  MachineRegisterInfo &MRI = MBB.getParent()->getRegInfo();
  for (MachineInstr &MI : make_early_inc_range(reverse(MBB))) {
    switch (MI.getOpcode()) {
    case X86::VPBROADCASTDZ128rm:
    case X86::VPBROADCASTDZ256rm:
    case X86::VPBROADCASTDZrm:
    case X86::VPBROADCASTQZ128rm:
    case X86::VPBROADCASTQZ256rm:
    case X86::VPBROADCASTQZrm:
    case X86::VBROADCASTSSZ128rm:
    case X86::VBROADCASTSSZ256rm:
    case X86::VBROADCASTSSZrm:
    case X86::VBROADCASTSDZ256rm:
    case X86::VBROADCASTSDZrm:
      break;
    default:
      continue;
    }
    const Register Reg = MI.getOperand(0).getReg();
    if (!Reg.isVirtual() || !MRI.hasOneNonDBGUse(Reg) ||
        MI.hasOrderedMemoryRef())
      continue;
    MachineOperand &Use = *MRI.use_nodbg_begin(Reg);
    MachineInstr &User = *Use.getParent();
    if (User.getParent() != &MBB || User.isPHI() || User.isCopyLike() ||
        User.isInsertSubreg() || Use.getSubReg() ||
        any_of(make_range(std::next(MI.getIterator()), User.getIterator()),
               [](const MachineInstr &Between) {
                 return Between.isLoadFoldBarrier();
               }))
      continue;
    MachineInstr *CopyMI = nullptr;
    if (!TII.foldMemoryOperand(User, {User.getOperandNo(&Use)}, MI, CopyMI))
      continue;
    for (const MachineOperand &MO : MI.explicit_uses())
      if (MO.isReg() && MO.getReg().isVirtual())
        MRI.clearKillFlags(MO.getReg());
    MRI.markUsesInDebugValueAsUndef(Reg);
    User.eraseFromParent();
    MI.eraseFromParent();
  }
}

void EvexForms::restore() const {
  const X86Subtarget &ST = MF.getSubtarget<X86Subtarget>();
  const TargetRegisterInfo &TRI = *ST.getRegisterInfo();
  const X86InstrInfo &TII = *ST.getInstrInfo();
  MachineRegisterInfo &MRI = MF.getRegInfo();
  if (!ST.hasAVX512())
    return;
  for (MachineBasicBlock &MBB : MF)
    for (MachineInstr &MI : MBB) {
      const unsigned Opcode = MI.getOpcode();
      if (MI.isDebugInstr() || MI.getNumExplicitOperands() == 0)
        continue;
      MachineOperand *Imm = immediate(MI);
      unsigned New = evexFor(Opcode, ST);
      std::optional<int64_t> NewImm = Imm ? Imm->getImm() : 0;
      if (New && Imm)
        NewImm = evexImmediate(New, *NewImm);
      if (const MachineOperand &Dst = MI.getOperand(0);
          Dst.isReg() && Dst.isDef())
        if (auto It = Old.find(Dst.getReg()); It != Old.end()) {
          const auto [OldOpcode, OldImm] = It->second;
          if (vexFor(OldOpcode, ST) == Opcode &&
              (!Imm || vexImmediate(OldOpcode, OldImm) == Imm->getImm())) {
            New = OldOpcode;
            NewImm = OldImm;
          }
        }
      if (New && NewImm) {
        if (Imm)
          Imm->setImm(*NewImm);
        MI.setDesc(TII.get(New));
        continue;
      }
      // There is no such form, so only the lower registers work.
      const uint64_t Encoding = MI.getDesc().TSFlags & X86II::EncodingMask;
      if (Encoding != X86II::VEX)
        continue;
      for (const auto &[I, Info] : enumerate(MI.getDesc().operands())) {
        MachineOperand &MO = MI.getOperand(I);
        if (!MO.isReg() || !MO.getReg().isVirtual())
          continue;
        const TargetRegisterClass *RC = TII.getRegClass(MI.getDesc(), I);
        if (RC != &X86::VR128RegClass && RC != &X86::VR256RegClass)
          continue;
        const TargetRegisterClass *Whole =
            MO.getSubReg()
                ? TRI.getMatchingSuperRegClass(MRI.getRegClass(MO.getReg()), RC,
                                               MO.getSubReg())
                : RC;
        assert(Whole && "has no such part");
        [[maybe_unused]] const TargetRegisterClass *Narrower =
            MRI.constrainRegClass(MO.getReg(), Whole);
        assert(Narrower && "not a vector register");
      }
    }
  for (MachineBasicBlock &MBB : MF)
    foldBroadcasts(MBB, TII);
}

void EvexForms::whileRestored(function_ref<void()> Run) const {
  if (!MF.getSubtarget<X86Subtarget>().hasAVX512()) {
    Run();
    return;
  }
  MachineRegisterInfo &MRI = MF.getRegInfo();
  SmallVector<std::unique_ptr<SavedBlock>> Blocks;
  for (MachineBasicBlock &MBB : MF)
    Blocks.push_back(std::make_unique<SavedBlock>(MBB));
  SmallVector<const TargetRegisterClass *> Classes;
  for (unsigned I = 0; I != MRI.getNumVirtRegs(); ++I)
    Classes.push_back(MRI.getRegClassOrNull(Register::index2VirtReg(I)));
  restore();
  Run();
  for (const auto &Block : Blocks)
    Block->restore();
  for (auto [I, RC] : enumerate(Classes))
    if (RC)
      MRI.setRegClass(Register::index2VirtReg(I), RC);
}

} // namespace superopt
