// Finds out what is always true for the values of a function.
//
// Every block is searched alone, and values from other blocks are its inputs.
// But a mask that was computed before a loop still only has zeros and ones in
// the loop, and if it was packed there, the larger mask is still in a register.

#include "superopt/Optimize.h"
#include "superopt/X86Block.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/PostOrderIterator.h"
#include "llvm/ADT/Sequence.h"
#include "llvm/CodeGen/MachineBasicBlock.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineInstr.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"

using namespace llvm;

namespace superopt {

struct FunctionFacts::BlockValues {
  const MachineBasicBlock *MBB;
  Dag D;                                           // inputs are registers
  SmallVector<std::pair<Register, NodeId>> Values; // that do not depend on
                                                   // undefined constants
  SmallVector<NodeId> Inputs;
  DenseMap<NodeId, Register> Registers; // the first one with each value
};

static BitFacts constantFacts(const Node &N) {
  const ByteValue Value = constantValue(N);
  BitFacts Facts;
  for (unsigned I = 0; I != N.Width; ++I)
    Facts.Same[I] = Value[I / 8] >> I % 8 & 1 ? BitFacts::One : BitFacts::Zero;
  return Facts;
}

FunctionFacts::~FunctionFacts() = default;

FunctionFacts::FunctionFacts(MachineFunction &MF) {
  const MachineRegisterInfo &MRI = MF.getRegInfo();
  for (MachineBasicBlock *MBB :
       ReversePostOrderTraversal<MachineFunction *>(&MF)) {
    auto B = std::make_unique<BlockValues>();
    B->MBB = MBB;
    const X86Block Block = importBlock(*MBB, B->D);
    BitVector IsUndefined(B->D.size());
    for (NodeId Id : seq<NodeId>(0, B->D.size()))
      if (Block.Undefined.contains(Id) ||
          any_of(operands(B->D[Id]), [&](NodeId O) { return IsUndefined[O]; }))
        IsUndefined.set(Id);
    for (const MachineInstr &MI : *MBB)
      if (MI.getNumOperands() && MI.getOperand(0).isReg())
        if (auto It = Block.Values.find(MI.getOperand(0).getReg());
            It != Block.Values.end() && !IsUndefined[It->second]) {
          B->Values.push_back(*It);
          B->Registers.try_emplace(It->second, It->first);
          Definitions.insert({It->first, {B.get(), It->second}});
        }
    for (NodeId Id : seq<NodeId>(0, B->D.size()))
      if (B->D[Id].Opcode == Op::Input)
        B->Inputs.push_back(Id);
    Blocks.push_back(std::move(B));
  }

  // What we know about a register, also if that is nothing. In a loop, start
  // with what is true before it, and keep what is still true after every
  // iteration.
  DenseMap<Register, BitFacts> Known;
  auto Update = [&](Register Reg, const BitFacts &New) {
    auto [It, Inserted] = Known.try_emplace(Reg, New);
    if (!Inserted && It->second == New)
      return false;
    It->second = New;
    return true;
  };
  constexpr unsigned MaxRounds = 20;
  bool Changed = true;
  for (unsigned Round = 0; Changed; ++Round) {
    Changed = false;
    for (const auto &B : Blocks) {
      for (const MachineInstr &Phi : B->MBB->phis()) {
        const Register Reg = Phi.getOperand(0).getReg();
        std::optional<BitFacts> Common;
        // That is always right, in case it takes too long to find more.
        if (Round >= MaxRounds)
          Common.emplace();
        for (unsigned I = 1; I < Phi.getNumOperands(); I += 2) {
          const MachineOperand &From = Phi.getOperand(I);
          const MachineInstr *Def = MRI.getVRegDef(From.getReg());
          BitFacts Part;
          if (From.getSubReg() || From.isUndef() || !Def) {
            Common = Part;
            break;
          }
          if (auto It = Known.find(From.getReg()); It != Known.end())
            Part = It->second;
          else if (Def->isPHI() || Definitions.contains(From.getReg()))
            continue; // not computed yet
          else if (const auto Facts = instructionFacts(*Def, MRI))
            Part = *Facts;
          Common = Common ? commonFacts(*Common, Part) : Part;
        }
        if (Common)
          Changed |= Update(Reg, *Common);
      }
      if (B->Values.empty())
        continue;
      for (NodeId Id : B->Inputs)
        if (auto It = Known.find(Register(B->D[Id].Lhs)); It != Known.end())
          B->D.assume(B->D[Id].Lhs, It->second);
      const DenseMap<NodeId, BitFacts> New =
          bitFacts(B->D, to_vector(make_second_range(B->Values)));
      for (auto [Reg, Id] : B->Values) {
        auto It = New.find(Id);
        Changed |=
            Update(Reg, isConstant(B->D[Id].Opcode) ? constantFacts(B->D[Id])
                        : It == New.end()           ? BitFacts()
                                                    : It->second);
      }
    }
  }
  for (auto &[Reg, Value] : Known)
    if (!Value.isNothing())
      Facts.insert({Reg, Value});
}

void FunctionFacts::addTo(Dag &D, const MachineBasicBlock &MBB) const {
  const MachineRegisterInfo &MRI = MBB.getParent()->getRegInfo();
  // Blocks that changed may have dropped values.
  auto Exists = [&](Register Reg) { return MRI.getVRegDef(Reg) != nullptr; };

  // Only the last steps of a value matter, as long as the rest of it is in a
  // register.
  constexpr unsigned MaxSteps = 3;
  DenseMap<uint32_t, unsigned> Steps; // from the block to an input, by key
  std::function<std::optional<NodeId>(const BlockValues &, NodeId, bool)> Copy =
      [&](const BlockValues &B, NodeId Id,
          bool IsFirst) -> std::optional<NodeId> {
    const Node &N = B.D[Id];
    if (isConstant(N.Opcode))
      return D.withOperands(N, 0, 0);
    if (N.Opcode == Op::Input)
      return Exists(Register(N.Lhs)) ? std::optional(D.input(N.Lhs, N.Width))
                                     : std::nullopt;
    if (auto It = B.Registers.find(Id);
        !IsFirst && It != B.Registers.end() && Exists(It->second))
      return D.input(It->second.id(), N.Width);
    DenseMap<NodeId, NodeId> Operands;
    for (NodeId Operand : operands(N)) {
      const std::optional<NodeId> New = Copy(B, Operand, false);
      if (!New)
        return std::nullopt;
      Operands[Operand] = *New;
    }
    return D.withOperands(N, [&](NodeId O) { return Operands.lookup(O); });
  };

  for (NodeId Id = 0; Id != D.size(); ++Id) { // grows
    const Node N = D[Id];
    if (N.Opcode != Op::Input)
      continue;
    const Register Reg(N.Lhs);
    if (auto It = Facts.find(Reg); It != Facts.end()) {
      const BitFacts *Known = D.facts(N.Lhs);
      D.assume(N.Lhs, Known ? combineFacts(*Known, It->second) : It->second);
    }
    const auto Definition = Definitions.find(Reg);
    const unsigned Step = Steps.lookup(N.Lhs);
    if (Definition == Definitions.end() || Step == MaxSteps ||
        Definition->second.first->MBB == &MBB || D.definition(N.Lhs))
      continue;
    const size_t Before = D.size();
    const auto [B, Value] = Definition->second;
    const std::optional<NodeId> New = Copy(*B, Value, true);
    for (NodeId Other = Before; Other != D.size(); ++Other)
      if (D[Other].Opcode == Op::Input)
        Steps.try_emplace(D[Other].Lhs, Step + 1);
    if (New && *New != Id)
      D.define(N.Lhs, *New);
  }
}

} // namespace superopt
