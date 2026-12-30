// Writes a Dag as machine code.

#include "MCTargetDesc/X86MCTargetDesc.h"
#include "X86Forms.h"
#include "superopt/X86Block.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/Hashing.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/CodeGen/MachineBasicBlock.h"
#include "llvm/CodeGen/MachineConstantPool.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/IR/Constants.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/xxhash.h"
#include <set>

using namespace llvm;

namespace superopt {

bool hasSlowShuffles(const MachineFunction &MF, const X86Block &Block,
                     const Dag &D) {
  const X86Subtarget &ST = MF.getSubtarget<X86Subtarget>();
  const SmallVector<unsigned> FormLatencies = formLatencies(ST);
  return any_of(Block.Modelled, [&](const MachineInstr *MI) {
    const ShuffleForm *Form = findShuffleForm(MI->getOpcode());
    if (!Form)
      return false;
    const Node &N = D[Block.Values.lookup(MI->getOperand(0).getReg())];
    if (N.Opcode != Op::Shuffle)
      return false;
    const ShuffleChoice *Best = pickShuffle(N, FormLatencies);
    return Best && FormLatencies[Best->Form] <
                       FormLatencies[Form - shuffleForms().begin()];
  });
}

bool canExport(const MachineBasicBlock &MBB, const X86Block &Block,
               const Dag &D, ArrayRef<NodeId> Values) {
  const MachineFunction &MF = *MBB.getParent();
  const MachineRegisterInfo &MRI = MF.getRegInfo();
  DenseMap<const MachineInstr *, unsigned> Position;
  for (const MachineInstr &MI : MBB)
    Position[&MI] = Position.size();
  for (auto [Root, Value] : zip_equal(Block.Roots, Values)) {
    for (NodeId Id : D.reachable(Value)) {
      if (D[Id].Opcode != Op::Input) {
        if (!canEmit(D[Id], MF))
          return false;
        continue;
      }
      auto Input = Position.find(MRI.getVRegDef(Register(D[Id].Lhs)));
      if (Input != Position.end() && Input->second > Position.lookup(Root.Def))
        return false;
    }
  }
  return true;
}

/// Whether \p MI is an instruction that we would use on \p ST. It computes
/// something that \p ST has an instruction for.
static bool fitsSubtarget(const MachineInstr &MI, const X86Subtarget &ST) {
  if (MI.isCopy())
    return true;
  const unsigned Opcode = Operation(MI).opcode();
  if (const ShuffleForm *Form = findShuffleForm(Opcode))
    return isAvailable(*Form, ST);
  const uint64_t Flags = ST.getInstrInfo()->get(Opcode).TSFlags;
  if ((Flags & X86II::EncodingMask) == X86II::EVEX)
    return usesEvex(ST);
  if (((Flags & X86II::EncodingMask) == X86II::VEX) != ST.hasAVX())
    return false;
  constexpr unsigned Integers = 3; // SSEPackedInt in X86InstrFormats.td
  return !(Flags & X86II::VEX_L) || ST.hasAVX2() ||
         (Flags >> X86II::SSEDomainShift & 3) != Integers;
}

/// An instruction of the original block that the new one has, too, and which of
/// its operands are registers with a modelled value.
struct KeptInstruction {
  const MachineInstr *MI = nullptr;
  SmallVector<std::pair<unsigned, NodeId>, 3> Operands = {};
};

/// Another instruction for the same value, or the same one with its operands
/// swapped, a constant in a register instead of in memory or without undefined
/// bytes changes what the scheduler and the register allocator do with the code
/// around it. So exportBlock only selects new instructions for new values, and
/// where there is a faster one. \p MI computes \p N. Returns nothing if it
/// cannot stay.
static std::optional<KeptInstruction>
keepInstruction(const MachineInstr &MI, const Node &N, const X86Block &Block,
                const Dag &D, ArrayRef<unsigned> FormLatencies,
                function_ref<bool(NodeId)> CanBeUndefined) {
  const MachineFunction &MF = *MI.getMF();
  const X86Subtarget &ST = MF.getSubtarget<X86Subtarget>();
  if (!hasOperands(N.Opcode) || !fitsSubtarget(MI, ST) ||
      MI.isCopy() != isLowHalf(N))
    return std::nullopt;
  const Operation I(MI);
  // Those are put together again at the end.
  if (I.form() || maskToVector(I.opcode(), *ST.getInstrInfo()))
    return std::nullopt;
  if (N.Opcode == Op::Shuffle && !isLowHalf(N)) {
    const ShuffleChoice *Best = pickShuffle(N, FormLatencies);
    if (Best && FormLatencies[Best->Form] < latencyFor(I.opcode(), ST))
      return std::nullopt;
  }

  const auto Values = operands(N);
  if (const LoadedConstant *C = I.constant()) {
    // Nodes are shuffles without the operands that do not matter.
    const auto *Value = find_if(Values, [&](NodeId Id) {
      return isConstant(D[Id].Opcode) && D[Id].Width == C->Width &&
             constantValue(D[Id]) == C->Value;
    });
    if (Value == Values.end() || (C->HasUndef && !CanBeUndefined(*Value)))
      return std::nullopt;
  }
  KeptInstruction Result{&MI};
  for (const MachineOperand &MO : MI.explicit_uses()) {
    if (!MO.isReg() || !MO.getReg().isVirtual())
      continue;
    const Register Reg = MO.getReg();
    NodeId Value;
    if (auto It = Block.Values.find(Reg); It != Block.Values.end()) {
      Value = It->second;
    } else if (auto Narrow = Block.Widened.find(Reg);
               Narrow != Block.Widened.end()) {
      const auto *Whole = find_if(Values, [&](NodeId Id) {
        return D[Id].Opcode == Op::Input && D[Id].Lhs == Reg.id();
      });
      Value = Whole == Values.end() ? Narrow->second : *Whole;
    } else {
      // The upper bits of a number can be undefined where the model has those
      // of another register, see wholeScalar().
      if (scalarWidth(Reg, MF.getRegInfo()) && none_of(Values, [&](NodeId Id) {
            return D[Id].Opcode == Op::Input && D[Id].Lhs == Reg.id();
          }))
        return std::nullopt;
      continue; // stays where it is
    }
    if (!is_contained(Values, Value))
      return std::nullopt;
    Result.Operands.push_back({MO.getOperandNo(), Value});
  }
  return Result;
}

/// Which instructions exportBlock emits, and where.
///
/// Values that the block computed before stay where they were, even if they are
/// computed in another way now, and new ones go right before their first user.
/// Computing everything at the roots would keep the inputs alive for longer,
/// and cause spills.
///
/// This keeps SSA dominance: the inputs of a value are available where it was
/// computed before, and where any of its users is computed. The latter holds
/// for roots because of canExport.
class Placement {
public:
  /// \p Values has one value for each root, which \p Instructions compute, and
  /// \p Originals is as in X86Block.
  Placement(const MachineBasicBlock &MBB, const X86Block &Block, const Dag &D,
            ArrayRef<NodeId> Values, const Selection &Instructions,
            const DenseMap<NodeId, NodeId> &Originals)
      : Block(Block), D(D), Instructions(Instructions),
        FormLatencies(
            formLatencies(MBB.getParent()->getSubtarget<X86Subtarget>())) {
    for (MachineInstr *MI : Block.Modelled) {
      const MachineOperand &Dst = MI->getOperand(0);
      if (!Dst.isDef()) // a test
        continue;
      if (auto It = Block.Values.find(Dst.getReg()); It != Block.Values.end())
        OldInstructions.try_emplace(It->second, MI);
    }
    for (auto [Root, Value] : zip_equal(Block.Roots, Values))
      if (Value != Root.Old)
        for (NodeId Id : {Value, Root.Old})
          NeededByChanges.insert_range(D.reachable(Id));
    for (const MachineInstr &MI : MBB)
      Order.try_emplace(&MI, Order.size() + 1);
    collect(Values);
    place(MBB.getParent()->getRegInfo(), Originals);
  }

  /// All values that need a register, sorted.
  const std::set<NodeId> &needed() const { return Needed; }
  /// The instruction that a needed value goes in front of.
  MachineInstr *position(NodeId Id) const { return Positions.lookup(Id); }
  bool isBefore(NodeId A, NodeId B) const {
    return Order.lookup(position(A)) <= Order.lookup(position(B)) && A < B;
  }
  /// The first instruction for \p Id in the original code, or null.
  const MachineInstr *oldInstruction(NodeId Id) const {
    return OldInstructions.lookup(Id);
  }
  /// The instruction that stays, or null if we have to select a new one.
  const KeptInstruction *kept(NodeId Id) const {
    auto It = Kept.find(Id);
    return It == Kept.end() ? nullptr : &It->second;
  }
  const KeptInstruction *keptTest(const MachineInstr &MI) const {
    auto It = KeptTests.find(&MI);
    return It == KeptTests.end() ? nullptr : &It->second;
  }

  /// What has to be in a register for \p Id.
  SmallVector<NodeId, 3> registerOperands(NodeId Id) const {
    return registerOperands(Id, kept(Id));
  }
  /// The same for the test that replaces \p MI.
  SmallVector<NodeId, 3> registerOperands(const MachineInstr &MI,
                                          NodeId Id) const {
    return registerOperands(Id, keptTest(MI));
  }

  /// We assume 0 for undefined bytes of constants, and other passes may pick
  /// something else. That only gives a result that the original code could
  /// have, too, if everything that depends on the constant stays the same.
  bool canBeUndefined(NodeId Constant) const {
    return !NeededByChanges.contains(Constant);
  }

private:
  SmallVector<NodeId, 3> registerOperands(NodeId Id,
                                          const KeptInstruction *K) const {
    if (!K)
      return operands(D[Id]);
    SmallVector<NodeId, 3> Result;
    for (NodeId Operand : operands(D[Id]))
      if (D[Operand].Opcode == Op::Input ||
          is_contained(make_second_range(K->Operands), Operand))
        Result.push_back(Operand);
    return Result;
  }

  std::optional<KeptInstruction> keep(const MachineInstr &MI, NodeId Id) const {
    const Selection::Vector &V = Instructions.vector(Id);
    // A comparison into a mask is another instruction, which needs all operands
    // in registers.
    if (!V.IsNeeded || V.Form != Selection::VectorForm::Plain ||
        any_of(Instructions.masks(Id), [](const Selection::MaskStep &S) {
          return S.Form == Selection::MaskForm::Compare;
        }))
      return std::nullopt;
    return keepInstruction(MI, D[Id], Block, D, FormLatencies,
                           [&](NodeId C) { return canBeUndefined(C); });
  }

  void placeBefore(NodeId Id, MachineInstr *MI) {
    MachineInstr *&Pos = Positions.try_emplace(Id, MI).first->second;
    if (Order.lookup(MI) < Order.lookup(Pos))
      Pos = MI;
  }

  void collect(ArrayRef<NodeId> Values) {
    SmallVector<NodeId> ToVisit;
    for (auto [Root, Value] : zip_equal(Block.Roots, Values)) {
      if (!Root.isFlag()) {
        placeBefore(Value, Root.Def);
        ToVisit.push_back(Value);
        continue;
      }
      if (Value == Root.Old)
        if (auto Test = keep(*Root.Def, Value))
          KeptTests[Root.Def] = std::move(*Test);
      for (NodeId Operand : registerOperands(*Root.Def, Value)) {
        placeBefore(Operand, Root.Def);
        ToVisit.push_back(Operand);
      }
    }
    while (!ToVisit.empty()) {
      const NodeId Id = ToVisit.pop_back_val();
      if (!Needed.insert(Id).second)
        continue;
      if (const MachineInstr *MI = oldInstruction(Id))
        if (auto Result = keep(*MI, Id))
          Kept[Id] = std::move(*Result);
      append_range(ToVisit, registerOperands(Id));
    }
  }

  void place(const MachineRegisterInfo &MRI,
             const DenseMap<NodeId, NodeId> &Originals) {
    DenseMap<NodeId, unsigned> LastInput; // position of the last input it needs
    for (NodeId Id : Needed) {            // operands first
      unsigned Last = 0;                  // before the block
      if (D[Id].Opcode == Op::Input)
        Last = Order.lookup(MRI.getVRegDef(Register(D[Id].Lhs)));
      for (NodeId Operand : registerOperands(Id))
        Last = std::max(Last, LastInput.lookup(Operand));
      LastInput[Id] = Last;
      MachineInstr *MI = OldInstructions.lookup(Id);
      if (!MI)
        if (auto It = Originals.find(Id); It != Originals.end())
          MI = OldInstructions.lookup(It->second);
      if (MI && Last < Order.lookup(MI))
        placeBefore(Id, MI);
    }
    for (NodeId Id : reverse(Needed)) // users first
      for (NodeId Operand : registerOperands(Id))
        placeBefore(Operand, Positions.lookup(Id));
  }

  const X86Block &Block;
  const Dag &D;
  const Selection &Instructions;
  const SmallVector<unsigned> FormLatencies;
  DenseMap<NodeId, MachineInstr *> OldInstructions;
  DenseSet<NodeId> NeededByChanges;
  DenseMap<const MachineInstr *, unsigned> Order; // 0 is before the block
  std::set<NodeId> Needed;
  DenseMap<NodeId, MachineInstr *> Positions;
  DenseMap<NodeId, KeptInstruction> Kept;
  DenseMap<const MachineInstr *, KeptInstruction> KeptTests;
};

/// What an instruction does with vector registers. Values are numbers.
struct RegisterUse {
  SmallVector<uint32_t, 3> Uses;
  SmallVector<uint32_t, 1> Defs;
  bool IsCall = false; // which leaves nothing in the registers
};

/// How often \p Code accesses the stack with \p NumRegisters registers, if we
/// always spill what is needed last. Values in \p IsSaved need no store: they
/// can be computed or loaded again. \p IsLiveOut values are needed after it.
static unsigned countStackAccesses(ArrayRef<RegisterUse> Code,
                                   unsigned NumRegisters,
                                   DenseSet<uint32_t> IsSaved,
                                   const DenseSet<uint32_t> &IsLiveOut) {
  DenseMap<uint32_t, SmallVector<unsigned, 4>> Uses; // last one first
  for (unsigned I = Code.size(); I-- > 0;)
    for (uint32_t Value : Code[I].Uses)
      Uses[Value].push_back(I);
  constexpr unsigned Never = ~0u;
  auto NextUse = [&](uint32_t Value) -> unsigned {
    auto It = Uses.find(Value);
    if (It != Uses.end() && !It->second.empty())
      return It->second.back();
    return IsLiveOut.contains(Value) ? Code.size() : Never;
  };

  unsigned Accesses = 0;
  SmallVector<uint32_t, 32> InRegisters;
  auto MakeRoom = [&](ArrayRef<uint32_t> Needed) {
    while (InRegisters.size() >= NumRegisters) {
      uint32_t *Last = nullptr;
      for (uint32_t &Value : InRegisters)
        if (!is_contained(Needed, Value) &&
            (!Last || NextUse(Value) > NextUse(*Last)))
          Last = &Value;
      if (!Last)
        return;
      Accesses += IsSaved.insert(*Last).second;
      InRegisters.erase(Last);
    }
  };

  // What comes from other blocks is in registers as far as there are enough.
  DenseSet<uint32_t> Known;
  for (const RegisterUse &I : Code) {
    for (uint32_t Value : I.Uses)
      if (Known.insert(Value).second) {
        IsSaved.insert(Value);
        if (InRegisters.size() < NumRegisters)
          InRegisters.push_back(Value);
      }
    Known.insert_range(I.Defs);
  }

  for (const RegisterUse &I : Code) {
    for (uint32_t Value : I.Uses) {
      if (is_contained(InRegisters, Value))
        continue;
      ++Accesses;
      MakeRoom(I.Uses);
      InRegisters.push_back(Value);
    }
    for (uint32_t Value : I.Uses)
      Uses.find(Value)->second.pop_back();
    erase_if(InRegisters,
             [&](uint32_t Value) { return NextUse(Value) == Never; });
    if (I.IsCall) {
      for (uint32_t Value : InRegisters)
        Accesses += IsSaved.insert(Value).second;
      InRegisters.clear();
    }
    for (uint32_t Value : I.Defs) {
      MakeRoom({});
      if (NextUse(Value) != Never)
        InRegisters.push_back(Value);
    }
  }
  return Accesses;
}

/// The instructions for the roots of \p Block if they have \p Values.
static Selection selectInstructions(const MachineFunction &MF,
                                    const X86Block &Block, const Dag &D,
                                    ArrayRef<NodeId> Values) {
  CostModel Costs;
  Costs.Masks = maskModel(Block, D, MF.getSubtarget<X86Subtarget>());
  return Selection(D, Values, Costs);
}

unsigned countSpills(const MachineBasicBlock &MBB, const X86Block &Block,
                     const Dag &D, ArrayRef<NodeId> Values,
                     bool ConstantsBeforeLoop) {
  const MachineFunction &MF = *MBB.getParent();
  const MachineRegisterInfo &MRI = MF.getRegInfo();

  // New values that are equal to old ones for random inputs. exportBlock gets a
  // proof for that, but here nothing depends on it.
  DenseMap<NodeId, NodeId> Originals;
  if (any_of(zip_equal(Block.Roots, Values), [](const auto &Pair) {
        return std::get<0>(Pair).Value != std::get<1>(Pair);
      })) {
    DenseSet<NodeId> Old, All;
    for (auto [Root, Value] : zip_equal(Block.Roots, Values)) {
      Old.insert_range(D.reachable(Root.Old));
      All.insert_range(D.reachable(Value));
    }
    All.insert_range(Old);
    SmallVector<NodeId> Sorted(All.begin(), All.end());
    sort(Sorted);
    constexpr unsigned Words = MaxBytes / 8;
    const auto Samples =
        evaluateAll(D, Sorted, Words, [](uint32_t Key, unsigned I) {
          // Not hash_combine, which is different every time the tool runs.
          const support::ulittle32_t Input[] = {support::ulittle32_t(Key),
                                                support::ulittle32_t(I)};
          return xxh3_64bits(ArrayRef(reinterpret_cast<const uint8_t *>(Input),
                                      sizeof(Input)));
        });
    DenseMap<uint64_t, NodeId> ByValue;
    auto HashOf = [&](unsigned Index) -> uint64_t {
      const unsigned Width = D[Sorted[Index]].Width;
      hash_code Hash = hash_value(Width);
      for (unsigned I = 0; I < Width; I += 64)
        Hash = hash_combine(
            Hash, Samples[Index * Words + I / 64] &
                      maskTrailingOnes<uint64_t>(std::min(Width - I, 64u)));
      return size_t(Hash);
    };
    for (auto [Index, Id] : enumerate(Sorted))
      if (Old.contains(Id))
        ByValue.try_emplace(HashOf(Index), Id);
    for (auto [Index, Id] : enumerate(Sorted))
      if (!Old.contains(Id))
        if (auto It = ByValue.find(HashOf(Index)); It != ByValue.end())
          Originals[Id] = It->second;
  }

  const Selection Instructions = selectInstructions(MF, Block, D, Values);
  const Placement Places(MBB, Block, D, Values, Instructions, Originals);
  // Registers have the highest bit set, so they are different from nodes.
  DenseMap<Register, NodeId> RootValues;
  for (auto [Root, Value] : zip_equal(Block.Roots, Values))
    if (!Root.isFlag())
      RootValues[Root.Reg] = Value;
  auto NumberOf = [&](NodeId Id) {
    return D[Id].Opcode == Op::Input ? D[Id].Lhs : Id;
  };
  auto NumberOfRegister = [&](Register Reg) {
    auto It = RootValues.find(Reg);
    return It == RootValues.end() ? Reg.id() : NumberOf(It->second);
  };

  DenseMap<const MachineInstr *, SmallVector<NodeId, 2>> NewCode;
  for (NodeId Id : Places.needed())
    if (D[Id].Opcode != Op::Input && !Block.Available.contains(Id))
      NewCode[Places.position(Id)].push_back(Id);
  const SmallPtrSet<const MachineInstr *, 16> IsModelled(llvm::from_range,
                                                         Block.Modelled);

  // Loads with a single user that can be a part of it need no register.
  DenseMap<uint32_t, unsigned> NumUses, NumFoldable;
  auto PartOfRegister = [&](NodeId Id) -> unsigned {
    const MachineInstr *Def = D[Id].Opcode == Op::Input
                                  ? MRI.getVRegDef(Register(D[Id].Lhs))
                                  : nullptr;
    const std::optional<LoadForm> Form =
        Def ? loadForm(Def->getOpcode()) : std::nullopt;
    return Form && !Form->Repeats ? Form->Bytes : 0;
  };
  auto CountUses = [&](NodeId User, ArrayRef<NodeId> Operands) {
    for (NodeId Operand : Operands) {
      ++NumUses[NumberOf(Operand)];
      NumFoldable[NumberOf(Operand)] += canHoldInMemory(
          D[User], Operand, D[Operand].Width, PartOfRegister(Operand));
    }
  };
  DenseSet<uint32_t> IsSaved, IsLiveOut, CanFold;
  for (NodeId Id : Places.needed()) {
    CountUses(Id, Places.registerOperands(Id));
    if (D[Id].Opcode == Op::Const)
      CanFold.insert(Id);
    if (isConstant(D[Id].Opcode)) {
      IsSaved.insert(Id);
      if (ConstantsBeforeLoop)
        IsLiveOut.insert(Id);
    }
  }
  for (auto [Root, Value] : zip_equal(Block.Roots, Values))
    if (Root.isFlag())
      CountUses(Value, Places.registerOperands(*Root.Def, Value));
  for (const MachineInstr &MI : MBB) {
    if (IsModelled.contains(&MI) || MI.isDebugInstr())
      continue;
    for (const MachineOperand &MO : MI.explicit_uses())
      if (isVector(MO, MRI))
        ++NumUses[NumberOfRegister(MO.getReg())];
  }
  auto IsUsedElsewhere = [&](Register Reg) {
    return any_of(MRI.use_nodbg_instructions(Reg), [&](const MachineInstr &MI) {
      return MI.getParent() != &MBB || MI.isPHI();
    });
  };
  for (const MachineInstr &MI : MBB) {
    if (IsModelled.contains(&MI))
      continue;
    for (const MachineOperand &Def : MI.all_defs())
      if (isVector(Def, MRI)) {
        if (MI.canFoldAsLoad())
          CanFold.insert(Def.getReg().id());
        if (IsUsedElsewhere(Def.getReg()))
          IsLiveOut.insert(Def.getReg().id());
      }
  }
  for (auto [Root, Value] : zip_equal(Block.Roots, Values))
    if (!Root.isFlag() && IsUsedElsewhere(Root.Reg))
      IsLiveOut.insert(NumberOf(Value));
  auto IsFolded = [&](uint32_t Number) {
    return CanFold.contains(Number) && NumUses.lookup(Number) == 1 &&
           NumFoldable.lookup(Number) == 1 &&
           (ConstantsBeforeLoop || !IsLiveOut.contains(Number));
  };

  SmallVector<RegisterUse, 0> Code;
  auto Add = [&](RegisterUse I) {
    auto IsUnneeded =
        [&, Seen = SmallVector<uint32_t, 4>()](uint32_t Number) mutable {
          if (IsFolded(Number) || is_contained(Seen, Number))
            return true;
          Seen.push_back(Number);
          return false;
        };
    erase_if(I.Uses, IsUnneeded);
    erase_if(I.Defs, IsFolded);
    Code.push_back(std::move(I));
  };
  auto IsInVectorRegister = [&](NodeId Id) {
    return D[Id].Width >= 128 && Instructions.vector(Id).IsNeeded;
  };
  auto AddOperation = [&](ArrayRef<NodeId> Operands, ArrayRef<NodeId> Result) {
    RegisterUse I;
    for (NodeId Operand : Operands)
      if (IsInVectorRegister(Operand))
        I.Uses.push_back(NumberOf(Operand));
    for (NodeId Id : Result)
      if (IsInVectorRegister(Id))
        I.Defs.push_back(Id);
    Add(std::move(I));
  };
  for (const MachineInstr &MI : MBB) {
    if (auto It = NewCode.find(&MI); It != NewCode.end())
      for (NodeId Id : It->second)
        AddOperation(Places.registerOperands(Id), Id);
    if (IsModelled.contains(&MI)) {
      for (auto [Root, Value] : zip_equal(Block.Roots, Values))
        if (Root.isFlag() && Root.Def == &MI)
          AddOperation(Places.registerOperands(MI, Value), {});
      continue;
    }
    if (MI.isDebugInstr())
      continue;
    RegisterUse I;
    I.IsCall = MI.isCall();
    if (!MI.isPHI()) // what it reads is not needed in this block
      for (const MachineOperand &MO : MI.explicit_uses())
        if (isVector(MO, MRI) && !MO.isUndef())
          I.Uses.push_back(NumberOfRegister(MO.getReg()));
    for (const MachineOperand &Def : MI.all_defs())
      if (isVector(Def, MRI))
        I.Defs.push_back(Def.getReg().id());
    Add(std::move(I));
  }
  const X86Subtarget &ST = MF.getSubtarget<X86Subtarget>();
  const unsigned NumRegisters = !ST.is64Bit() ? 8 : usesEvex(ST) ? 32 : 16;
  return countStackAccesses(Code, NumRegisters, std::move(IsSaved), IsLiveOut);
}

bool exportBlock(MachineBasicBlock &MBB, const X86Block &Block, const Dag &D) {
  MachineFunction &MF = *MBB.getParent();
  MachineRegisterInfo &MRI = MF.getRegInfo();
  const X86Subtarget &ST = MF.getSubtarget<X86Subtarget>();
  const X86InstrInfo &TII = *ST.getInstrInfo();

  SmallVector<NodeId> Values;
  for (const X86Block::Root &Root : Block.Roots)
    Values.push_back(Root.Value);
  if (!canExport(MBB, Block, D, Values))
    return false;

  // Available constants need no instruction either.
  DenseMap<NodeId, Register> Emitted = Block.Available;
  for (const auto &Entry : Block.Available)
    MRI.clearKillFlags(Entry.second);
  auto RegOf = [&](NodeId Id) {
    const auto It = Emitted.find(Id);
    return It != Emitted.end()         ? It->second
           : D[Id].Opcode == Op::Input ? Register(D[Id].Lhs)
                                       : Register();
  };
  MaskWriter Masks(MBB, D, RegOf);
  // That of all instructions that take time.
  [[maybe_unused]] auto NumberIn = [](auto &&Code) {
    return count_if(Code, [](const MachineInstr &MI) {
      return !MI.isDebugInstr() && !MI.isTransient();
    });
  };
  [[maybe_unused]] const unsigned NumOthers =
      NumberIn(MBB) - NumberIn(make_pointee_range(Block.Modelled));

  const Selection Instructions = selectInstructions(MF, Block, D, Values);
  const Placement Places(MBB, Block, D, Values, Instructions, Block.Originals);

  /// Loads the constant \p Id before \p Pos.
  auto EmitConstant = [&](MachineInstr &Pos, NodeId Id,
                          Register Dst) -> MachineInstr * {
    const MachineInstr *Old = Block.Loads.lookup(Id);
    if (!Old && Places.canBeUndefined(Id))
      if (const MachineInstr *MI = Places.oldInstruction(Id);
          MI && loadedConstant(*MI, MRI))
        Old = MI;
    if (Old) {
      MachineInstr *Load = MF.CloneMachineInstr(Old);
      Load->getOperand(0).setReg(Dst);
      MBB.insert(Pos, Load);
      return Load;
    }
    const Node &N = D[Id];
    SmallVector<uint64_t, MaxBytes / 8> Words;
    for (unsigned Byte = 0; Byte != N.Width / 8u; Byte += 8)
      Words.push_back(support::endian::read64le(&N.Mask[Byte]));
    const Align Alignment(N.Width / 8);
    const unsigned Index = MF.getConstantPool()->getConstantPoolIndex(
        ConstantDataVector::get(MF.getFunction().getContext(), Words),
        Alignment);
    return BuildMI(MBB, Pos, Pos.getDebugLoc(), TII.get(opcodeFor(N, ST)), Dst)
        .addReg(ST.is64Bit() ? X86::RIP : X86::NoRegister)
        .addImm(1)
        .addReg(X86::NoRegister)
        .addConstantPoolIndex(Index)
        .addReg(X86::NoRegister)
        .addMemOperand(MF.getMachineMemOperand(
            MachinePointerInfo::getConstantPool(MF),
            MachineMemOperand::MOLoad | MachineMemOperand::MOInvariant,
            N.Width / 8, Alignment));
  };

  /// A register with \p Width bits that starts with \p Narrow.
  auto Widen = [&](MachineInstr &Pos, Register Narrow, unsigned NarrowWidth,
                   unsigned Width) {
    const DebugLoc &DL = Pos.getDebugLoc();
    Register Undef = MRI.createVirtualRegister(classFor(Width, ST));
    Register Wide = MRI.createVirtualRegister(classFor(Width, ST));
    BuildMI(MBB, Pos, DL, TII.get(TargetOpcode::IMPLICIT_DEF), Undef);
    BuildMI(MBB, Pos, DL, TII.get(TargetOpcode::INSERT_SUBREG), Wide)
        .addReg(Undef)
        .addReg(Narrow)
        .addImm(subregister(NarrowWidth));
    return Wide;
  };

  SmallPtrSet<const MachineInstr *, 16> Copies; // of old instructions
  auto EmitKept = [&](MachineInstr &Pos, const KeptInstruction &Kept) {
    MachineInstr *New = MF.CloneMachineInstr(Kept.MI);
    for (MachineOperand &MO : New->explicit_uses())
      if (MO.isReg() && MO.getReg().isVirtual()) {
        MO.setIsKill(false);
        MRI.clearKillFlags(MO.getReg());
      }
    for (auto [Index, Value] : Kept.Operands) {
      const bool IsWidened =
          D[Value].Width >= 128 &&
          vectorWidth(Kept.MI->getOperand(Index), MRI) > D[Value].Width;
      const Register Reg = RegOf(Value);
      New->getOperand(Index).setReg(
          IsWidened ? Widen(Pos, Reg, D[Value].Width,
                            vectorWidth(Kept.MI->getOperand(Index), MRI))
                    : Reg);
    }
    MBB.insert(Pos, New);
    Copies.insert(New);
    return New;
  };

  /// Emits the shuffle \p N, for which there is no single instruction, with
  /// positions from memory. Its operands can have any size.
  auto EmitPermute = [&](MachineInstr &Pos, const Node &N, Register Dst) {
    const DebugLoc &DL = Pos.getDebugLoc();
    const unsigned Width = std::max({N.Width, D[N.Lhs].Width, D[N.Rhs].Width});
    auto Whole = [&](NodeId Id) {
      return D[Id].Width == Width ? RegOf(Id)
                                  : Widen(Pos, RegOf(Id), D[Id].Width, Width);
    };
    SmallVector<uint8_t, MaxBytes> Positions;
    for (unsigned Byte = 0; Byte != Width / 8; ++Byte) {
      const unsigned From = Byte < N.Width / 8u ? N.Mask[Byte] : 0;
      Positions.push_back(From < FromRhs ? From : From - FromRhs + Width / 8);
    }
    const Align Alignment(Width / 8);
    const unsigned Index = MF.getConstantPool()->getConstantPoolIndex(
        ConstantDataVector::get(MF.getFunction().getContext(), Positions),
        Alignment);
    Node Load{Op::Const, uint16_t(Width), 0, 0};
    const Register Where = MRI.createVirtualRegister(classFor(Width, ST));
    BuildMI(MBB, Pos, DL, TII.get(opcodeFor(Load, ST)), Where)
        .addReg(ST.is64Bit() ? X86::RIP : X86::NoRegister)
        .addImm(1)
        .addReg(X86::NoRegister)
        .addConstantPoolIndex(Index)
        .addReg(X86::NoRegister)
        .addMemOperand(MF.getMachineMemOperand(
            MachinePointerInfo::getConstantPool(MF),
            MachineMemOperand::MOLoad | MachineMemOperand::MOInvariant,
            Width / 8, Alignment));
    const bool HasTwo = N.Lhs != N.Rhs;
    const Node Permute{HasTwo ? Op::PermuteTwo : Op::PermuteElements,
                       uint16_t(Width), 0, 0, 1};
    const Register Lhs = Whole(N.Lhs), Rhs = HasTwo ? Whole(N.Rhs) : Register();
    const Register Result =
        N.Width == Width ? Dst : MRI.createVirtualRegister(classFor(Width, ST));
    auto MI = BuildMI(MBB, Pos, DL, TII.get(opcodeFor(Permute, ST)), Result);
    if (HasTwo)
      MI.addReg(Lhs).addReg(Where).addReg(Rhs);
    else
      MI.addReg(Where).addReg(Lhs);
    if (Result != Dst)
      BuildMI(MBB, Pos, DL, TII.get(TargetOpcode::COPY), Dst)
          .addReg(Result, RegState{}, subregister(N.Width));
  };

  /// Emits the shuffle \p N before \p Pos.
  const SmallVector<unsigned> FormLatencies = formLatencies(ST);
  auto EmitShuffle = [&](MachineInstr &Pos, const Node &N, Register Dst) {
    const DebugLoc &DL = Pos.getDebugLoc();
    if (isLowHalf(N)) {
      // A shuffle of a value with this size would be the value itself.
      BuildMI(MBB, Pos, DL, TII.get(TargetOpcode::COPY), Dst)
          .addReg(RegOf(N.Lhs), RegState{}, subregister(N.Width));
      return;
    }
    const ShuffleChoice &Choice = *pickShuffle(N, FormLatencies);
    const ShuffleForm &Form = shuffleForms()[Choice.Form];
    const MCInstrDesc &Desc = TII.get(Form.Opcode);
    std::pair<Register, unsigned> Sources[2]; // with a subregister index
    for (unsigned I = 0; I != Form.NumSources; ++I) {
      NodeId Id = Choice.UsesRhs[I] ? N.Rhs : N.Lhs;
      Register Reg = RegOf(Id);
      const int RC = Desc.operands()[I + 1].RegClass;
      const unsigned Has = D[Id].Width,
                     Wants = RC == X86::VR512RegClassID ? 512
                             : RC == X86::VR256RegClassID ||
                                     RC == X86::VR256XRegClassID
                                 ? 256
                                 : 128;
      if (Wants > Has) // it ignores the upper part
        Reg = Widen(Pos, Reg, Has, Wants);
      Sources[I] = {Reg, Has > Wants ? subregister(Wants) : 0};
    }
    auto MIB = BuildMI(MBB, Pos, DL, Desc, Dst);
    for (auto [Reg, SubReg] : ArrayRef(Sources, Form.NumSources))
      MIB.addReg(Reg, RegState{}, SubReg);
    if (Form.NumImms)
      MIB.addImm(Choice.Imm * Form.ImmScale);
  };

  /// Repeats a number from a general purpose register.
  auto EmitBroadcast = [&](MachineInstr &Pos, const Node &N, Register Dst) {
    const DebugLoc &DL = Pos.getDebugLoc();
    const unsigned Bytes = repeatedBytes(N);
    const Node &V = D[N.Lhs];
    Register Number = RegOf(V.Lhs);
    if (Bytes != 8 && V.ElementBytes == 8) { // the others read 32 bits
      const Register Part = MRI.createVirtualRegister(&X86::GR32RegClass);
      BuildMI(MBB, Pos, DL, TII.get(TargetOpcode::COPY), Part)
          .addReg(Number, RegState{}, X86::sub_32bit);
      Number = Part;
    }
    BuildMI(MBB, Pos, DL, TII.get(scalarBroadcast(Bytes, N.Width)), Dst)
        .addReg(Number);
  };

  /// Writes a vector that is no instruction of its own node. Returns false if
  /// it is one.
  auto EmitSelected = [&](MachineInstr &Pos, NodeId Id, Register Dst) {
    const Selection::Vector &V = Instructions.vector(Id);
    const Node &N = D[Id];
    switch (V.Form) {
    case Selection::VectorForm::Plain:
      return false;
    case Selection::VectorForm::Broadcast:
      EmitBroadcast(Pos, N, Dst);
      return true;
    case Selection::VectorForm::Positions:
      EmitPermute(Pos, N, Dst);
      return true;
    case Selection::VectorForm::Expand:
      Masks.expand(Pos, V.Where, N.Width, Dst);
      return true;
    case Selection::VectorForm::Select:
      Masks.select(Pos, V.Where, N.Width,
                   V.IsZeroing ? Register() : RegOf(V.IfClear), RegOf(V.IfSet),
                   Dst);
      return true;
    }
    llvm_unreachable("unknown form");
  };

  DenseMap<NodeId, Register> RootRegs;
  for (const X86Block::Root &Root : Block.Roots)
    if (!Root.isFlag() && !Root.MaskBytes)
      RootRegs.try_emplace(Root.Value, Root.Reg);
  // Of values that are not roots, and whether that was the same before.
  SmallVector<std::pair<MachineInstr *, bool>> SingleLoads;
  auto EmitVector = [&](MachineInstr &Pos, NodeId Id) {
    const Node &N = D[Id];
    const DebugLoc &DL = Pos.getDebugLoc();
    const KeptInstruction *Kept = Places.kept(Id);
    Register Dst = RootRegs.lookup(Id);
    if (!Dst)
      Dst = Kept ? Kept->MI->getOperand(0).getReg()
                 : MRI.createVirtualRegister(classFor(N.Width, ST));
    Emitted[Id] = Dst;
    if (Kept) {
      EmitKept(Pos, *Kept)->getOperand(0).setReg(Dst);
      return;
    }
    if (EmitSelected(Pos, Id, Dst))
      return;
    if (N.Opcode == Op::Shuffle) {
      EmitShuffle(Pos, N, Dst);
      return;
    }
    if (isConstant(N.Opcode) && N.Width < 128) {
      const ByteValue Value = constantValue(N);
      BuildMI(MBB, Pos, DL, TII.get(opcodeFor(N, ST)), Dst)
          .addImm(N.Width == 64
                      ? int64_t(support::endian::read64le(Value.data()))
                      : int32_t(support::endian::read32le(Value.data())));
      return;
    }
    if (N.Opcode == Op::Const) {
      const MachineInstr *Old = Places.oldInstruction(Id);
      const bool WasSingle =
          Old && MRI.hasOneNonDBGUse(Old->getOperand(0).getReg());
      MachineInstr *Load = EmitConstant(Pos, Id, Dst);
      if (!RootRegs.contains(Id))
        SingleLoads.push_back({Load, WasSingle});
      return;
    }
    const MCInstrDesc &Desc = TII.get(opcodeFor(N, ST));
    if (isShift(N.Opcode)) {
      BuildMI(MBB, Pos, DL, Desc, Dst).addReg(RegOf(N.Lhs)).addImm(N.Amount);
    } else if (N.Opcode == Op::ExtractScalar && scalarFormFor(N).HasLane) {
      BuildMI(MBB, Pos, DL, Desc, Dst).addReg(RegOf(N.Lhs)).addImm(N.Lane);
    } else if (N.Opcode == Op::MoveMask || N.Opcode == Op::ScalarToVector ||
               N.Opcode == Op::ExtractScalar || N.Opcode == Op::SignExtend ||
               N.Opcode == Op::Absolute) {
      BuildMI(MBB, Pos, DL, Desc, Dst).addReg(RegOf(N.Lhs));
    } else if (N.Opcode == Op::Ternary) {
      BuildMI(MBB, Pos, DL, Desc, Dst)
          .addReg(RegOf(N.Lhs))
          .addReg(RegOf(N.Rhs))
          .addReg(RegOf(N.Third))
          .addImm(N.Amount);
    } else if (N.Opcode == Op::PermuteElements) {
      BuildMI(MBB, Pos, DL, Desc, Dst)
          .addReg(RegOf(N.Rhs))
          .addReg(RegOf(N.Lhs));
    } else if (hasOperands(N.Opcode)) {
      auto MIB = BuildMI(MBB, Pos, DL, Desc, Dst);
      for (NodeId Operand : operands(N))
        MIB.addReg(RegOf(Operand));
      if (isInsert(N.Opcode)) // INSERTPS has the lane in bits 4-5
        MIB.addImm(N.Opcode == Op::InsertVector && N.ElementBytes == 4
                       ? N.Lane << 4
                       : N.Lane);
    } else if (N.Opcode == Op::Zero && N.Width > 128) {
      // The original code may use the lower half as well.
      Register Low;
      if (const MachineInstr *Old = Places.oldInstruction(Id);
          Old && Old->isSubregToReg()) {
        const NodeId LowId = Block.Values.lookup(Old->getOperand(1).getReg());
        if (Places.needed().count(LowId) && Places.isBefore(LowId, Id))
          Low = Emitted.lookup(LowId);
      }
      if (!Low) {
        Low = MRI.createVirtualRegister(classFor(128, ST));
        BuildMI(MBB, Pos, DL, Desc, Low);
      }
      BuildMI(MBB, Pos, DL, TII.get(TargetOpcode::SUBREG_TO_REG), Dst)
          .addReg(Low)
          .addImm(X86::sub_xmm);
    } else {
      BuildMI(MBB, Pos, DL, Desc, Dst);
    }
  };
  for (NodeId Id : Places.needed()) { // operands first
    const Node &N = D[Id];
    const bool IsInput = N.Opcode == Op::Input;
    if (IsInput)
      MRI.clearKillFlags(Register(N.Lhs)); // it may be used later now
    const Selection::Vector &V = Instructions.vector(Id);
    const ArrayRef<Selection::MaskStep> Steps = Instructions.masks(Id);
    const bool IsExpanded = V.Form == Selection::VectorForm::Expand;
    // Inputs are in a register already, except for a mask that is needed as a
    // vector.
    const bool WritesVector =
        V.IsNeeded && !Block.Available.contains(Id) && (!IsInput || IsExpanded);
    if (!WritesVector && Steps.empty())
      continue;
    MachineInstr &Pos = *Places.position(Id);
    if (WritesVector && !IsExpanded)
      EmitVector(Pos, Id);
    const auto *AfterVector = find_if(Steps, [](const Selection::MaskStep &S) {
      return S.Form == Selection::MaskForm::Signs ||
             S.Form == Selection::MaskForm::Not;
    });
    for (const Selection::MaskStep &Step :
         make_range(Steps.begin(), AfterVector))
      Masks.write(Pos, Step);
    if (WritesVector && IsExpanded)
      EmitVector(Pos, Id);
    for (const Selection::MaskStep &Step : make_range(AfterVector, Steps.end()))
      Masks.write(Pos, Step);
  }
  for (const X86Block::Root &Root : Block.Roots) {
    const DebugLoc &DL = Root.Def->getDebugLoc();
    if (Root.isFlag()) {
      if (const KeptInstruction *Kept = Places.keptTest(*Root.Def)) {
        EmitKept(*Root.Def, *Kept);
        continue;
      }
      const Node &N = D[Root.Value];
      const TargetRegisterInfo &TRI = *ST.getRegisterInfo();
      if (flagAfter(*Root.Def, TRI) != N.Opcode)
        switchFlag(*Root.Def, TRI);
      BuildMI(MBB, *Root.Def, DL, TII.get(opcodeFor(N, ST)))
          .addReg(RegOf(N.Lhs))
          .addReg(RegOf(N.Rhs));
    } else if (Root.MaskBytes) {
      const Register Mask = Masks.get({Root.Value, uint8_t(Root.MaskBytes)});
      BuildMI(MBB, *Root.Def, DL, TII.get(TargetOpcode::COPY), Root.Reg)
          .addReg(Mask);
    } else if (Register Reg = RegOf(Root.Value); Reg != Root.Reg) {
      BuildMI(MBB, *Root.Def, DL, TII.get(TargetOpcode::COPY), Root.Reg)
          .addReg(Reg);
    }
  }

  DenseSet<Register> InUse; // by the new code
  for (const auto &Entry : Emitted)
    InUse.insert(Entry.second);
  for (const X86Block::Root &Root : Block.Roots)
    InUse.insert(Root.Reg);
  for (MachineInstr *MI : reverse(Block.Modelled)) {
    const MachineOperand &Dst = MI->getOperand(0);
    if (Dst.isDef() && !InUse.contains(Dst.getReg()))
      MRI.markUsesInDebugValueAsUndef(Dst.getReg());
    MI->eraseFromParent();
  }

  foldIntoMaskedMoves(MBB);
  // Constants can also be a part of another instruction.
  assert(NumberIn(MBB) <= NumOthers + Instructions.numInstructions() &&
         "wrote more than what the costs count");

  // Load constants as part of the instruction that uses them, as instruction
  // selection does if there is only one.
  for (auto [Load, WasSingle] : SingleLoads) {
    // Instruction selection had a reason not to do that before.
    const Register Reg = Load->getOperand(0).getReg();
    if (WasSingle && MRI.hasOneNonDBGUse(Reg) &&
        Copies.contains(&*MRI.use_instr_nodbg_begin(Reg)))
      continue;
    MachineInstr *User = nullptr;
    MachineInstr *Folded = foldIntoUser(*Load, TII, MRI, User);
    if (!Folded)
      continue;
    // Some, like INSERTPS, load only a part. We could not check the result.
    if (!Operation(*Folded).constant()) {
      Folded->eraseFromParent();
      continue;
    }
    User->eraseFromParent();
    Load->eraseFromParent();
  }
  return true;
}

} // namespace superopt
