#ifndef SUPEROPT_X86BLOCK_H
#define SUPEROPT_X86BLOCK_H

#include "superopt/Dag.h"
#include "superopt/Optimize.h"
#include "superopt/Window.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/CodeGen/Register.h"

namespace llvm {
class MachineBasicBlock;
class MachineFunction;
class MachineInstr;
class MachineRegisterInfo;
} // namespace llvm

namespace superopt {

/// The instructions of one SSA basic block that the DAG models. All other
/// instructions stay in place; the registers they define are inputs.
struct X86Block {
  /// A modelled value that something outside the model still reads. Tests have
  /// their result in EFLAGS, so they stay in place.
  struct Root {
    llvm::MachineInstr *Def;
    llvm::Register Reg;
    NodeId Value;
    NodeId Old; // what Def computes
    /// The size of the elements if Reg is a mask register, or else 0.
    unsigned MaskBytes = 0;

    bool isFlag() const { return Reg.isPhysical(); }
  };

  /// A mask, as a vector with elements that are all ones or zero.
  struct MaskValue {
    NodeId Value;
    unsigned ElementBytes;
  };

  llvm::SmallVector<llvm::MachineInstr *> Modelled; // in program order
  llvm::SmallVector<Root> Roots;                    // in program order
  llvm::DenseMap<llvm::Register, NodeId> Values;    // defined by Modelled
  /// Mask registers, of this block and those that it reads.
  llvm::DenseMap<llvm::Register, MaskValue> Masks;
  /// Values of new code that the original code computed in another way, with
  /// the value it had there. exportBlock puts them in the same place.
  llvm::DenseMap<NodeId, NodeId> Originals;
  /// Constants that an earlier block loaded.
  llvm::DenseMap<NodeId, llvm::Register> Available;
  /// Instructions of this block that load a constant and nothing else.
  llvm::DenseMap<NodeId, llvm::MachineInstr *> Loads;
  /// 256-bit registers of this block with an undefined upper half, and the
  /// value of the lower one.
  llvm::DenseMap<llvm::Register, NodeId> Widened;
  /// Values with undefined bits for which we assume something: 0 in constants,
  /// and the bits of another register in numbers that do not fill one. Other
  /// passes may pick something else.
  llvm::DenseSet<NodeId> Undefined;
};

/// An instruction with an operand in memory, as two: \p Load and one like \p
/// Original that reads the register.
struct UnfoldedLoad {
  llvm::MachineInstr *Original; // not in the block anymore
  llvm::MachineInstr *Load;
  llvm::MachineInstr *User;
  /// That Load reads, or 0 if it fills a vector register. It can also load to a
  /// general purpose register.
  unsigned Bytes = 0;
  /// Whether Load is a constant. Then it is a part of the model like others,
  /// and exportBlock replaces it.
  bool IsConstant = false;
};

/// Splits instructions so that the model covers them. The loads do not move.
llvm::SmallVector<UnfoldedLoad> unfoldLoads(llvm::MachineBasicBlock &MBB);

/// Undoes unfoldLoads, if the block did not change since then.
void restoreLoads(llvm::MachineBasicBlock &MBB,
                  llvm::ArrayRef<UnfoldedLoad> Loads);

/// Makes loads a part of the instruction that uses them, if there is only one
/// and nothing in between can write to memory. For after exportBlock.
void foldLoads(llvm::MachineBasicBlock &MBB,
               llvm::ArrayRef<UnfoldedLoad> Loads);

/// Replaces loads of neighbouring parts of memory that are made into larger
/// numbers by one load and shuffles. That is only better if the large numbers
/// turn out to be unnecessary.
bool mergeLoads(llvm::MachineBasicBlock &MBB);
/// Whether mergeLoads() would do anything.
bool canMergeLoads(llvm::MachineBasicBlock &MBB);

/// What the result of an instruction always looks like, if that is anything and
/// the model does not cover the instruction itself.
std::optional<BitFacts> instructionFacts(const llvm::MachineInstr &MI,
                                         const llvm::MachineRegisterInfo &MRI);

/// Inputs are keyed by virtual register, so blocks imported into the same Dag
/// before and after a rewrite can be compared directly. \p D gets the
/// instructionFacts() of inputs.
X86Block importBlock(llvm::MachineBasicBlock &MBB, Dag &D);

/// What is known in one block about values of all others.
class FunctionFacts {
public:
  /// Looks at all blocks of \p MF. They can change later, as long as no
  /// register gets another value.
  explicit FunctionFacts(llvm::MachineFunction &MF);
  ~FunctionFacts();

  /// Adds what is true for the inputs of \p D, and how blocks before \p MBB
  /// computed them. Call it again when \p D has new inputs.
  void addTo(Dag &D, const llvm::MachineBasicBlock &MBB) const;

private:
  struct BlockValues;
  std::vector<std::unique_ptr<BlockValues>> Blocks; // operands first
  /// Which block computes a register, and with which node.
  llvm::DenseMap<llvm::Register, std::pair<const BlockValues *, NodeId>>
      Definitions;
  llvm::DenseMap<llvm::Register, BitFacts> Facts;
};

/// \p Values, but shows what the lower halves of Block.Widened are where the
/// values have those registers as inputs. To compare blocks that use different
/// parts of them.
llvm::SmallVector<NodeId> expandWidened(const X86Block &Block, Dag &D,
                                        llvm::ArrayRef<NodeId> Values);

/// The value of \p Reg if \p Block computes it, or if it is a copy of such a
/// value or a number.
std::optional<NodeId> findValue(const X86Block &Block, llvm::Register Reg,
                                const llvm::MachineRegisterInfo &MRI, Dag &D);

/// The value of the mask register \p Reg for elements like those of \p Like, or
/// nothing if \p Block does not know all of them.
std::optional<NodeId> findMask(const X86Block &Block, llvm::Register Reg,
                               const X86Block::MaskValue &Like, Dag &D);

/// A vector instruction that the model does not cover.
struct MissedInstruction {
  unsigned Opcode;
  llvm::StringRef Reason;
  /// Whether it exchanges values with code that the model covers. Then
  /// supporting it would make larger pieces of code available.
  bool IsNeighbour;
};

/// What a block consists of, by instructions that take time.
struct Coverage {
  unsigned Scalar = 0;
  unsigned Moves = 0; // loads, stores and copies of whole vectors
  unsigned Modelled = 0;
  llvm::SmallVector<MissedInstruction> Missed;
  /// Values that modelled code reads and that another block computes with
  /// instructions that we support, too.
  unsigned FromOtherBlocks = 0;
};
/// \p Loads count as a part of the instructions that they came from.
Coverage coverage(const llvm::MachineBasicBlock &MBB, const X86Block &Block,
                  llvm::ArrayRef<UnfoldedLoad> Loads);

/// Whether the subtarget of \p MF has an instruction for a non-input node.
bool canEmit(const Node &N, const llvm::MachineFunction &MF);

/// All instructions that move bytes to fixed places on the subtarget of \p MF.
std::vector<ShuffleInstruction>
shuffleInstructions(const llvm::MachineFunction &MF);

/// All operations on elements that the subtarget of \p MF has, except for fixed
/// shifts. The operands do not matter.
std::vector<Node> elementInstructions(const llvm::MachineFunction &MF);

/// Whether \p Block computes a shuffle with a slower instruction than
/// exportBlock would pick. Costs do not show that: they are those of the
/// instructions that exportBlock picks.
bool hasSlowShuffles(const llvm::MachineFunction &MF, const X86Block &Block,
                     const Dag &D);

/// A loop that a block is a part of. It must be reducible.
struct LoopAround {
  /// In an order where operands come first, except for those of the header.
  llvm::SmallVector<const llvm::MachineBasicBlock *> Blocks;
  const llvm::MachineBasicBlock *Header;
};

/// Latencies and execution units from the scheduling model of the subtarget,
/// and when the inputs of \p Block are ready. Values from other blocks,
/// including earlier iterations of a loop, are ready at cycle 0:
/// CostModel::InLoop has what one iteration waits for in the one before. If
/// that is what limits the loop, those values are ready later than all others.
/// Loads are assumed to hit the cache and not to wait for earlier stores.
///
/// Inputs can depend on roots. Their times are those of the current code, which
/// is safe as long as no root gets later. The exception are roots that can
/// wait, see below, and what depends on them can wait as well.
///
/// \p Others are blocks that run whenever \p MBB does. \p Around is null if the
/// block is not in a loop.
CostModel costModel(const llvm::MachineBasicBlock &MBB, const X86Block &Block,
                    const Dag &D,
                    llvm::ArrayRef<const llvm::MachineBasicBlock *> Others,
                    const LoopAround *Around);

/// For each root of \p Block, a part of a loop, whether it can be ready later
/// as long as that does not make iterations take longer. Flags and what they
/// are computed from cannot: a branch may depend on them. Values that go
/// through memory are not considered.
llvm::SmallVector<bool> rootsThatCanWait(
    const X86Block &Block, const llvm::MachineRegisterInfo &MRI,
    llvm::function_ref<bool(const llvm::MachineBasicBlock &)> IsInLoop);

/// Whether exportBlock can compute \p Values, one for each root of \p Block.
/// It cannot if the subtarget lacks an instruction, or if a root would need an
/// input that is defined after it.
bool canExport(const llvm::MachineBasicBlock &MBB, const X86Block &Block,
               const Dag &D, llvm::ArrayRef<NodeId> Values);

/// Estimates how often the code from exportBlock accesses the stack because
/// there are not enough vector registers. \p Values has one value for each root
/// of \p Block. With \p ConstantsBeforeLoop, constants stay in a register from
/// one iteration to the next.
unsigned countSpills(const llvm::MachineBasicBlock &MBB, const X86Block &Block,
                     const Dag &D, llvm::ArrayRef<NodeId> Values,
                     bool ConstantsBeforeLoop);

/// Replaces the modelled instructions by code computing the root values. The
/// instructions for values that do not change stay as they are, unless there is
/// a faster one.
/// Returns false and changes nothing if canExport rejects them.
bool exportBlock(llvm::MachineBasicBlock &MBB, const X86Block &Block,
                 const Dag &D);

/// Writes what superopt knows about the speed of each instruction that it
/// supports: name, latency and cycles for each if they are independent. Those
/// with memory operands are as fast as without, plus the load.
void printCosts(const llvm::MachineFunction &MF, llvm::raw_ostream &OS);

/// New code can show more of how the inputs of \p Old and \p New are computed,
/// because \p After only reads what it knows. Other blocks and instructions
/// that we did not change still see the same values, so this is true for both.
void defineReadInputs(Dag &D, const X86Block &After,
                      const llvm::MachineRegisterInfo &MRI,
                      llvm::ArrayRef<NodeId> Old, llvm::ArrayRef<NodeId> New);

} // namespace superopt

#endif
