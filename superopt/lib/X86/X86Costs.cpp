// What a block costs on the target.

#include "MCTargetDesc/X86MCTargetDesc.h"
#include "X86Forms.h"
#include "X86Resources.h"
#include "superopt/X86Block.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVectorExtras.h"
#include "llvm/CodeGen/MachineBasicBlock.h"
#include "llvm/CodeGen/TargetSchedule.h"
#include "llvm/Support/MathExtras.h"

using namespace llvm;

namespace superopt {

/// Where the tables of a CostModel have the numbers for \p N, which is not a
/// shuffle: they are looked up very often.
static unsigned tableIndex(const Node &N) {
  constexpr unsigned NumSizes = 5; // elements of 1 to 16 bytes
  const unsigned Size = N.ElementBytes ? Log2_32(N.ElementBytes) : 0;
  // An extract is never wide, but the lowest element can have an instruction of
  // its own.
  const unsigned Width = operandWidth(N);
  const unsigned Part = N.Opcode == Op::ExtractScalar ? N.Lane == 0
                        : Width == 512                ? 2
                                                      : Width == 256;
  return (Part * unsigned(Op::Shuffle) + unsigned(N.Opcode)) * NumSizes + Size;
}

static constexpr unsigned TableSize = 3 * unsigned(Op::Shuffle) * 5;

/// The instructions of \p Others that \p MBB or one of them needs. The rest is
/// for code that does not run in the same iteration. Later passes move it there
/// (MachineSink), so it would only hide what really keeps the CPU busy.
static SmallVector<const MachineInstr *>
findNeeded(const MachineBasicBlock &MBB,
           ArrayRef<const MachineBasicBlock *> Others) {
  const MachineRegisterInfo &MRI = MBB.getParent()->getRegInfo();
  SmallVector<const MachineInstr *> Result;
  SmallPtrSet<const MachineInstr *, 16> Seen;
  auto Add = [&](const MachineInstr &MI) {
    if (!MI.isDebugInstr() && Seen.insert(&MI).second)
      Result.push_back(&MI);
  };
  auto AddOperands = [&](const MachineInstr &MI) {
    for (const MachineOperand &MO : MI.all_uses())
      if (MO.getReg().isVirtual())
        if (const MachineInstr *Def = MRI.getVRegDef(MO.getReg());
            Def && is_contained(Others, Def->getParent()))
          Add(*Def);
  };
  for (const MachineBasicBlock *B : Others)
    for (const MachineInstr &MI : *B)
      if (MI.mayStore() || MI.isCall() || MI.isTerminator() ||
          MI.hasUnmodeledSideEffects() ||
          any_of(MI.all_defs(), [](const MachineOperand &Def) {
            return Def.getReg().isPhysical() && !Def.isDead();
          }))
        Add(MI);
  for (const MachineInstr &MI : MBB)
    AddOperands(MI);
  for (unsigned I = 0; I != Result.size(); ++I) // grows
    AddOperands(*Result[I]);
  return Result;
}

/// Sets what instructions keep busy. \p Nodes has one for every entry of the
/// table.
static void addResources(const MachineBasicBlock &MBB, const X86Block &Block,
                         ArrayRef<const MachineBasicBlock *> Others,
                         ArrayRef<Node> Nodes, CostModel &Costs) {
  const X86Subtarget &ST = MBB.getParent()->getSubtarget<X86Subtarget>();
  const ResourceModel Resources(ST);
  using Units = SmallVector<unsigned, 0>;
  const Units None(Resources.numResources(), 0);
  Units Other = None;
  const SmallPtrSet<const MachineInstr *, 16> IsModelled(llvm::from_range,
                                                         Block.Modelled);
  for (const MachineInstr &MI : MBB)
    if (!IsModelled.contains(&MI))
      Resources.add(MI, Other);
  for (const MachineInstr *MI : findNeeded(MBB, Others))
    Resources.add(*MI, Other);

  // Shuffles come first, then the other nodes by index.
  std::vector<Units> All;
  for (const ShuffleForm &Form : shuffleForms())
    Resources.add(Form.Opcode, All.emplace_back(None));
  const unsigned NumForms = All.size();
  All.resize(NumForms + TableSize, None);
  for (const Node &N : Nodes) {
    Units &U = All[NumForms + tableIndex(N)];
    U = None; // some are there twice
    if (const unsigned Opcode = opcodeFor(N, ST))
      Resources.add(Opcode, U);
  }
  const unsigned FirstMask = All.size();
  for (unsigned Width : {128, 256, 512}) {
    All.emplace_back(None);
    if (Costs.Masks)
      Resources.add(maskCompare(Width), All.back());
  }
  // A number for a mask, in a general purpose register.
  Resources.add(X86::MOV32ri, All.emplace_back(None));

  // This is added up very often, so leave out what no node needs. Only the
  // busiest one of these can matter.
  SmallVector<unsigned> Used = {0};
  unsigned Unused = 0;
  for (unsigned R : seq(1u, Resources.numResources()))
    if (any_of(All, [&](const Units &U) { return U[R]; }))
      Used.push_back(R);
    else
      Unused = std::max(Unused, Other[R]);
  auto Compress = [&](const Units &U, unsigned Last) {
    SmallVector<unsigned> Result =
        map_to_vector(Used, [&](unsigned R) { return U[R]; });
    Result.push_back(Last);
    return Result;
  };
  auto Table = std::make_shared<std::vector<SmallVector<unsigned>>>();
  for (const Units &U : All)
    Table->push_back(Compress(U, 0));
  Costs.Usage = [Table, NumForms, FormLatencies = formLatencies(ST)](
                    const Node &N) -> ArrayRef<unsigned> {
    if (N.Opcode == Op::Shuffle) {
      const ShuffleChoice *C = pickShuffle(N, FormLatencies);
      return C ? (*Table)[C->Form] : Table->back();
    }
    if (isConstant(N.Opcode) && N.Width < 128)
      return Table->back();
    return (*Table)[NumForms + tableIndex(N)];
  };
  if (Costs.Masks)
    Costs.Masks.Usage = [Table,
                         FirstMask](unsigned Width) -> ArrayRef<unsigned> {
      return (*Table)[FirstMask + (Width == 512 ? 2 : Width == 256)];
    };
  Costs.OtherUsage = Compress(Other, Unused);
  Costs.UnitsPerCycle = Resources.unitsPerCycle();
  if (Costs.InLoop)
    Costs.InLoop->BufferSize = Resources.bufferSize();
}

/// How the roots of \p Block get back to its inputs. Values that go through
/// memory or flags are not considered.
static LoopModel findDependencies(const MachineBasicBlock &MBB,
                                  const X86Block &Block, const Dag &D,
                                  const LoopAround &Around) {
  TargetSchedModel Model;
  Model.init(&MBB.getParent()->getSubtarget());

  // Which inputs each root depends on. New code only adds values of other
  // blocks that are equal to something it had before.
  SmallVector<DenseSet<uint32_t>> InputsOf;
  DenseSet<uint32_t> IsInput;
  for (const X86Block::Root &Root : Block.Roots) {
    DenseSet<uint32_t> &Inputs = InputsOf.emplace_back();
    for (NodeId Id : D.reachable(Root.Value))
      if (D[Id].Opcode == Op::Input)
        Inputs.insert(D[Id].Lhs);
    IsInput.insert_range(Inputs);
  }

  // The instructions of an iteration that pass on a value, without the model.
  const SmallPtrSet<const MachineInstr *, 16> IsModelled(llvm::from_range,
                                                         Block.Modelled);
  SmallVector<const MachineInstr *, 0> Code;
  for (const MachineBasicBlock *B : Around.Blocks)
    for (const MachineInstr &MI : *B)
      if (!MI.isDebugInstr() && !IsModelled.contains(&MI) &&
          any_of(MI.all_defs(), [](const MachineOperand &Def) {
            return Def.getReg().isVirtual();
          }))
        Code.push_back(&MI);

  struct Way {
    unsigned Root;
    uint32_t Input;
    unsigned Latency;
    bool IsNextIteration;
  };
  SmallVector<Way> Ways;
  for (auto [Index, Root] : enumerate(Block.Roots)) {
    if (Root.isFlag() || InputsOf[Index].empty())
      continue;
    // When registers are ready if the root is ready at cycle 0. The next
    // iteration only gets what goes through the header.
    DenseMap<Register, unsigned> Last, Ready = {{Root.Reg, 0}};
    for (bool IsNextIteration : {false, true}) {
      for (const MachineInstr *MI : Code) {
        const bool IsHeader = MI->isPHI() && MI->getParent() == Around.Header;
        if (IsHeader && !IsNextIteration)
          continue;
        const auto &Operands = IsHeader ? Last : Ready;
        std::optional<unsigned> Start;
        for (const MachineOperand &MO : MI->all_uses())
          if (auto It = Operands.find(MO.getReg()); It != Operands.end())
            Start = std::max(Start.value_or(0), It->second);
        if (!Start)
          continue;
        for (const MachineOperand &Def : MI->all_defs()) {
          const Register Reg = Def.getReg();
          if (!Reg.isVirtual())
            continue;
          const unsigned Time =
              *Start + (MI->isTransient()
                            ? 0
                            : operandLatency(*MI, Def.getOperandNo(), nullptr,
                                             0, Model));
          Ready[Reg] = Time;
          if (IsInput.contains(Reg.id()))
            Ways.push_back({unsigned(Index), Reg.id(), Time, IsNextIteration});
        }
      }
      Last = std::move(Ready);
      Ready.clear();
    }
  }
  // What does not get back to where it started never adds up.
  while (true) {
    DenseSet<uint32_t> Continues; // inputs
    for (const Way &W : Ways)
      Continues.insert_range(InputsOf[W.Root]);
    DenseSet<uint32_t> Arrives;
    for (const Way &W : Ways)
      Arrives.insert(W.Input);
    const size_t Before = Ways.size();
    erase_if(Ways, [&](const Way &W) {
      return !Continues.contains(W.Input) ||
             none_of(InputsOf[W.Root],
                     [&](uint32_t Input) { return Arrives.contains(Input); });
    });
    if (Ways.size() == Before)
      break;
  }

  LoopModel Result;
  for (const Way &W : Ways) {
    const auto *It = find(Result.Inputs, W.Input);
    const unsigned Input = It - Result.Inputs.begin();
    if (It == Result.Inputs.end())
      Result.Inputs.push_back(W.Input);
    Result.Dependencies.push_back(
        {W.Root, Input, W.Latency, W.IsNextIteration});
  }
  return Result;
}

MaskModel maskModel(const X86Block &Block, const Dag &D,
                    const X86Subtarget &ST) {
  MaskModel Model = maskModel(ST);
  if (!Model)
    return Model;
  for (const auto &[Reg, Value] : Block.Masks)
    if (const Node &N = D[Value.Value];
        N.Opcode == Op::Input && N.Lhs == Reg.id())
      Model.Inputs[Reg.id()] = Value.ElementBytes;
  for (const X86Block::Root &Root : Block.Roots)
    Model.Roots.push_back(Root.MaskBytes);
  return Model;
}

CostModel costModel(const MachineBasicBlock &MBB, const X86Block &Block,
                    const Dag &D, ArrayRef<const MachineBasicBlock *> Others,
                    const LoopAround *Around) {
  const MachineFunction &MF = *MBB.getParent();
  const X86Subtarget &ST = MF.getSubtarget<X86Subtarget>();
  const TargetRegisterInfo &TRI = *ST.getRegisterInfo();
  CostModel Costs;
  Costs.Masks = maskModel(Block, D, ST);
  for (const auto &Entry : Block.Available)
    Costs.Available.insert(D[Entry.first]);

  std::array<unsigned, TableSize> Latencies = {};
  SmallVector<Node, 0> Nodes;
  auto Add = [&](const Node &N) {
    Latencies[tableIndex(N)] = latencyFor(opcodeFor(N, ST), ST);
    Nodes.push_back(N);
  };
  for (uint16_t Width : {128, 256, 512}) {
    for (Op O : {Op::Zero, Op::Ones, Op::Const, Op::And, Op::Or, Op::Xor,
                 Op::AndN, Op::ShuffleBytes, Op::Ternary})
      Add({O, Width, 0, 0});
    for (uint8_t Bytes : {1, 4, 8})
      Add({Op::Blend, Width, 0, 0, Bytes});
    for (Op O : {Op::PermuteElements, Op::PermuteTwo})
      for (uint8_t Bytes : {1, 2, 4, 8})
        Add({O, Width, 0, 0, Bytes});
    for (Op O :
         {Op::ShiftLeft, Op::ShiftRight, Op::ShiftRightSigned, Op::RotateLeft})
      for (uint8_t Bytes : {2, 4, 8})
        Add({O, Width, 0, 0, Bytes});
    for (uint8_t Bytes : {2, 4, 8}) {
      Node N{Op::SignExtend, Width, 0, 0, Bytes};
      N.Amount = 8; // all take the same time
      Add(N);
    }
    for (uint8_t Bytes : {0, 1, 4, 8}) {
      Node N{Op::MoveMask, 32, 0, 0, Bytes};
      N.SourceBytes = Width / 8;
      if (Bytes)
        Add(N);
      if (Bytes == 1)
        continue;
      N.Width = 8;
      for (Op O : {Op::TestZero, Op::TestCarry}) {
        N.Opcode = O;
        Add(N);
      }
    }
    for (Op O : {Op::Add, Op::Subtract, Op::CompareEqual, Op::CompareGreater,
                 Op::CompareGreaterUnsigned})
      for (uint8_t Bytes : {1, 2, 4, 8})
        Add({O, Width, 0, 0, Bytes});
    for (Op O : {Op::MultiplyLow, Op::MultiplyHigh, Op::MultiplyHighSigned,
                 Op::MultiplyAddBytes})
      Add({O, Width, 0, 0, 2});
    for (Op O :
         {Op::MinUnsigned, Op::MaxUnsigned, Op::MinSigned, Op::MaxSigned,
          Op::Average, Op::AddSaturated, Op::SubtractSaturated,
          Op::AddSaturatedSigned, Op::SubtractSaturatedSigned, Op::Absolute})
      for (uint8_t Bytes : {1, 2, 4})
        Add({O, Width, 0, 0, Bytes});
    for (Op O : {Op::ShiftLeftVariable, Op::ShiftRightVariable})
      for (uint8_t Bytes : {4, 8})
        Add({O, Width, 0, 0, Bytes});
    for (Op O : {Op::PackSigned, Op::PackUnsigned})
      for (uint8_t Bytes : {2, 4})
        Add({O, Width, 0, 0, Bytes});
    Add({Op::MultiplyAddWords, Width, 0, 0, 4});
    Add({Op::MultiplyHalves, Width, 0, 0, 8});
    Add({Op::MultiplyLow, Width, 0, 0, 4});
    Add({Op::SumOfDifferences, Width, 0, 0, 8});
    for (Op O : {Op::InsertScalar, Op::InsertVector})
      for (uint8_t Bytes : {1, 2, 4, 8, 16})
        Add({O, Width, 0, 0, Bytes});
  }
  for (uint8_t Bytes : {4, 8})
    Add({Op::ScalarToVector, 128, 0, 0, Bytes});
  for (uint8_t Bytes : {1, 2, 4, 8})
    for (uint8_t Lane : {0, 1}) {
      Node N{Op::ExtractScalar, 32, 0, 0, Bytes, Lane};
      N.SourceBytes = 16;
      Add(N);
    }
  Costs.Latency = [Latencies,
                   FormLatencies = formLatencies(ST)](const Node &N) {
    if (N.Opcode == Op::Shuffle) {
      const ShuffleChoice *C = pickShuffle(N, FormLatencies);
      return C ? FormLatencies[C->Form] : 1;
    }
    if (isConstant(N.Opcode) && N.Width < 128)
      return 1u;
    return Latencies[tableIndex(N)];
  };

  TargetSchedModel Model;
  Model.init(&ST);
  struct Definition {
    const MachineInstr *MI;
    unsigned Operand;
    unsigned Start; // when MI has all its operands
  };
  // By virtual register, or by register unit for physical ones.
  DenseMap<unsigned, Definition> Definitions;
  auto ForEachKey = [&](Register Reg, function_ref<void(unsigned)> Visit) {
    if (Reg.isVirtual())
      Visit(Reg.id());
    else
      for (MCRegUnit Unit : TRI.regunits(Reg.asMCReg()))
        Visit(static_cast<unsigned>(Unit));
  };
  auto ReadyFor = [&](const Definition &Def, const MachineInstr *Use,
                      unsigned UseOperand) {
    // Copies and the like usually disappear.
    if (Def.MI->isTransient())
      return Def.Start;
    return Def.Start +
           operandLatency(*Def.MI, Def.Operand, Use, UseOperand, Model);
  };

  // CarriedReady is for values that depend on the iteration before.
  auto SetInputs = [&](unsigned CarriedReady) {
    Definitions.clear();
    Costs.InputReady.clear();
    if (CarriedReady)
      for (uint32_t Reg : Costs.InLoop->Inputs)
        Costs.InputReady[Reg] = CarriedReady;
    for (const MachineInstr &MI : MBB) {
      if (MI.isDebugInstr())
        continue;
      unsigned Start = 0;
      // Moving a value to a vector register can take extra time. Only inserts
      // read general purpose registers, so count it as part of the input.
      std::optional<Insert> Ins = insertOp(Operation(MI));
      bool MovesInput = Ins && Ins->Opcode == Op::InsertScalar;
      for (auto [I, MO] : enumerate(MI.operands())) {
        if (!MO.isReg() || !MO.getReg() || !MO.readsReg())
          continue;
        if (CarriedReady && MO.getReg().isVirtual() &&
            is_contained(Costs.InLoop->Inputs, MO.getReg().id()))
          Start = std::max(Start, CarriedReady);
        ForEachKey(MO.getReg(), [&, I = I, &MO = MO](unsigned Key) {
          auto It = Definitions.find(Key);
          if (It == Definitions.end())
            return;
          unsigned Ready = ReadyFor(It->second, &MI, I);
          Start = std::max(Start, Ready);
          if (MovesInput && I == 2 && MO.getReg().isVirtual())
            Costs.InputReady[Key] = Ready;
        });
      }
      for (auto [I, MO] : enumerate(MI.operands())) {
        if (!MO.isReg() || !MO.getReg() || !MO.isDef())
          continue;
        Definition Def{&MI, static_cast<unsigned>(I), Start};
        ForEachKey(MO.getReg(), [&](unsigned Key) { Definitions[Key] = Def; });
        if (MO.getReg().isVirtual() && !Block.Values.contains(MO.getReg())) {
          unsigned &Ready = Costs.InputReady[MO.getReg().id()];
          Ready = std::max(Ready, ReadyFor(Def, nullptr, 0));
        }
      }
    }
  };
  SetInputs(0);
  if (Around)
    Costs.InLoop = findDependencies(MBB, Block, D, *Around);
  addResources(MBB, Block, Others, Nodes, Costs);
  if (!Around || Costs.InLoop->Dependencies.empty())
    return Costs;

  // If the loop is limited by what each iteration waits for in the one before,
  // everything else is ready long before that.
  const SmallVector<NodeId> Values = map_to_vector(
      Block.Roots, [](const X86Block::Root &Root) { return Root.Value; });
  const unsigned Time = cost(D, Values, Costs).Time;
  auto Dependencies = std::move(Costs.InLoop->Dependencies);
  Costs.InLoop->Dependencies.clear();
  const bool IsLimited = Time > cost(D, Values, Costs).Time;
  Costs.InLoop->Dependencies = std::move(Dependencies);
  if (IsLimited)
    SetInputs(Time / Costs.UnitsPerCycle);
  return Costs;
}

SmallVector<bool>
rootsThatCanWait(const X86Block &Block, const MachineRegisterInfo &MRI,
                 function_ref<bool(const MachineBasicBlock &)> IsInLoop) {
  // Follows the value through the loop until nothing is left.
  auto CanWait = [&](const X86Block::Root &Root) {
    if (Root.isFlag())
      return false;
    SmallPtrSet<const MachineInstr *, 16> Seen;
    SmallVector<Register> Values = {Root.Reg};
    while (!Values.empty()) {
      for (const MachineInstr &Use :
           MRI.use_nodbg_instructions(Values.pop_back_val())) {
        if (!IsInLoop(*Use.getParent()) || !Seen.insert(&Use).second)
          continue;
        for (const MachineOperand &Def : Use.all_defs()) {
          if (Def.getReg().isVirtual())
            Values.push_back(Def.getReg());
          else if (!Def.isDead())
            return false;
        }
      }
    }
    return true;
  };
  return map_to_vector(Block.Roots, CanWait);
}

} // namespace superopt
