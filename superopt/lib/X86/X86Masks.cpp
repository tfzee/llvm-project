// Mask registers of AVX-512.
//
// In the model, a mask is a vector with elements that are all ones or zero. So
// it needs no operations of its own, and everything that is known about
// comparisons, logic and blends holds for masks, too. Which register a value is
// in only matters here, where code is read and written.

#include "X86Masks.h"
#include "MCTargetDesc/X86MCTargetDesc.h"
#include "X86InstrInfo.h"
#include "X86Subtarget.h"
#include "superopt/X86Evex.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/Twine.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"

using namespace llvm;

namespace superopt {

unsigned opcodeByName(const Twine &Name, const X86InstrInfo &TII) {
  static const StringMap<unsigned> Opcodes = [&] {
    StringMap<unsigned> Result;
    for (unsigned Opcode = 0; Opcode != X86::INSTRUCTION_LIST_END; ++Opcode)
      Result[TII.getName(Opcode)] = Opcode;
    return Result;
  }();
  return Opcodes.lookup(Name.str());
}

static unsigned bitsOfClass(unsigned RegClass) {
  switch (RegClass) {
  case X86::VK2RegClassID:
  case X86::VK2WMRegClassID:
    return 2;
  case X86::VK4RegClassID:
  case X86::VK4WMRegClassID:
    return 4;
  case X86::VK8RegClassID:
  case X86::VK8WMRegClassID:
    return 8;
  case X86::VK16RegClassID:
  case X86::VK16WMRegClassID:
    return 16;
  case X86::VK32RegClassID:
  case X86::VK32WMRegClassID:
    return 32;
  case X86::VK64RegClassID:
  case X86::VK64WMRegClassID:
    return 64;
  default: // also those of 1 bit, which belong to scalar instructions
    return 0;
  }
}

unsigned maskBits(Register Reg, const MachineRegisterInfo &MRI) {
  const TargetRegisterClass *RC =
      Reg.isVirtual() ? MRI.getRegClassOrNull(Reg) : nullptr;
  return RC ? bitsOfClass(RC->getID()) : 0;
}

/// Without K0, which instructions with a mask cannot use.
static const TargetRegisterClass *maskClass(unsigned Bits) {
  return Bits == 2    ? &X86::VK2WMRegClass
         : Bits == 4  ? &X86::VK4WMRegClass
         : Bits == 8  ? &X86::VK8WMRegClass
         : Bits == 16 ? &X86::VK16WMRegClass
         : Bits == 32 ? &X86::VK32WMRegClass
                      : &X86::VK64WMRegClass;
}

static char elementName(unsigned Bytes) { return " BW D   Q"[Bytes]; }
static StringRef widthName(unsigned Width) {
  return Width == 128 ? "Z128" : Width == 256 ? "Z256" : "Z";
}

const MaskedForm *findMaskedForm(unsigned Opcode, const X86InstrInfo &TII) {
  static const DenseMap<unsigned, MaskedForm> Forms = [&] {
    DenseMap<unsigned, MaskedForm> Result;
    for (unsigned Opcode = 0; Opcode != X86::INSTRUCTION_LIST_END; ++Opcode) {
      StringRef Name = TII.getName(Opcode);
      const MCInstrDesc &Desc = TII.get(Opcode);
      if (!(Desc.TSFlags & X86II::EVEX_K) || Desc.getNumDefs() != 1 ||
          Desc.mayLoad() || Desc.mayStore() ||
          (!Name.ends_with("k") && !Name.ends_with("kz")))
        continue;
      const bool IsZeroing = Name.consume_back("kz");
      Name.consume_back("k");
      const unsigned Base = opcodeByName(Name, TII);
      if (!Base)
        continue;
      const int Dst = Desc.operands()[0].RegClass;
      const unsigned Width = Dst == X86::VR128XRegClassID   ? 128
                             : Dst == X86::VR256XRegClassID ? 256
                             : Dst == X86::VR512RegClassID  ? 512
                                                            : 0;
      const auto *Mask = find_if(Desc.operands(), [](const MCOperandInfo &O) {
        return O.OperandType == MCOI::OPERAND_REGISTER &&
               bitsOfClass(O.RegClass);
      });
      if (!Width || Mask == Desc.operands().end())
        continue;
      const unsigned Number = Mask - Desc.operands().begin();
      // VPMOVQB and others make elements smaller, and the rest of the result
      // has no bits in the mask.
      if (Name.starts_with("VPMOV") && !Name.starts_with("VPMOVSX") &&
          !Name.starts_with("VPMOVZX")) {
        const char To = Name.split('Z').first.back();
        const unsigned Bytes = To == 'B' ? 1 : To == 'W' ? 2 : 4;
        if (bitsOfClass(Mask->RegClass) * Bytes * 8 != Width)
          continue;
      }
      const unsigned Added =
          Desc.getNumOperands() - TII.get(Base).getNumOperands();
      // Others can have operands that are not as expected here.
      if (Number > 2 || Added != (Number == 2 ? Added : 1) || Added == 0 ||
          Added > 2)
        continue;
      const bool IsBlend = Name.starts_with("VPBLENDM");
      Result[Opcode] = {Base,
                        Number,
                        Width / 8 / bitsOfClass(Mask->RegClass),
                        Number == 2 && !IsZeroing ? 1u : 0u,
                        Added == 2,
                        Name.starts_with("VMOVDQ") ||
                            Name.starts_with("VMOVAP") ||
                            Name.starts_with("VMOVUP"),
                        IsBlend,
                        IsZeroing};
    }
    return Result;
  }();
  auto It = Forms.find(Opcode);
  return It == Forms.end() ? nullptr : &It->second;
}

/// The masked move of elements of this size.
static unsigned maskedMove(unsigned ElementBytes, unsigned Width,
                           bool IsZeroing, const X86InstrInfo &TII) {
  const StringRef Name = ElementBytes == 1   ? "VMOVDQU8"
                         : ElementBytes == 2 ? "VMOVDQU16"
                         : ElementBytes == 4 ? "VMOVDQA32"
                                             : "VMOVDQA64";
  return opcodeByName(Name + widthName(Width) + (IsZeroing ? "rrkz" : "rrk"),
                      TII);
}

const MaskedLoad *findMaskedLoad(unsigned Opcode, const X86InstrInfo &TII) {
  static const DenseMap<unsigned, MaskedLoad> Loads = [&] {
    DenseMap<unsigned, MaskedLoad> Result;
    for (unsigned Opcode = 0; Opcode != X86::INSTRUCTION_LIST_END; ++Opcode) {
      StringRef Name = TII.getName(Opcode);
      const bool IsMove =
          Name.starts_with("VMOVDQ") || Name.starts_with("VMOVAP") ||
          Name.starts_with("VMOVUP") || Name.starts_with("VPBROADCAST") ||
          Name.starts_with("VBROADCAST");
      if (!IsMove || !(Name.ends_with("rmk") || Name.ends_with("rmkz")))
        continue;
      const bool IsZeroing = Name.consume_back("kz");
      if (!IsZeroing)
        Name.consume_back("k");
      const MCInstrDesc &Desc = TII.get(Opcode);
      const int Dst = Desc.operands()[0].RegClass;
      const unsigned Width = Dst == X86::VR128XRegClassID   ? 128
                             : Dst == X86::VR256XRegClassID ? 256
                             : Dst == X86::VR512RegClassID  ? 512
                                                            : 0;
      const unsigned Mask = IsZeroing ? 1 : 2;
      const unsigned Bits = bitsOfClass(Desc.operands()[Mask].RegClass);
      const unsigned Base = opcodeByName(Name, TII);
      if (!Width || !Bits || !Base)
        continue;
      Result[Opcode] = {Base,
                        maskedMove(Width / 8 / Bits, Width, IsZeroing, TII),
                        Mask + 1, Width};
    }
    return Result;
  }();
  auto It = Loads.find(Opcode);
  return It == Loads.end() ? nullptr : &It->second;
}

const MaskOperation *findMaskOperation(unsigned Opcode,
                                       const X86InstrInfo &TII) {
  static const DenseMap<unsigned, MaskOperation> Operations = [&] {
    DenseMap<unsigned, MaskOperation> Result;
    auto Add = [&](const Twine &Name, const MaskOperation &O) {
      if (const unsigned Opcode = opcodeByName(Name, TII))
        Result[Opcode] = O;
    };
    using K = MaskOperation;
    for (unsigned Bytes : {1, 2, 4, 8}) {
      const char E = elementName(Bytes);
      for (unsigned Width : {128, 256, 512}) {
        const StringRef Z = widthName(Width);
        for (bool IsMasked : {false, true}) {
          auto Make = [&](K::Kind What, bool IsUnsigned = false) {
            return K{What, IsUnsigned, IsMasked, uint8_t(Bytes),
                     uint16_t(Width)};
          };
          const StringRef End = IsMasked ? "k" : "";
          Add("VPCMP" + Twine(E) + Z + "rri" + End, Make(K::Compare));
          Add("VPCMPU" + Twine(E) + Z + "rri" + End, Make(K::Compare, true));
          Add("VPCMPEQ" + Twine(E) + Z + "rr" + End, Make(K::Equal));
          Add("VPCMPGT" + Twine(E) + Z + "rr" + End, Make(K::Greater));
          Add("VPTESTM" + Twine(E) + Z + "rr" + End, Make(K::TestNotZero));
          Add("VPTESTNM" + Twine(E) + Z + "rr" + End, Make(K::TestZero));
        }
        Add("VPMOV" + Twine(E) + "2M" + Z + "kr",
            {K::FromVector, false, false, uint8_t(Bytes), uint16_t(Width)});
      }
      auto AddLogic = [&](StringRef Name, K::Kind What, Op O = Op::And) {
        Add(Name + Twine(E) + "kk", {What, false, false, 0, 0, O});
      };
      AddLogic("KAND", K::Logic, Op::And);
      AddLogic("KANDN", K::Logic, Op::AndN);
      AddLogic("KOR", K::Logic, Op::Or);
      AddLogic("KXOR", K::Logic, Op::Xor);
      AddLogic("KXNOR", K::NotXor);
      AddLogic("KNOT", K::Not);
    }
    for (StringRef Name : {"KUNPCKBWkk", "KUNPCKWDkk", "KUNPCKDQkk"})
      Add(Name, {K::Unpack});
    return Result;
  }();
  auto It = Operations.find(Opcode);
  return It == Operations.end() ? nullptr : &It->second;
}

unsigned maskToVector(unsigned Opcode, const X86InstrInfo &TII) {
  static const DenseMap<unsigned, unsigned> Forms = [&] {
    DenseMap<unsigned, unsigned> Result;
    for (unsigned Bytes : {1, 2, 4, 8})
      for (unsigned Width : {128, 256, 512})
        Result[opcodeByName("VPMOVM2" + Twine(elementName(Bytes)) +
                                widthName(Width) + "rk",
                            TII)] = Bytes;
    return Result;
  }();
  return Forms.lookup(Opcode);
}

NodeId resizeMask(Dag &D, const X86Block::MaskValue &Value,
                  unsigned ElementBytes, unsigned Width) {
  ByteMask Mask = {};
  for (unsigned Byte = 0; Byte != Width / 8; ++Byte)
    Mask[Byte] = Byte / ElementBytes * Value.ElementBytes +
                 std::min(Byte % ElementBytes, Value.ElementBytes - 1);
  return D.shuffle(Width, Mask, Value.Value, Value.Value);
}

MaskWriter::MaskWriter(MachineBasicBlock &MBB, const Dag &D,
                       function_ref<Register(NodeId)> RegOf)
    : MBB(MBB), D(D), RegOf(RegOf), MRI(MBB.getParent()->getRegInfo()),
      TII(*MBB.getParent()->getSubtarget<X86Subtarget>().getInstrInfo()) {}

Register MaskWriter::copy(MachineInstr &Pos, Register Mask, unsigned Bits) {
  const Register Reg = MRI.createVirtualRegister(maskClass(Bits));
  MRI.clearKillFlags(Mask);
  BuildMI(MBB, Pos, Pos.getDebugLoc(), TII.get(TargetOpcode::COPY), Reg)
      .addReg(Mask);
  return Reg;
}

/// With \p Where, only where that is set.
Register MaskWriter::compare(MachineInstr &Pos, const Node &N, bool IsInverted,
                             Register Where) {
  const unsigned Bits = N.Width / 8 / N.ElementBytes;
  const Register Reg = MRI.createVirtualRegister(maskClass(Bits));
  const char E = elementName(N.ElementBytes);
  const StringRef Z = widthName(N.Width), End = Where ? "k" : "";
  auto Build = [&](const Twine &Name, NodeId L, NodeId R) {
    auto MI = BuildMI(MBB, Pos, Pos.getDebugLoc(),
                      TII.get(opcodeByName(Name + End, TII)), Reg);
    if (Where)
      MI.addReg(Where);
    for (NodeId Operand : {L, R}) {
      MRI.clearKillFlags(RegOf(Operand));
      MI.addReg(RegOf(Operand));
    }
    return MI;
  };
  // A comparison with zero needs no register for it, and includes an AND.
  if (const auto Tested =
          testedForZero(N, [&](NodeId Id) -> const Node & { return D[Id]; })) {
    Build((IsInverted ? "VPTESTM" : "VPTESTNM") + Twine(E) + Z + "rr",
          Tested->first, Tested->second);
    return Reg;
  }
  if (N.Opcode == Op::CompareEqual) {
    if (IsInverted)
      Build("VPCMP" + Twine(E) + Z + "rri", N.Lhs, N.Rhs).addImm(4);
    else
      Build("VPCMPEQ" + Twine(E) + Z + "rr", N.Lhs, N.Rhs);
    return Reg;
  }
  const bool IsUnsigned = N.Opcode == Op::CompareGreaterUnsigned;
  if (!IsInverted && !IsUnsigned)
    Build("VPCMPGT" + Twine(E) + Z + "rr", N.Lhs, N.Rhs);
  else // not less or equal, or its opposite
    Build((IsUnsigned ? "VPCMPU" : "VPCMP") + Twine(E) + Z + "rri", N.Lhs,
          N.Rhs)
        .addImm(IsInverted ? 2 : 6);
  return Reg;
}

Register MaskWriter::get(const Selection::Mask &M) const {
  const Register Reg = Masks.lookup({M.Value, M.ElementBytes, M.IsInverted});
  assert(Reg && "not written yet");
  return Reg;
}

void MaskWriter::write(MachineInstr &Pos, const Selection::MaskStep &Step) {
  const Selection::Mask &M = Step.Result;
  const Node &N = D[M.Value];
  const unsigned Bits = N.Width / 8 / M.ElementBytes;
  // Logic has no forms for less than 8 bits.
  const unsigned Size = std::max(Bits, 8u);
  auto Combine = [&](const Twine &Name, ArrayRef<Register> Operands) {
    const Register Reg = MRI.createVirtualRegister(maskClass(Size));
    auto MI = BuildMI(MBB, Pos, Pos.getDebugLoc(),
                      TII.get(opcodeByName(Name, TII)), Reg);
    for (Register Operand : Operands)
      MI.addReg(Operand);
    return Reg;
  };
  auto Logic = [&](StringRef Name, ArrayRef<Selection::Mask> Operands) {
    SmallVector<Register, 2> Regs;
    for (const Selection::Mask &O : Operands)
      Regs.push_back(Size == Bits ? get(O) : copy(Pos, get(O), Size));
    const char E = " BW D   Q"[Size / 8];
    const Register Result = Combine(Name + Twine(E) + "kk", Regs);
    return Size == Bits ? Result : copy(Pos, Result, Bits);
  };
  Register Result;
  switch (Step.Form) {
  case Selection::MaskForm::Compare:
    Result = compare(Pos, D[Step.Rhs.Value], M.IsInverted,
                     Step.Lhs.ElementBytes ? get(Step.Lhs) : Register());
    break;
  case Selection::MaskForm::Logic:
    Result = Logic(N.Opcode == Op::And   ? "KAND"
                   : N.Opcode == Op::Or  ? "KOR"
                   : N.Opcode == Op::Xor ? "KXOR"
                                         : "KANDN",
                   {Step.Lhs, Step.Rhs});
    break;
  case Selection::MaskForm::Not:
    Result = Logic("KNOT", Step.Lhs);
    break;
  case Selection::MaskForm::Unpack: // has the upper half first
    Result = Combine(Bits == 16   ? "KUNPCKBWkk"
                     : Bits == 32 ? "KUNPCKWDkk"
                                  : "KUNPCKDQkk",
                     {get(Step.Rhs), get(Step.Lhs)});
    break;
  case Selection::MaskForm::Same:
    Result = get(Step.Lhs);
    break;
  case Selection::MaskForm::Copy:
    Result = copy(Pos, Register(N.Lhs), Bits);
    break;
  case Selection::MaskForm::Signs: {
    const Register Vector = RegOf(M.Value);
    MRI.clearKillFlags(Vector);
    Result = MRI.createVirtualRegister(maskClass(Bits));
    BuildMI(MBB, Pos, Pos.getDebugLoc(),
            TII.get(opcodeByName("VPMOV" + Twine(elementName(M.ElementBytes)) +
                                     "2M" + widthName(N.Width) + "kr",
                                 TII)),
            Result)
        .addReg(Vector);
    break;
  }
  }
  Masks[{M.Value, M.ElementBytes, M.IsInverted}] = Result;
}

void MaskWriter::expand(MachineInstr &Pos, const Selection::Mask &M,
                        unsigned Width, Register Dst) {
  BuildMI(MBB, Pos, Pos.getDebugLoc(),
          TII.get(opcodeByName("VPMOVM2" + Twine(elementName(M.ElementBytes)) +
                                   widthName(Width) + "rk",
                               TII)),
          Dst)
      .addReg(get(M));
}

void MaskWriter::select(MachineInstr &Pos, const Selection::Mask &M,
                        unsigned Width, Register IfClear, Register IfSet,
                        Register Dst) {
  auto MI =
      BuildMI(MBB, Pos, Pos.getDebugLoc(),
              TII.get(maskedMove(M.ElementBytes, Width, !IfClear, TII)), Dst);
  if (IfClear)
    MI.addReg(IfClear);
  MI.addReg(get(M)).addReg(IfSet);
}

/// The form of \p Opcode, which has no mask, for elements of this size. The
/// result only depends on the size for what the mask does.
static unsigned withMask(unsigned Opcode, unsigned ElementBytes,
                         bool ClearsOthers, const X86Subtarget &ST) {
  const X86InstrInfo &TII = *ST.getInstrInfo();
  static const DenseMap<std::tuple<unsigned, unsigned, unsigned>, unsigned>
      Forms = [&] {
        DenseMap<std::tuple<unsigned, unsigned, unsigned>, unsigned> Result;
        for (unsigned Masked = 0; Masked != X86::INSTRUCTION_LIST_END;
             ++Masked) {
          const MaskedForm *Form = findMaskedForm(Masked, TII);
          if (!Form || Form->IsMove || Form->IsBlend ||
              // These overwrite an operand, which is in front of the mask.
              (Form->Mask == 2 && !Form->IsOthersExtra))
            continue;
          // These count their immediates in other units.
          const StringRef Name = TII.getName(Form->Opcode);
          if (Name.starts_with("VALIGN") || Name.starts_with("VSHUF"))
            continue;
          const unsigned Vex = vexFor(Form->Opcode, ST);
          for (unsigned Base : {Form->Opcode, Vex})
            if (Base)
              Result.try_emplace(
                  {Base, Form->ElementBytes, unsigned(!Form->Others)}, Masked);
        }
        return Result;
      }();
  return Forms.lookup({Opcode, ElementBytes, unsigned(ClearsOthers)});
}

bool hasMaskedForm(unsigned Opcode, unsigned ElementBytes,
                   const X86Subtarget &ST) {
  return withMask(Opcode, ElementBytes, /*ClearsOthers=*/false, ST) &&
         withMask(Opcode, ElementBytes, /*ClearsOthers=*/true, ST);
}

void foldIntoMaskedMoves(MachineBasicBlock &MBB) {
  MachineFunction &MF = *MBB.getParent();
  const X86Subtarget &ST = MF.getSubtarget<X86Subtarget>();
  const X86InstrInfo &TII = *ST.getInstrInfo();
  MachineRegisterInfo &MRI = MF.getRegInfo();
  if (!usesEvex(ST))
    return;
  for (MachineInstr &Move : make_early_inc_range(MBB)) {
    const MaskedForm *Form = findMaskedForm(Move.getOpcode(), TII);
    if (!Form || !Form->IsMove)
      continue;
    const Register Value = Move.getOperand(Form->operand(1)).getReg();
    MachineInstr *Def = Value.isVirtual() ? MRI.getVRegDef(Value) : nullptr;
    if (!Def || Def->getParent() != &MBB || !MRI.hasOneNonDBGUse(Value) ||
        Def->mayLoadOrStore() || Def->getNumExplicitDefs() != 1)
      continue;
    const unsigned Opcode = withMask(Def->getOpcode(), Form->ElementBytes,
                                     /*ClearsOthers=*/!Form->Others, ST);
    if (!Opcode)
      continue;
    auto New = BuildMI(MBB, Move, Move.getDebugLoc(), TII.get(Opcode),
                       Move.getOperand(0).getReg());
    for (unsigned I = 1; I <= Form->Mask; ++I)
      New.add(Move.getOperand(I));
    for (const MachineOperand &MO : drop_begin(Def->explicit_operands())) {
      if (MO.isReg() && MO.getReg().isVirtual())
        MRI.clearKillFlags(MO.getReg());
      New.add(MO);
    }
    MRI.markUsesInDebugValueAsUndef(Value);
    Move.eraseFromParent();
    Def->eraseFromParent();
  }
}

} // namespace superopt
