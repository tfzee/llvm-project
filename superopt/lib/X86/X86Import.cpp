// Reads machine code as a Dag, and says what it could not read.

#include "MCTargetDesc/X86MCTargetDesc.h"
#include "X86Forms.h"
#include "superopt/X86Block.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVectorExtras.h"
#include "llvm/CodeGen/MachineBasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/Support/Endian.h"
#include "llvm/Target/TargetMachine.h"

using namespace llvm;

namespace superopt {

/// A general purpose register that only has bytes of another one.
struct MovedBytes {
  static constexpr uint8_t Undefined = 0xff;
  Register Base;               // none if all bytes are zero
  std::array<uint8_t, 8> Mask; // a byte of Base, ZeroByte or Undefined
  SmallVector<const MachineInstr *, 8> Code = {}; // that nothing else needs
};

/// Looks through the code in \p MBB that computes \p Reg, for at most \p Depth
/// instructions in a row.
static std::optional<MovedBytes> movedBytes(Register Reg,
                                            const MachineBasicBlock &MBB,
                                            const MachineRegisterInfo &MRI,
                                            unsigned Depth = 6) {
  const unsigned Bytes = scalarWidth(Reg, MRI) / 8;
  if (!Bytes)
    return std::nullopt;
  MovedBytes Itself{Reg};
  Itself.Mask.fill(ZeroByte);
  for (unsigned Byte = 0; Byte != Bytes; ++Byte)
    Itself.Mask[Byte] = Byte;
  const MachineInstr *Def = MRI.getVRegDef(Reg);
  if (!Def || Def->getParent() != &MBB || Depth == 0 ||
      !MRI.hasOneNonDBGUse(Reg) ||
      any_of(Def->implicit_operands(), [](const MachineOperand &MO) {
        return MO.isReg() && MO.isDef() && !MO.isDead();
      }))
    return Itself;

  auto Operand = [&](unsigned Index) -> std::optional<MovedBytes> {
    const MachineOperand &MO = Def->getOperand(Index);
    if (!MO.getReg().isVirtual() || MO.getSubReg() || MO.isUndef())
      return std::nullopt;
    return movedBytes(MO.getReg(), MBB, MRI, Depth - 1);
  };
  std::optional<MovedBytes> Result;
  switch (Def->getOpcode()) {
  case TargetOpcode::COPY:
    Result = Operand(1);
    break;
  case TargetOpcode::SUBREG_TO_REG:
    if (Def->getOperand(2).getImm() == X86::sub_32bit)
      Result = Operand(1);
    break;
  case TargetOpcode::INSERT_SUBREG: {
    if (Def->getOperand(3).getImm() != X86::sub_32bit ||
        !startsUndefined(*Def, MRI))
      break;
    Result = Operand(2);
    if (!Result)
      break;
    std::fill(Result->Mask.begin() + 4, Result->Mask.end(),
              MovedBytes::Undefined);
    const Register Old = Def->getOperand(1).getReg();
    const MachineInstr *Undef = Old.isVirtual() ? MRI.getVRegDef(Old) : nullptr;
    if (Undef && Undef->isImplicitDef() && Undef->getParent() == &MBB &&
        MRI.hasOneNonDBGUse(Old))
      Result->Code.push_back(Undef);
    break;
  }
  case X86::SHL32ri:
  case X86::SHL64ri:
  case X86::SHR32ri:
  case X86::SHR64ri: {
    const unsigned Amount = Def->getOperand(2).getImm() & (Bytes * 8 - 1);
    if (Amount % 8)
      break;
    Result = Operand(1);
    if (!Result)
      break;
    const bool IsLeft =
        is_contained({X86::SHL32ri, X86::SHL64ri}, Def->getOpcode());
    const std::array<uint8_t, 8> Old = Result->Mask;
    Result->Mask.fill(ZeroByte);
    for (unsigned From = 0; From != Bytes; ++From)
      if (const unsigned To = IsLeft ? From + Amount / 8 : From - Amount / 8;
          To < Bytes)
        Result->Mask[To] = Old[From];
    break;
  }
  case X86::ADD32rr:
  case X86::ADD64rr:
  case X86::ADD32rr_DB:
  case X86::ADD64rr_DB:
  case X86::OR32rr:
  case X86::OR64rr: {
    Result = Operand(1);
    const std::optional<MovedBytes> Other = Operand(2);
    if (!Result || !Other ||
        (Result->Base && Other->Base && Result->Base != Other->Base))
      return Itself;
    for (auto [Byte, Added] : zip_equal(Result->Mask, Other->Mask)) {
      if (Added == ZeroByte)
        continue;
      if (Byte != ZeroByte)
        return Itself;
      Byte = Added;
    }
    if (!Result->Base)
      Result->Base = Other->Base;
    append_range(Result->Code, Other->Code);
    break;
  }
  default:
    break;
  }
  if (!Result)
    return Itself;
  Result->Code.push_back(Def);
  return Result;
}

std::optional<BitFacts> instructionFacts(const MachineInstr &MI,
                                         const MachineRegisterInfo &MRI) {
  if (MI.getNumOperands() == 0 || !MI.getOperand(0).isReg() ||
      !MI.getOperand(0).isDef())
    return std::nullopt;
  const MachineOperand &Dst = MI.getOperand(0);
  const unsigned Width = vectorWidth(Dst, MRI) ? vectorWidth(Dst, MRI)
                                               : scalarWidth(Dst.getReg(), MRI);
  if (!Width || Dst.getSubReg())
    return std::nullopt;
  unsigned Bits; // that can be anything; what follows is zero or a copy
  bool Repeats = false;
  switch (MI.getOpcode()) {
  case X86::MOVZX32rr8:
  case X86::MOVZX32rm8:
    Bits = 8;
    break;
  case X86::MOVZX32rr16:
  case X86::MOVZX32rm16:
    Bits = 16;
    break;
  default: {
    const std::optional<LoadForm> Form = loadForm(MI.getOpcode());
    if (!Form)
      return std::nullopt;
    Bits = Form->Bytes * 8;
    Repeats = Form->Repeats;
    break;
  }
  }
  if (Bits >= Width)
    return std::nullopt;
  BitFacts Facts;
  for (unsigned I = Bits; I != Width; ++I)
    Facts.Same[I] = Repeats ? I % Bits : unsigned(BitFacts::Zero);
  return Facts;
}

X86Block importBlock(MachineBasicBlock &MBB, Dag &D) {
  const MachineRegisterInfo &MRI = MBB.getParent()->getRegInfo();
  const TargetRegisterInfo &TRI = *MRI.getTargetRegisterInfo();
  const X86InstrInfo &TII =
      *MBB.getParent()->getSubtarget<X86Subtarget>().getInstrInfo();
  assert(MRI.isSSA() && "only SSA machine code is supported");
  X86Block Block;

  auto ValueOf = [&](Register Reg, unsigned Width) {
    if (auto It = Block.Values.find(Reg); It != Block.Values.end())
      return It->second;
    // Constants stay in their register across blocks. If parts are undefined,
    // the register may end up with something else than what we would assume.
    const MachineInstr *Def = MRI.getVRegDef(Reg);
    if (Def && Def->getParent() != &MBB) {
      std::optional<LoadedConstant> C = loadedConstant(*Def, MRI);
      if (C && !C->HasUndef) {
        NodeId Id = D.constant(C->Width, C->Value);
        // Others are as cheap to compute again.
        if (D[Id].Opcode == Op::Const) {
          Block.Available.try_emplace(Id, Reg);
          return Id;
        }
      }
    }
    // What an instruction that the model does not cover says about its result.
    if (Def && !D.facts(Reg.id()))
      if (const std::optional<BitFacts> Facts = instructionFacts(*Def, MRI))
        D.assume(Reg.id(), *Facts);
    return D.input(Reg.id(), Width);
  };
  auto Value = [&](const MachineOperand &MO, unsigned Width) {
    return ValueOf(MO.getReg(), Width);
  };
  /// An operand in a whole general purpose register.
  auto Scalar = [&](const MachineOperand &MO) -> std::optional<NodeId> {
    const unsigned Width = scalarWidth(MO.getReg(), MRI);
    if (!Width || MO.getSubReg() || MO.isUndef())
      return std::nullopt;
    const Register Whole = wholeScalar(MO.getReg(), MRI);
    const NodeId Id = ValueOf(Whole, Width);
    if (Whole != MO.getReg())
      Block.Undefined.insert(Id);
    return Id;
  };
  /// What the mask in \p MO is, if that is a whole mask register.
  auto Mask =
      [&](const MachineOperand &MO) -> std::optional<X86Block::MaskValue> {
    if (!MO.isReg() || MO.getSubReg() || MO.isUndef())
      return std::nullopt;
    const Register Reg = MO.getReg();
    if (auto It = Block.Masks.find(Reg); It != Block.Masks.end())
      return It->second;
    const unsigned Bits = maskBits(Reg, MRI);
    if (!Bits)
      return std::nullopt;
    // Any size works, but it always has to be the same one. Take the largest
    // that fits into a register of AVX2, if there is one.
    const unsigned Bytes = std::clamp(32 / Bits, 1u, 8u);
    const unsigned Width = Bits * Bytes * 8;
    if (Width > MaxBytes * 8)
      return std::nullopt;
    D.assume(Reg.id(), uniformFacts(Width, Bytes));
    const X86Block::MaskValue Value{D.input(Reg.id(), Width), Bytes};
    Block.Masks[Reg] = Value;
    return Value;
  };
  /// The same with elements of a given size.
  auto MaskFor = [&](const MachineOperand &MO, unsigned Bytes,
                     unsigned Width) -> std::optional<NodeId> {
    if (const auto Value = Mask(MO);
        Value && D[Value->Value].Width / Value->ElementBytes >= Width / Bytes)
      return resizeMask(D, *Value, Bytes, Width);
    return std::nullopt;
  };

  /// A vector that starts with the lowest \p Bytes bytes of \p MO. The rest
  /// has no meaning.
  auto NumberInVector = [&](const MachineOperand &MO,
                            unsigned Bytes) -> std::optional<NodeId> {
    // Writing the code takes a copy for the lower half of a register.
    const MachineInstr *Def = !MO.getSubReg() && MO.getReg().isVirtual()
                                  ? MRI.getVRegDef(MO.getReg())
                                  : nullptr;
    if (Bytes == 8 || !Def || !Def->isCopy() ||
        Def->getOperand(1).getSubReg() != X86::sub_32bit ||
        Def->getOperand(1).isUndef() || MO.isUndef() ||
        scalarWidth(Def->getOperand(1).getReg(), MRI) != 64) {
      const std::optional<NodeId> Number = Scalar(MO);
      return Number ? std::optional(D.scalarToVector(*Number)) : std::nullopt;
    }
    return D.scalarToVector(ValueOf(Def->getOperand(1).getReg(), 64));
  };

  // What only computes a number that the model takes apart.
  SmallVector<const MachineInstr *> ScalarCode;
  /// The vector with \p MO and zeros, if that is another number with its bytes
  /// moved. One shuffle takes the place of several scalar instructions.
  auto MovedScalar = [&](const MachineOperand &MO) -> std::optional<NodeId> {
    if (MO.getSubReg() || MO.isUndef())
      return std::nullopt;
    const std::optional<MovedBytes> Moved = movedBytes(MO.getReg(), MBB, MRI);
    if (!Moved || !Moved->Base ||
        is_contained(Moved->Mask, MovedBytes::Undefined) ||
        count_if(Moved->Code, [](const MachineInstr *MI) {
          return !MI->isCopyLike() && !MI->isInsertSubreg() &&
                 !MI->isImplicitDef();
        }) < 2)
      return std::nullopt;
    append_range(ScalarCode, Moved->Code);
    const NodeId Vector =
        D.scalarToVector(ValueOf(Moved->Base, scalarWidth(Moved->Base, MRI)));
    ByteMask Mask;
    Mask.fill(ZeroByte);
    llvm::copy(Moved->Mask, Mask.begin());
    return D.shuffle(128, Mask, Vector, Vector);
  };

  // LLVM uses 128-bit values as 256-bit operands if the instruction ignores
  // the upper half. The model uses the 128-bit values directly.
  DenseMap<Register, const MachineOperand *> Widened;
  SmallPtrSet<const MachineOperand *, 16> UsedNarrow;

  SmallVector<MachineInstr *> PartlyUndefined; // loads of constants

  /// An operand of which only the bytes in \p Mask matter, or nothing if it is
  /// not a vector register.
  auto ShuffleSource = [&](const MachineOperand &MO, const ByteMask &Mask,
                           unsigned Width,
                           bool IsRhs) -> std::optional<NodeId> {
    unsigned Needed = 0; // bytes from the start
    for (uint8_t Source : ArrayRef(Mask).take_front(Width / 8))
      if (Source != ZeroByte && (Source >= FromRhs) == IsRhs)
        Needed = std::max(Needed, Source % FromRhs + 1u);
    if (unsigned OperandWidth = vectorWidth(MO, MRI)) {
      if (const MachineOperand *Narrow = Widened.lookup(MO.getReg());
          Narrow && Needed <= vectorWidth(*Narrow, MRI) / 8) {
        UsedNarrow.insert(&MO);
        return Value(*Narrow, vectorWidth(*Narrow, MRI));
      }
      return Value(MO, OperandWidth);
    }
    if (MO.isReg() && MO.getReg().isVirtual() && !MO.isUndef() &&
        ((MO.getSubReg() == X86::sub_xmm && Needed <= 16) ||
         (MO.getSubReg() == X86::sub_ymm && Needed <= 32)))
      if (const TargetRegisterClass *RC = MRI.getRegClassOrNull(MO.getReg())) {
        if (X86::VR256XRegClass.hasSubClassEq(RC))
          return Value(MO, 256);
        if (X86::VR512RegClass.hasSubClassEq(RC))
          return Value(MO, 512);
      }
    return std::nullopt;
  };

  auto Model = [&](MachineInstr &MI) -> std::optional<NodeId> {
    if (MI.getNumOperands() == 0)
      return std::nullopt;
    unsigned Width = vectorWidth(MI.getOperand(0), MRI);
    if (const MoveMaskForm *Form = findMoveMaskForm(MI.getOpcode())) {
      const MachineOperand &Dst = MI.getOperand(0), &Src = MI.getOperand(1);
      if (!Dst.getReg().isVirtual() || Dst.getSubReg() ||
          !X86::GR32RegClass.hasSubClassEq(MRI.getRegClass(Dst.getReg())) ||
          vectorWidth(Src, MRI) != Form->Width)
        return std::nullopt;
      return D.moveMask(Form->ElementBytes, Value(Src, Form->Width));
    }
    if (const ScalarForm *Form = findScalarForm(MI.getOpcode())) {
      const MachineOperand &Dst = MI.getOperand(0), &Src = MI.getOperand(1);
      if (Form->Opcode == Op::ScalarToVector) {
        if (Width != 128)
          return std::nullopt;
        if (const std::optional<NodeId> Moved = MovedScalar(Src))
          return Moved;
        const std::optional<NodeId> Element = Scalar(Src);
        if (!Element)
          return std::nullopt;
        return D.scalarToVector(*Element);
      }
      if (Dst.getSubReg() || vectorWidth(Src, MRI) != 128 ||
          scalarWidth(Dst.getReg(), MRI) != (Form->ElementBytes == 8 ? 64 : 32))
        return std::nullopt;
      const unsigned Lane = Form->HasLane ? (MI.getOperand(2).getImm() & 0xff) %
                                                (16 / Form->ElementBytes)
                                          : 0;
      return D.extract(Form->ElementBytes, Lane, Value(Src, 128));
    }
    if (const unsigned Bytes = maskToVector(MI.getOpcode(), TII))
      return Width ? MaskFor(MI.getOperand(1), Bytes, Width) : std::nullopt;
    if (std::optional<LoadedConstant> C = loadedConstant(MI, MRI)) {
      NodeId Id = D.constant(Width, C->Value);
      if (C->HasUndef) {
        PartlyUndefined.push_back(&MI);
        Block.Undefined.insert(Id);
      } else {
        Block.Loads.try_emplace(Id, &MI);
      }
      return Id;
    }

    const Operation I(MI);
    if (const LoadedConstant *C = I.constant(); C && C->HasUndef)
      Block.Undefined.insert(D.constant(C->Width, C->Value));
    const TestForm *Test = findTestForm(I.opcode());
    if (!Width && !Test)
      return std::nullopt;
    /// Operand \p Index if it is a vector of \p OperandWidth bits.
    auto Vector = [&](unsigned Index,
                      unsigned OperandWidth) -> std::optional<NodeId> {
      if (const LoadedConstant *C = I.constant(Index)) {
        if (C->Width != OperandWidth)
          return std::nullopt;
        return D.constant(C->Width, C->Value);
      }
      if (vectorWidth(I.operand(Index), MRI) != OperandWidth)
        return std::nullopt;
      return Value(I.operand(Index), OperandWidth);
    };

    if (Test) {
      const std::optional<Op> Flag = flagAfter(MI, TRI);
      std::optional<NodeId> Lhs = Vector(0, Test->Width),
                            Rhs = Vector(1, Test->Width);
      if (!Flag || !Lhs || !Rhs)
        return std::nullopt;
      return D.test(*Flag, Test->ElementBytes, *Lhs, *Rhs);
    }
    if (I.form() && I.form()->IsMove)
      return Vector(1, Width);
    if (const ExtendForm *Form = findExtendForm(I.opcode())) {
      const unsigned Needed = Width / 8 / Form->ElementBytes * Form->FromBits;
      const std::optional<NodeId> Source = Vector(1, std::max(Needed, 128u));
      if (!Source)
        return std::nullopt;
      return D.signExtend(Width, Form->ElementBytes, Form->FromBits, *Source);
    }
    if (const unsigned Bytes = rotateRightBytes(I.opcode())) {
      const std::optional<NodeId> Source = Vector(1, Width);
      if (!Source)
        return std::nullopt;
      const unsigned Bits = Bytes * 8;
      return D.shift(Op::RotateLeft, Bytes, Bits - I.immediate(2) % Bits,
                     *Source);
    }
    if (const ScalarBroadcast *Form = findScalarBroadcast(I.instruction())) {
      const std::optional<NodeId> Number =
          NumberInVector(I.operand(1), Form->ElementBytes);
      if (!Number)
        return std::nullopt;
      ByteMask Mask = {};
      for (unsigned Byte = 0; Byte != Width / 8; ++Byte)
        Mask[Byte] = Byte % Form->ElementBytes;
      return D.shuffle(Width, Mask, *Number, *Number);
    }
    if (std::optional<Op> O = binaryOp(I.opcode())) {
      std::optional<NodeId> Lhs = Vector(1, Width), Rhs = Vector(2, Width);
      if (!Lhs || !Rhs)
        return std::nullopt;
      return D.binary(*O, *Lhs, *Rhs);
    }
    const ElementForm *Form = findElementForm(I.opcode());
    // Of a part of a register, only shuffles are supported.
    if (Form && isShift(Form->Opcode) && Width < 512 && !I.constant(1) &&
        vectorWidth(I.operand(1), MRI) != Width)
      Form = nullptr;
    if (Form) {
      std::optional<NodeId> Lhs = Vector(1, Width);
      if (Lhs && isShift(Form->Opcode))
        return D.shift(Form->Opcode, Form->ElementBytes, I.immediate(2), *Lhs);
      if (Lhs && Form->Opcode == Op::Absolute)
        return D.arithmetic(Form->Opcode, Form->ElementBytes, *Lhs, *Lhs);
      std::optional<NodeId> Rhs = Lhs ? Vector(2, Width) : std::nullopt;
      if (!Rhs)
        return std::nullopt;
      return D.arithmetic(Form->Opcode, Form->ElementBytes, *Lhs, *Rhs);
    }
    if (is_contained({X86::PSHUFBrr, X86::VPSHUFBrr, X86::VPSHUFBYrr},
                     I.opcode())) {
      std::optional<NodeId> Lhs = Vector(1, Width), Rhs = Vector(2, Width);
      if (!Lhs || !Rhs)
        return std::nullopt;
      return D.shuffleBytes(*Lhs, *Rhs);
    }
    if (const PermuteForm *Form = findPermuteForm(I.opcode())) {
      std::optional<NodeId> Positions = Vector(1, Width),
                            Elements = Vector(2, Width);
      if (!Positions || !Elements)
        return std::nullopt;
      if (Form->Opcode == Op::PermuteElements)
        return D.permuteElements(*Elements, *Positions, Form->ElementBytes);
      if (PermuteForm::hasPositionsSecond(I.opcode()))
        std::swap(Positions, Elements);
      const std::optional<NodeId> Others = Vector(3, Width);
      if (!Others)
        return std::nullopt;
      return D.permuteTwo(Form->ElementBytes, *Elements, *Positions, *Others);
    }
    if (isTernary(I.opcode())) {
      std::optional<NodeId> A = Vector(1, Width), B = Vector(2, Width),
                            C = Vector(3, Width);
      if (!A || !B || !C)
        return std::nullopt;
      return D.ternary(I.immediate(4), *A, *B, *C);
    }
    if (const BlendForm *Form = findBlendForm(I.opcode())) {
      std::optional<NodeId> IfClear = Vector(1, Width),
                            IfSet = Vector(2, Width),
                            Selector = Vector(3, Width);
      if (!IfClear || !IfSet || !Selector)
        return std::nullopt;
      return D.blend(Form->ElementBytes, *IfClear, *IfSet, *Selector);
    }
    if (std::optional<Insert> Ins = insertOp(I)) {
      std::optional<NodeId> Element;
      if (Ins->Opcode == Op::InsertVector) {
        Element = Vector(2, 128);
      } else {
        Element = Scalar(I.operand(2));
      }
      // The others may still be shuffles.
      if (Element && !Widened.contains(I.operand(1).getReg()))
        if (std::optional<NodeId> Old = Vector(1, Width))
          return D.insert(Ins->Opcode, *Old, *Element, Ins->ElementBytes,
                          Ins->Lane);
    }
    if (const ShuffleForm *Form = findShuffleForm(I.opcode())) {
      unsigned Imm = 0;
      if (Form->NumImms) {
        Imm = I.immediate(Form->NumSources + 1);
        if (Imm % Form->ImmScale)
          return std::nullopt;
        Imm /= Form->ImmScale;
        if (Imm >= Form->NumImms)
          return std::nullopt;
      }
      const ByteMask Mask = Form->mask(Imm);
      auto Source = [&](unsigned Index, bool IsRhs) -> std::optional<NodeId> {
        if (const LoadedConstant *C = I.constant(Index))
          return D.constant(C->Width, C->Value);
        return ShuffleSource(I.operand(Index), Mask, Width, IsRhs);
      };
      std::optional<NodeId> Lhs = Source(1, /*IsRhs=*/false);
      std::optional<NodeId> Rhs =
          Form->NumSources == 2 ? Source(2, /*IsRhs=*/true) : Lhs;
      if (!Lhs || !Rhs)
        return std::nullopt;
      return D.shuffle(Width, Mask, *Lhs, *Rhs);
    }
    switch (MI.getOpcode()) {
    case TargetOpcode::COPY:
      if (Width && MI.getOperand(1).getSubReg() == subregister(Width)) {
        ByteMask LowHalf = {};
        for (unsigned Byte = 0; Byte != Width / 8; ++Byte)
          LowHalf[Byte] = Byte;
        std::optional<NodeId> Whole =
            ShuffleSource(MI.getOperand(1), LowHalf, Width, /*IsRhs=*/false);
        if (!Whole)
          return std::nullopt;
        return D.shuffle(Width, LowHalf, *Whole, *Whole);
      }
      return Vector(1, Width);
    case X86::V_SET0:
      return D.constant(Op::Zero, Width);
    case X86::V_SETALLONES:
    case X86::AVX2_SETALLONES:
    case X86::AVX512_512_SETALLONES:
      return D.constant(Op::Ones, Width);
    case TargetOpcode::SUBREG_TO_REG: {
      // A larger zero: the upper part of a V_SET0 is known to be clear.
      const MachineOperand &Src = MI.getOperand(1);
      if (!Width || !vectorWidth(Src, MRI))
        return std::nullopt;
      auto It = Block.Values.find(Src.getReg());
      if (It == Block.Values.end() || D[It->second].Opcode != Op::Zero)
        return std::nullopt;
      return D.constant(Op::Zero, Width);
    }
    default:
      return std::nullopt;
    }
  };

  /// The same for an instruction that only changes some elements.
  auto ModelMasked = [&](MachineInstr &MI) -> std::optional<NodeId> {
    const Operation I(MI);
    const MaskedForm *Form = I.form();
    if (!Form)
      return Model(MI);
    const unsigned Width = vectorWidth(MI.getOperand(0), MRI);
    if (!Width)
      return std::nullopt;
    const std::optional<NodeId> Selector =
        MaskFor(MI.getOperand(Form->Mask), Form->ElementBytes, Width);
    if (!Selector)
      return std::nullopt;
    auto Vector = [&](unsigned Number) -> std::optional<NodeId> {
      if (const LoadedConstant *C = I.constant(Number))
        return D.constant(C->Width, C->Value);
      if (vectorWidth(I.operand(Number), MRI) != Width)
        return std::nullopt;
      return Value(I.operand(Number), Width);
    };
    std::optional<NodeId> Result = Form->IsBlend ? Vector(2) : Model(MI),
                          Others;
    if (!Result || D[*Result].Width != Width)
      return std::nullopt;
    if (Form->IsBlend && !Form->IsZeroing)
      Others = Vector(1);
    else if (!Form->Others)
      Others = D.constant(Op::Zero, Width);
    else if (vectorWidth(MI.getOperand(Form->Others), MRI) == Width)
      Others = Value(MI.getOperand(Form->Others), Width);
    if (!Others)
      return std::nullopt;
    return D.blend(Form->ElementBytes, *Others, *Result, *Selector);
  };
  /// The result of an instruction that computes a mask.
  auto ModelMask =
      [&](const MachineInstr &MI) -> std::optional<X86Block::MaskValue> {
    if (MI.getNumOperands() == 0 || !MI.getOperand(0).isReg() ||
        !MI.getOperand(0).isDef() || MI.getOperand(0).getSubReg() ||
        !maskBits(MI.getOperand(0).getReg(), MRI))
      return std::nullopt;
    if (MI.isCopy())
      return maskBits(MI.getOperand(1).getReg(), MRI) ? Mask(MI.getOperand(1))
                                                      : std::nullopt;
    const Operation I(MI);
    const MaskOperation *O = findMaskOperation(I.instruction(), TII);
    if (!O)
      return std::nullopt;
    using Kind = MaskOperation;
    auto Not = [&](NodeId Id) {
      return D.binary(Op::Xor, Id, D.constant(Op::Ones, D[Id].Width));
    };
    if (O->ElementBytes) { // has vectors as operands
      if (const LoadedConstant *C = I.constant(); C && C->HasUndef)
        Block.Undefined.insert(D.constant(C->Width, C->Value));
      auto Vector = [&](unsigned Number) -> std::optional<NodeId> {
        Number += O->IsMasked;
        if (const LoadedConstant *C = I.constant(Number))
          return C->Width == O->Width
                     ? std::optional(D.constant(C->Width, C->Value))
                     : std::nullopt;
        if (vectorWidth(I.operand(Number), MRI) != O->Width)
          return std::nullopt;
        return Value(I.operand(Number), O->Width);
      };
      const std::optional<NodeId> L = Vector(1);
      const std::optional<NodeId> R =
          O->What == Kind::FromVector ? L : Vector(2);
      if (!L || !R)
        return std::nullopt;
      const NodeId Zero = D.constant(Op::Zero, O->Width);
      auto Compare = [&](Op Opcode, NodeId A, NodeId B) {
        return D.arithmetic(Opcode, O->ElementBytes, A, B);
      };
      const Op Greater =
          O->IsUnsigned ? Op::CompareGreaterUnsigned : Op::CompareGreater;
      NodeId Result;
      switch (O->What) {
      case Kind::Equal:
        Result = Compare(Op::CompareEqual, *L, *R);
        break;
      case Kind::Greater:
        Result = Compare(Op::CompareGreater, *L, *R);
        break;
      case Kind::TestZero:
        Result = Compare(Op::CompareEqual, D.binary(Op::And, *L, *R), Zero);
        break;
      case Kind::TestNotZero:
        Result =
            Not(Compare(Op::CompareEqual, D.binary(Op::And, *L, *R), Zero));
        break;
      case Kind::FromVector:
        Result =
            isCompare(D[*L].Opcode) && D[*L].ElementBytes >= O->ElementBytes
                ? *L
                : Compare(Op::CompareGreater, Zero, *L);
        break;
      default: {
        const unsigned Predicate = I.operand(3 + O->IsMasked).getImm() & 7;
        switch (Predicate & 3) {
        case 0:
          Result = Compare(Op::CompareEqual, *L, *R);
          break;
        case 1:
          Result = Compare(Greater, *R, *L);
          break;
        case 2: // less or equal
          Result = Not(Compare(Greater, *L, *R));
          break;
        default:
          Result = Zero; // never
          break;
        }
        if (Predicate & 4)
          Result = Not(Result);
        break;
      }
      }
      if (O->IsMasked) {
        const std::optional<NodeId> Where =
            MaskFor(I.operand(1), O->ElementBytes, O->Width);
        if (!Where)
          return std::nullopt;
        Result = D.binary(Op::And, *Where, Result);
      }
      return X86Block::MaskValue{Result, O->ElementBytes};
    }
    const std::optional<X86Block::MaskValue> L = Mask(MI.getOperand(1));
    if (!L || O->What == Kind::Not)
      return L ? std::optional(
                     X86Block::MaskValue{Not(L->Value), L->ElementBytes})
               : std::nullopt;
    const std::optional<X86Block::MaskValue> R = Mask(MI.getOperand(2));
    if (!R)
      return std::nullopt;
    auto NumElements = [&](const X86Block::MaskValue &V) {
      return D[V.Value].Width / 8 / V.ElementBytes;
    };
    if (O->What == Kind::Unpack) { // the first operand has the upper half
      const unsigned Half = maskBits(MI.getOperand(0).getReg(), MRI) / 2;
      if (NumElements(*L) < Half || NumElements(*R) < Half ||
          Half * 2 > MaxBytes)
        return std::nullopt;
      const unsigned Bytes = std::min(
          MaxBytes / (2 * Half), std::max(L->ElementBytes, R->ElementBytes));
      ByteMask Sources = {};
      for (unsigned Byte = 0; Byte != 2 * Half * Bytes; ++Byte) {
        const unsigned Element = Byte / Bytes;
        const unsigned Size =
            Element < Half ? R->ElementBytes : L->ElementBytes;
        Sources[Byte] = (Element < Half ? 0 : unsigned(FromRhs)) +
                        Element % Half * Size +
                        std::min(Byte % Bytes, Size - 1);
      }
      return X86Block::MaskValue{
          D.shuffle(2 * Half * Bytes * 8, Sources, R->Value, L->Value), Bytes};
    }
    const X86Block::MaskValue &Like =
        NumElements(*R) < NumElements(*L) ? *R : *L;
    const unsigned Width = D[Like.Value].Width;
    const NodeId A = resizeMask(D, *L, Like.ElementBytes, Width),
                 B = resizeMask(D, *R, Like.ElementBytes, Width);
    return X86Block::MaskValue{O->What == Kind::NotXor
                                   ? Not(D.binary(Op::Xor, A, B))
                                   : D.binary(O->Opcode, A, B),
                               Like.ElementBytes};
  };

  SmallPtrSet<const MachineInstr *, 16> IsModelled;
  DenseMap<const MachineInstr *, NodeId> Tests;
  for (MachineInstr &MI : MBB) {
    if (const MachineOperand *Narrow = widenedValue(MI, MRI)) {
      Widened[MI.getOperand(0).getReg()] = Narrow;
    } else if (const std::optional<X86Block::MaskValue> M = ModelMask(MI)) {
      Block.Masks[MI.getOperand(0).getReg()] = *M;
      IsModelled.insert(&MI);
    } else if (std::optional<NodeId> Id = ModelMasked(MI)) {
      if (isTest(D[*Id].Opcode))
        Tests[&MI] = *Id;
      else
        Block.Values[MI.getOperand(0).getReg()] = *Id;
      IsModelled.insert(&MI);
    }
  }
  // Rewriting these constants would define all bytes, which takes away choices
  // from other passes. Only do that if the model has a use for the value.
  for (MachineInstr *MI : PartlyUndefined) {
    const Register Reg = MI->getOperand(0).getReg();
    if (none_of(MRI.use_nodbg_instructions(Reg), [&](const MachineInstr &Use) {
          return IsModelled.contains(&Use);
        })) {
      IsModelled.erase(MI);
      Block.Values.erase(Reg);
    }
  }
  // Where all users read the narrow value, the wide one is not needed.
  for (const auto &Entry : Widened) {
    Block.Widened[Entry.first] =
        Value(*Entry.second, vectorWidth(*Entry.second, MRI));
    if (all_of(MRI.use_nodbg_operands(Entry.first),
               [&](const MachineOperand &Use) {
                 return UsedNarrow.contains(&Use) &&
                        IsModelled.contains(Use.getParent());
               }))
      IsModelled.insert(MRI.getVRegDef(Entry.first));
  }
  IsModelled.insert_range(ScalarCode);
  for (MachineInstr &MI : MBB)
    if (IsModelled.contains(&MI))
      Block.Modelled.push_back(&MI);

  for (MachineInstr *MI : Block.Modelled) {
    if (auto It = Tests.find(MI); It != Tests.end()) {
      Block.Roots.push_back({MI, X86::EFLAGS, It->second, It->second});
      continue;
    }
    Register Reg = MI->getOperand(0).getReg();
    if (any_of(MRI.use_nodbg_instructions(Reg), [&](const MachineInstr &Use) {
          return !IsModelled.contains(&Use);
        })) {
      if (auto It = Block.Masks.find(Reg); It != Block.Masks.end()) {
        const auto [Value, Bytes] = It->second;
        Block.Roots.push_back({MI, Reg, Value, Value, Bytes});
        continue;
      }
      Block.Roots.push_back(
          {MI, Reg, Block.Values.lookup(Reg), Block.Values.lookup(Reg)});
    }
  }
  return Block;
}

SmallVector<NodeId> expandWidened(const X86Block &Block, Dag &D,
                                  ArrayRef<NodeId> Values) {
  DenseMap<NodeId, NodeId> Expanded;
  std::function<NodeId(NodeId)> Expand = [&](NodeId Root) {
    for (NodeId Id : D.reachable(Root)) {
      if (Expanded.contains(Id))
        continue;
      const Node N = D[Id]; // by value: the Dag grows
      NodeId New =
          D.withOperands(N, [&](NodeId O) { return Expanded.lookup(O); });
      auto It = N.Opcode == Op::Input ? Block.Widened.find(Register(N.Lhs))
                                      : Block.Widened.end();
      if (It != Block.Widened.end() && N.Width > D[It->second].Width) {
        const NodeId Narrow = Expand(It->second);
        ByteMask Mask;
        for (unsigned Byte = 0; Byte != N.Width / 8u; ++Byte)
          Mask[Byte] = Byte < D[Narrow].Width / 8u ? Byte : FromRhs + Byte;
        New = D.shuffle(N.Width, Mask, Narrow, Id);
      }
      Expanded[Id] = New;
    }
    return Expanded.lookup(Root);
  };
  return map_to_vector(Values, Expand);
}

std::optional<NodeId> findValue(const X86Block &Block, Register Reg,
                                const MachineRegisterInfo &MRI, Dag &D) {
  if (auto It = Block.Values.find(Reg); It != Block.Values.end())
    return It->second;
  const MachineInstr *Def = Reg.isVirtual() ? MRI.getVRegDef(Reg) : nullptr;
  if (!Def)
    return std::nullopt;
  if (Def->isFullCopy())
    return findValue(Block, Def->getOperand(1).getReg(), MRI, D);
  const unsigned Width = Def->getOpcode() == X86::MOV32ri   ? 32
                         : Def->getOpcode() == X86::MOV64ri ? 64
                                                            : 0;
  if (!Width || !Def->getOperand(1).isImm())
    return std::nullopt;
  ByteValue Value = {};
  support::endian::write64le(Value.data(), Def->getOperand(1).getImm());
  std::fill(Value.begin() + Width / 8, Value.end(), 0);
  return D.constant(Width, Value);
}

std::optional<NodeId> findMask(const X86Block &Block, Register Reg,
                               const X86Block::MaskValue &Like, Dag &D) {
  auto It = Block.Masks.find(Reg);
  const unsigned Width = D[Like.Value].Width;
  if (It == Block.Masks.end() ||
      D[It->second.Value].Width / It->second.ElementBytes <
          Width / Like.ElementBytes)
    return std::nullopt;
  return resizeMask(D, It->second, Like.ElementBytes, Width);
}

static bool usesVectors(const MachineInstr &MI,
                        const MachineRegisterInfo &MRI) {
  return any_of(MI.explicit_operands(),
                [&](const MachineOperand &MO) { return isVector(MO, MRI); });
}

/// Why importBlock skipped \p MI.
static StringRef whyMissed(const MachineInstr &MI) {
  const Operation I(MI);
  const X86Subtarget &ST = MI.getMF()->getSubtarget<X86Subtarget>();
  if (!isSupported(I.instruction(), ST)) {
    if (isSupportedWithLoad(MI.getOpcode()))
      return "operand in memory";
    return "unsupported instruction";
  }
  for (const MachineOperand &MO : MI.explicit_uses()) {
    if (!MO.isReg() || !MO.getReg())
      continue;
    if (MO.isUndef())
      return "undefined operand";
    if (MO.getSubReg())
      return "part of a register";
  }
  if (findTestForm(I.opcode()))
    return "flags not known or more than one";
  return "unsupported operands";
}

Coverage coverage(const MachineBasicBlock &MBB, const X86Block &Block,
                  ArrayRef<UnfoldedLoad> Loads) {
  SmallPtrSet<const MachineInstr *, 16> IsPart;
  for (const UnfoldedLoad &L : Loads)
    IsPart.insert(L.Load);
  const MachineRegisterInfo &MRI = MBB.getParent()->getRegInfo();
  Coverage Result;
  const SmallPtrSet<const MachineInstr *, 16> IsModelled(llvm::from_range,
                                                         Block.Modelled);
  DenseSet<Register> FromOtherBlocks;
  for (const MachineInstr &MI : MBB) {
    if (MI.isDebugInstr() || MI.isTransient() || IsPart.contains(&MI))
      continue;
    if (IsModelled.contains(&MI)) {
      ++Result.Modelled;
      for (const MachineOperand &MO : MI.explicit_uses()) {
        if (!MO.isReg() || !MO.getReg().isVirtual())
          continue;
        const MachineInstr *Def = MRI.getVRegDef(MO.getReg());
        if (Def && Def->getParent() != &MBB &&
            isSupported(Operation(*Def).instruction(),
                        MBB.getParent()->getSubtarget<X86Subtarget>()))
          FromOtherBlocks.insert(MO.getReg());
      }
      continue;
    }
    if (!usesVectors(MI, MRI)) {
      ++Result.Scalar;
      continue;
    }
    if (MI.canFoldAsLoad() || loadForm(MI.getOpcode()) ||
        (MI.mayStore() && MI.getNumExplicitDefs() == 0)) {
      ++Result.Moves;
      continue;
    }
    const bool IsNeighbour =
        any_of(MI.explicit_operands(), [&](const MachineOperand &MO) {
          if (!MO.isReg() || !MO.getReg().isVirtual())
            return false;
          if (!MO.isDef())
            return IsModelled.contains(MRI.getVRegDef(MO.getReg()));
          return any_of(MRI.use_nodbg_instructions(MO.getReg()),
                        [&](const MachineInstr &Use) {
                          return IsModelled.contains(&Use);
                        });
        });
    Result.Missed.push_back({MI.getOpcode(), whyMissed(MI), IsNeighbour});
  }
  Result.FromOtherBlocks = FromOtherBlocks.size();
  return Result;
}

void defineReadInputs(Dag &D, const X86Block &After,
                      const MachineRegisterInfo &MRI, ArrayRef<NodeId> Old,
                      ArrayRef<NodeId> New) {
  DenseSet<NodeId> Inputs;
  for (ArrayRef<NodeId> Values : {Old, New})
    for (NodeId Value : Values)
      for (NodeId Id : D.reachable(Value))
        if (D[Id].Opcode == Op::Input)
          Inputs.insert(Id);
  for (NodeId Id : Inputs) {
    const Register Reg(D[Id].Lhs);
    const unsigned Width = D[Id].Width;
    if (!Reg.isVirtual() || D.definition(Reg.id()))
      continue;
    if (auto It = After.Values.find(Reg);
        It != After.Values.end() && It->second != Id) {
      if (D[It->second].Width == Width)
        D.define(Reg.id(), It->second);
      continue;
    }
    // The lower half of a number.
    const MachineInstr *Def = MRI.getVRegDef(Reg);
    if (Width == 32 && Def && Def->isCopy() &&
        Def->getOperand(1).getSubReg() == X86::sub_32bit &&
        Def->getOperand(1).getReg().isVirtual())
      D.define(Reg.id(), D.extract(4, 0,
                                   D.scalarToVector(D.input(
                                       Def->getOperand(1).getReg().id(), 64))));
  }
}

} // namespace superopt
