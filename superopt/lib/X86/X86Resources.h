#ifndef SUPEROPT_LIB_X86_X86RESOURCES_H
#define SUPEROPT_LIB_X86_X86RESOURCES_H

#include "X86Subtarget.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/CodeGen/TargetSchedule.h"
#include "llvm/MC/MCSchedule.h"

namespace llvm {
class MachineInstr;
} // namespace llvm

namespace superopt {

/// The scheduling class of an instruction with different registers as operands,
/// or null if \p ST does not know it.
const llvm::MCSchedClassDesc *schedClassFor(unsigned Opcode,
                                            const llvm::X86Subtarget &ST);

/// What a CPU really does, for instructions where LLVM's numbers can be wrong.
/// Made by benchmarks/costs.py.
struct MeasuredCost {
  unsigned Opcode;
  /// From the slowest register operand to the result, or 0 if not known.
  uint8_t Latency;
  /// Hundredths of a cycle for each instruction, if they do not wait for each
  /// other.
  uint16_t Throughput;
};
/// Returns null if there is nothing better than the numbers of LLVM.
const MeasuredCost *findMeasured(unsigned Opcode, const llvm::X86Subtarget &ST);

/// What has to be added to LLVM's latency for an instruction. With an operand
/// in memory, it is the same as without.
int latencyCorrection(unsigned Opcode, const llvm::X86Subtarget &ST);

/// From when \p MI has its operands to when \p Use can read what operand
/// \p Def of it is. \p Use can be null.
unsigned operandLatency(const llvm::MachineInstr &MI, unsigned Def,
                        const llvm::MachineInstr *Use, unsigned UseOperand,
                        const llvm::TargetSchedModel &Model);

/// How many cycles too long a load takes in the scheduling model, compared with
/// loads that are a part of another instruction. On Zen 3, the model has the
/// same latency for VMOVDQU and VPAND from memory, but VPAND takes one more.
unsigned surplusLoadLatency(const llvm::X86Subtarget &ST);

/// Which parts of the CPU instructions keep busy, and for how long: the front
/// end, which comes first, and all execution units and groups of them. In units
/// that are the same for all, see CostModel::Usage.
///
/// The numbers come from the scheduling model of LLVM, except where it is wrong
/// for instructions that we choose from.
class ResourceModel {
public:
  explicit ResourceModel(const llvm::X86Subtarget &ST);

  unsigned unitsPerCycle() const { return Model.getLatencyFactor(); }
  /// The time that the front end needs to fill the buffer for out of order
  /// execution.
  unsigned bufferSize() const {
    return Model.getMicroOpBufferSize() * Model.getMicroOpFactor();
  }
  unsigned numResources() const { return Model.getNumProcResourceKinds(); }

  /// Adds what an instruction needs to \p Total, which has numResources()
  /// elements.
  void add(unsigned Opcode, llvm::MutableArrayRef<unsigned> Total) const;
  void add(const llvm::MachineInstr &MI,
           llvm::MutableArrayRef<unsigned> Total) const;
  /// In cycles for each instruction, if they do not wait for each other.
  double throughput(unsigned Opcode) const;
  /// Adds micro-operations that are not in the model.
  void addMicroOps(unsigned Number,
                   llvm::MutableArrayRef<unsigned> Total) const {
    Total.front() += Number * Model.getMicroOpFactor();
  }

private:
  void add(const llvm::MCSchedClassDesc *Class, unsigned Times,
           llvm::MutableArrayRef<unsigned> Total) const;
  /// Replaces the numbers of LLVM in \p Total, to which \p Opcode was just
  /// added, by measured ones.
  void correct(unsigned Opcode, llvm::MutableArrayRef<unsigned> Total) const;
  auto entries(const llvm::MCSchedClassDesc *Class) const {
    return llvm::make_range(ST.getWriteProcResBegin(Class),
                            ST.getWriteProcResEnd(Class));
  }
  unsigned units(const llvm::MCWriteProcResEntry &Entry) const {
    return (Entry.ReleaseAtCycle - Entry.AcquireAtCycle) *
           Model.getResourceFactor(Entry.ProcResourceIdx);
  }
  bool addMeasured(unsigned Opcode,
                   llvm::MutableArrayRef<unsigned> Total) const;

  const llvm::X86Subtarget &ST;
  llvm::TargetSchedModel Model;
};

} // namespace superopt

#endif
