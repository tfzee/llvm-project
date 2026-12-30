#include "X86Resources.h"
#include "MCTargetDesc/X86MCTargetDesc.h"
#include "X86Forms.h"
#include "X86InstrFoldTables.h"
#include "X86InstrInfo.h"
#include "X86Subtarget.h"
#include "superopt/X86Block.h"
#include "llvm/CodeGen/MachineInstr.h"
#include "llvm/MC/MCInst.h"
#include "llvm/MC/MCSchedule.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/raw_ostream.h"

using namespace llvm;

namespace superopt {

const MCSchedClassDesc *schedClassFor(unsigned Opcode, const X86Subtarget &ST) {
  const MCSchedModel &SM = ST.getSchedModel();
  if (!Opcode || !SM.hasInstrSchedModel())
    return nullptr;
  // The class can depend on the operands: x ^ x takes no time on many CPUs.
  // Such cases are constants here, so ask about different registers.
  const X86InstrInfo &TII = *ST.getInstrInfo();
  static constexpr MCPhysReg Registers[] = {X86::XMM0, X86::XMM1, X86::XMM2,
                                            X86::XMM3};
  MCInst Inst;
  Inst.setOpcode(Opcode);
  for (auto [I, Info] : enumerate(TII.get(Opcode).operands()))
    Inst.addOperand(Info.OperandType == MCOI::OPERAND_REGISTER
                        ? MCOperand::createReg(Registers[I])
                        : MCOperand::createImm(0));
  unsigned Class = TII.get(Opcode).getSchedClass();
  while (Class && SM.getSchedClassDesc(Class)->isVariant())
    Class =
        ST.resolveVariantSchedClass(Class, &Inst, &TII, SM.getProcessorID());
  const MCSchedClassDesc *Desc = SM.getSchedClassDesc(Class);
  return Class && Desc->isValid() ? Desc : nullptr;
}

const MeasuredCost *findMeasured(unsigned Opcode, const X86Subtarget &ST) {
  // Sorted by name, which is the order of the opcodes, too.
  static constexpr MeasuredCost Znver4[] = {
#define COST(NAME, LATENCY, THROUGHPUT) {X86::NAME, LATENCY, THROUGHPUT},
#include "X86CostsZnver4.inc"
#undef COST
  };
  if (ST.getCPU() != "znver4")
    return nullptr;
  auto Compare = [](const MeasuredCost &A, unsigned B) { return A.Opcode < B; };
  assert(is_sorted(Znver4, [](const MeasuredCost &A, const MeasuredCost &B) {
    return A.Opcode < B.Opcode;
  }));
  const auto *It = lower_bound(Znver4, Opcode, Compare);
  return It != std::end(Znver4) && It->Opcode == Opcode ? It : nullptr;
}

int latencyCorrection(unsigned Opcode, const X86Subtarget &ST) {
  if (const X86FoldTableEntry *Entry = lookupUnfoldTable(Opcode);
      Entry && Entry->Flags & TB_FOLDED_LOAD)
    Opcode = Entry->DstOp;
  const MeasuredCost *Measured = findMeasured(Opcode, ST);
  const MCSchedClassDesc *Class = schedClassFor(Opcode, ST);
  return Measured && Measured->Latency && Class
             ? int(Measured->Latency) -
                   MCSchedModel::computeInstrLatency(ST, *Class)
             : 0;
}

unsigned operandLatency(const MachineInstr &MI, unsigned Def,
                        const MachineInstr *Use, unsigned UseOperand,
                        const TargetSchedModel &Model) {
  const int Latency = Model.computeOperandLatency(&MI, Def, Use, UseOperand);
  return std::max(
      0, Latency + latencyCorrection(MI.getOpcode(),
                                     MI.getMF()->getSubtarget<X86Subtarget>()));
}

unsigned surplusLoadLatency(const X86Subtarget &ST) {
  auto Latency = [&](unsigned Opcode) {
    const MCSchedClassDesc *Class = schedClassFor(Opcode, ST);
    return Class ? MCSchedModel::computeInstrLatency(ST, *Class) : 0;
  };
  const int Load = Latency(X86::PANDrm) - Latency(X86::PANDrr);
  return std::max(0, Latency(X86::MOVDQUrm) - Load);
}

ResourceModel::ResourceModel(const X86Subtarget &ST) : ST(ST) {
  Model.init(&ST);
}

void ResourceModel::add(const MCSchedClassDesc *Class, unsigned Times,
                        MutableArrayRef<unsigned> Total) const {
  if (!Class || !Class->isValid()) {
    addMicroOps(Times, Total);
    return;
  }
  addMicroOps(Class->NumMicroOps * Times, Total);
  for (const MCWriteProcResEntry &Entry : entries(Class))
    Total[Entry.ProcResourceIdx] += units(Entry) * Times;
}

void ResourceModel::correct(unsigned Opcode,
                            MutableArrayRef<unsigned> Total) const {
  auto Correct = [&](unsigned Other) {
    const MeasuredCost *Measured = findMeasured(Other, ST);
    const MCSchedClassDesc *Class = schedClassFor(Other, ST);
    if (!Measured || !Class)
      return;
    unsigned Most = 0;
    for (const MCWriteProcResEntry &Entry : entries(Class))
      Most = std::max(Most, units(Entry));
    // If it is faster, there are more units than LLVM knows, which does not
    // change what the whole group has to do. If it is slower, it needs all of
    // them for longer.
    const unsigned Wanted =
        divideNearest(Measured->Throughput * unitsPerCycle(), 100);
    for (const MCWriteProcResEntry &Entry : entries(Class)) {
      const unsigned Old = units(Entry);
      const unsigned New = Wanted < Most ? std::min(Old, Wanted)
                                         : divideNearest(Old * Wanted, Most);
      unsigned &T = Total[Entry.ProcResourceIdx];
      T = T + New - std::min(T + New, Old);
    }
  };
  const X86FoldTableEntry *Entry = lookupUnfoldTable(Opcode);
  if (!Entry || !(Entry->Flags & TB_FOLDED_LOAD)) {
    Correct(Opcode);
    return;
  }
  Correct(Entry->DstOp);
  const MCInstrDesc &Desc = ST.getInstrInfo()->get(Entry->DstOp);
  if (Desc.operands()[Entry->Flags & TB_INDEX_MASK].RegClass ==
      X86::VR512RegClassID)
    Correct(X86::VMOVDQU64Zrm);
}

/// Corrections for instructions where LLVM's numbers for Zen 3 do not match
/// what a Ryzen 7 5800X does. Of all register forms that we can emit for AVX2,
/// these are the only ones that are off by more than a tenth of a cycle. They
/// need as much as another instruction, once or twice.
///
/// In cycles for each instruction, if they are independent of each other:
///   VPERMQ, VPERMPD       1.0 in the model, 1.28 measured
///   VPERMD, VPERMPS       1.0 and 1.34
///   VPMOVZX to 256 bits   1.5 and 1.27, from memory 1.5 and 0.51
///   VBLENDPS, VMOVSS etc. 0.5 and 0.25
bool ResourceModel::addMeasured(unsigned Opcode,
                                MutableArrayRef<unsigned> Total) const {
  if (ST.getCPU() != "znver3")
    return false;
  auto AddAs = [&](unsigned Other, unsigned Times) {
    add(schedClassFor(Other, ST), Times, Total);
    return true;
  };
  switch (Opcode) {
  case X86::VPERMQYri:
  case X86::VPERMPDYri:
  case X86::VPERMDYrr:
  case X86::VPERMPSYrr:
  case X86::VPMOVZXBWYrr:
  case X86::VPMOVZXBDYrr:
  case X86::VPMOVZXBQYrr:
  case X86::VPMOVZXWDYrr:
  case X86::VPMOVZXWQYrr:
  case X86::VPMOVZXDQYrr:
    return AddAs(X86::VPUNPCKLBWYrr, 2);
  case X86::VPMOVZXBWYrm:
  case X86::VPMOVZXBDYrm:
  case X86::VPMOVZXBQYrm:
  case X86::VPMOVZXWDYrm:
  case X86::VPMOVZXWQYrm:
  case X86::VPMOVZXDQYrm:
    return AddAs(X86::VPUNPCKLBWYrm, 1);
  case X86::VBLENDPSrri:
  case X86::VBLENDPSYrri:
  case X86::VBLENDPDrri:
  case X86::VBLENDPDYrri:
  case X86::VMOVSSrr:
  case X86::VMOVSDrr:
    return AddAs(X86::VPBLENDDrri, 1);
  default:
    return false;
  }
}

void ResourceModel::add(unsigned Opcode,
                        MutableArrayRef<unsigned> Total) const {
  if (addMeasured(Opcode, Total))
    return;
  add(schedClassFor(Opcode, ST), 1, Total);
  correct(Opcode, Total);
}

void ResourceModel::add(const MachineInstr &MI,
                        MutableArrayRef<unsigned> Total) const {
  if (MI.isMetaInstruction() || MI.isTransient() ||
      addMeasured(MI.getOpcode(), Total))
    return;
  add(Model.hasInstrSchedModel() ? Model.resolveSchedClass(&MI) : nullptr, 1,
      Total);
  correct(MI.getOpcode(), Total);
}

double ResourceModel::throughput(unsigned Opcode) const {
  SmallVector<unsigned> Total(numResources(), 0);
  add(Opcode, Total);
  return double(*max_element(Total)) / unitsPerCycle();
}

/// Loads and stores of whole registers.
static bool isWholeMove(StringRef Name) {
  return (Name.starts_with("VMOVDQ") || Name.starts_with("VMOVAP") ||
          Name.starts_with("VMOVUP")) &&
         (Name.ends_with("rm") || Name.ends_with("mr"));
}

void printCosts(const MachineFunction &MF, raw_ostream &OS) {
  const X86Subtarget &ST = MF.getSubtarget<X86Subtarget>();
  const X86InstrInfo &TII = *ST.getInstrInfo();
  const ResourceModel Resources(ST);
  for (unsigned Opcode = 0; Opcode != X86::INSTRUCTION_LIST_END; ++Opcode)
    if (const MCSchedClassDesc *Class = schedClassFor(Opcode, ST);
        Class && !TII.get(Opcode).isPseudo() &&
        (isSupported(Opcode, ST) || isWholeMove(TII.getName(Opcode))))
      OS << TII.getName(Opcode) << ' ' << latencyFor(Opcode, ST) << ' '
         << format("%.2f", Resources.throughput(Opcode)) << '\n';
}

} // namespace superopt
