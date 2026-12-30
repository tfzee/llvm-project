#ifndef SUPEROPT_FINALCODE_H
#define SUPEROPT_FINALCODE_H

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include <optional>

namespace llvm {
class LLVMContext;
class MachineBasicBlock;
class MachineFunction;
class MachineInstr;
class MachineModuleInfo;
class TargetMachine;
} // namespace llvm

namespace superopt {

/// Compiles a copy of \p MF to the end, and estimates the cycles for one call:
/// for each block, a time like Cost::Time plus what the front end needs. They
/// overlap, but how much depends on the code around a block, and spills hardly
/// show in the first one. In loops, it only looks at what keeps the CPU busy
/// and not at latency. Reloads are micro-operations of their own, also if they
/// are part of another instruction.
///
/// In large blocks that need more registers than there are, small changes can
/// make the scheduler and the register allocator take a different turn. Only
/// they can tell which one. \p IR is the module of \p MF as MIR text. Returns
/// nothing if the copy cannot be read.
std::optional<double> finalCost(const llvm::MachineFunction &MF,
                                const llvm::MachineModuleInfo &MMI,
                                llvm::TargetMachine &TM, llvm::StringRef IR,
                                llvm::LLVMContext &Context);

/// The instructions of a block at some point, to go back to them later. Must
/// not outlive the function.
class SavedBlock {
public:
  explicit SavedBlock(llvm::MachineBasicBlock &MBB);
  ~SavedBlock();
  SavedBlock(const SavedBlock &) = delete;
  SavedBlock &operator=(const SavedBlock &) = delete;

  void restore() const;

private:
  llvm::MachineBasicBlock &MBB;
  llvm::SmallVector<llvm::MachineInstr *, 0> Copies; // not in a block
};

} // namespace superopt

#endif
