#include "superopt/FinalCode.h"
#include "X86Resources.h"
#include "X86Subtarget.h"
#include "llvm/ADT/SmallVectorExtras.h"
#include "llvm/CodeGen/MIRParser/MIRParser.h"
#include "llvm/CodeGen/MIRPrinter.h"
#include "llvm/CodeGen/MachineBasicBlock.h"
#include "llvm/CodeGen/MachineBlockFrequencyInfo.h"
#include "llvm/CodeGen/MachineBranchProbabilityInfo.h"
#include "llvm/CodeGen/MachineCycleAnalysis.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineMemOperand.h"
#include "llvm/CodeGen/MachineModuleInfo.h"
#include "llvm/CodeGen/PseudoSourceValue.h"
#include "llvm/CodeGen/TargetPassConfig.h"
#include "llvm/CodeGen/TargetRegisterInfo.h"
#include "llvm/IR/LegacyPassManager.h"
#include "llvm/IR/Module.h"
#include "llvm/InitializePasses.h"
#include "llvm/PassRegistry.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Target/TargetMachine.h"

using namespace llvm;

namespace superopt {

/// The place on the stack where \p MI reads or writes a register that was
/// spilled.
static std::optional<int> spillSlot(const MachineInstr &MI) {
  const MachineFrameInfo &Frame = MI.getMF()->getFrameInfo();
  for (const MachineMemOperand *Memory : MI.memoperands()) {
    const auto *Slot =
        dyn_cast_or_null<FixedStackPseudoSourceValue>(Memory->getPseudoValue());
    if (Slot && Frame.isSpillSlotObjectIndex(Slot->getFrameIndex()))
      return Slot->getFrameIndex();
  }
  return std::nullopt;
}

/// The longest chain of instructions in \p MBB that wait for each other, in
/// cycles. Of memory, it only follows spills.
static unsigned latencyOf(const MachineBasicBlock &MBB,
                          const TargetSchedModel &Model) {
  const X86Subtarget &ST = MBB.getParent()->getSubtarget<X86Subtarget>();
  const TargetRegisterInfo &TRI = *ST.getRegisterInfo();
  const unsigned Surplus = surplusLoadLatency(ST);
  auto WithoutSurplus = [&](const MachineInstr &MI, unsigned Latency) {
    return Latency - (MI.canFoldAsLoad() ? std::min(Latency, Surplus) : 0);
  };
  struct Definition {
    const MachineInstr *MI;
    unsigned Operand;
    unsigned Start; // when MI has all its operands
  };
  DenseMap<MCRegUnit, Definition> Definitions;
  DenseMap<int, unsigned> Slots; // when they are written
  unsigned Longest = 0;
  for (const MachineInstr &MI : MBB) {
    // VZEROUPPER defines all registers, but leaves the lower halves as they
    // are. They do not wait for it.
    if (MI.isMetaInstruction() || MI.getOpcode() == X86::VZEROUPPER)
      continue;
    unsigned Start = 0;
    for (const MachineOperand &MO : MI.all_uses()) {
      if (!MO.getReg() || !MO.readsReg())
        continue;
      for (MCRegUnit Unit : TRI.regunits(MO.getReg().asMCReg()))
        if (auto It = Definitions.find(Unit); It != Definitions.end())
          Start = std::max(
              Start, It->second.Start +
                         WithoutSurplus(
                             *It->second.MI,
                             operandLatency(*It->second.MI, It->second.Operand,
                                            &MI, MO.getOperandNo(), Model)));
    }
    const std::optional<int> Slot = spillSlot(MI);
    if (Slot && MI.mayLoad())
      Start = std::max(Start, Slots.lookup(*Slot));
    const unsigned End =
        Start + WithoutSurplus(
                    MI, std::max(0, int(Model.computeInstrLatency(&MI)) +
                                        latencyCorrection(MI.getOpcode(), ST)));
    if (Slot && MI.mayStore())
      Slots[*Slot] = End;
    Longest = std::max(Longest, End);
    for (const MachineOperand &Def : MI.all_defs())
      if (Def.getReg())
        for (MCRegUnit Unit : TRI.regunits(Def.getReg().asMCReg()))
          Definitions[Unit] = {&MI, Def.getOperandNo(), Start};
  }
  return Longest;
}

namespace {

class EstimateTime : public MachineFunctionPass {
public:
  static char ID;
  explicit EstimateTime(double &Result)
      : MachineFunctionPass(ID), Result(Result) {}

  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.setPreservesAll();
    MachineFunctionPass::getAnalysisUsage(AU);
  }

  bool runOnMachineFunction(MachineFunction &MF) override {
    MachineCycleInfo Loops;
    Loops.compute(MF);
    MachineBranchProbabilityInfo Probabilities;
    const MachineBlockFrequencyInfo Frequencies(MF, Probabilities, Loops);
    const ResourceModel Resources(MF.getSubtarget<X86Subtarget>());
    TargetSchedModel Model;
    Model.init(&MF.getSubtarget());
    for (const MachineBasicBlock &MBB : MF) {
      SmallVector<unsigned> Busy(Resources.numResources(), 0);
      for (const MachineInstr &MI : MBB) {
        Resources.add(MI, Busy);
        if (MI.mayLoad() && !MI.canFoldAsLoad() && spillSlot(MI))
          Resources.addMicroOps(1, Busy);
      }
      // The latency through spills says little about loops: iterations and the
      // independent parts of large ones overlap. In BLAKE3's hash_many, the
      // version with the longest chain is the fastest one. The search has
      // already looked at the latency of loops without spills.
      const unsigned Latency =
          Loops.getCycle(&MBB).isValid()
              ? 0
              : latencyOf(MBB, Model) * Resources.unitsPerCycle();
      const double Units =
          double(std::max(*max_element(Busy), Latency)) + Busy.front();
      Result += Units / Resources.unitsPerCycle() *
                Frequencies.getBlockFreqRelativeToEntryBlock(&MBB);
    }
    return false;
  }

private:
  double &Result;
};

} // namespace

char EstimateTime::ID = 0;

std::optional<double> finalCost(const MachineFunction &MF,
                                const MachineModuleInfo &MMI, TargetMachine &TM,
                                StringRef IR, LLVMContext &Context) {
  [[maybe_unused]] static const bool Initialized = [] {
    PassRegistry &Registry = *PassRegistry::getPassRegistry();
    initializeCore(Registry);
    initializeAnalysis(Registry);
    initializeCodeGen(Registry);
    return true;
  }();

  // There is no other way to copy a function than to print and to read it. The
  // numbers of metadata are only the same for the whole module.
  std::string Text = IR.str();
  raw_string_ostream OS(Text);
  printMIR(OS, MMI, MF);
  std::unique_ptr<MIRParser> Parser =
      createMIRParser(MemoryBuffer::getMemBuffer(Text), Context);
  std::unique_ptr<Module> M = Parser ? Parser->parseIRModule() : nullptr;
  if (!M)
    return std::nullopt;
  M->setDataLayout(TM.createDataLayout());

  double Result = 0;
  legacy::PassManager Passes;
  auto *Functions = new MachineModuleInfoWrapperPass(&TM);
  TargetPassConfig *Config = TM.createPassConfig(Passes);
  Config->setDisableVerify(true);
  Passes.add(Config);
  Passes.add(Functions);
  if (Parser->parseMachineFunctions(*M, Functions->getMMI()))
    return std::nullopt;
  for (Function &F : *M)
    if (F.getName() != MF.getName() && !F.isDeclaration())
      F.deleteBody();
  Config->addMachinePasses();
  Config->setInitialized();
  Passes.add(new EstimateTime(Result));
  Passes.run(*M);
  return Result;
}

static MachineInstr *copyOf(MachineFunction &MF, const MachineInstr &MI) {
  MachineInstr *Copy = MF.CloneMachineInstr(&MI);
  Copy->setDebugInstrNum(MI.peekDebugInstrNum());
  if (MI.isCandidateForAdditionalCallInfo())
    MF.copyAdditionalCallInfo(&MI, Copy);
  return Copy;
}

SavedBlock::SavedBlock(MachineBasicBlock &MBB)
    : MBB(MBB), Copies(map_to_vector<0>(MBB, [&](const MachineInstr &MI) {
        return copyOf(*MBB.getParent(), MI);
      })) {}

SavedBlock::~SavedBlock() {
  for (MachineInstr *MI : Copies) {
    if (MI->isCandidateForAdditionalCallInfo())
      MBB.getParent()->eraseAdditionalCallInfo(MI);
    MBB.getParent()->deleteMachineInstr(MI);
  }
}

void SavedBlock::restore() const {
  while (!MBB.empty())
    MBB.back().eraseFromParent();
  for (const MachineInstr *MI : Copies)
    MBB.push_back(copyOf(*MBB.getParent(), *MI));
}

} // namespace superopt
