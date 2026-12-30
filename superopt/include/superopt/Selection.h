#ifndef SUPEROPT_SELECTION_H
#define SUPEROPT_SELECTION_H

#include "superopt/Dag.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/SmallVector.h"
#include <functional>

namespace superopt {

struct CostModel;

/// What a target can do with registers that have one bit for every element.
struct MaskModel {
  /// Whether the instruction for a node has a form that only changes some
  /// elements of this size. Null if the target has no such registers.
  std::function<bool(const Node &, unsigned ElementBytes)> CanMask = nullptr;
  /// Whether a shuffle takes another instruction that loads the positions.
  std::function<bool(const Node &)> NeedsPositions = nullptr;
  /// From vectors with this width to a mask, for a comparison or the signs.
  /// What only uses a mask is as fast as without one.
  std::function<unsigned(unsigned Width)> Latency = [](unsigned) { return 1u; };
  /// What that keeps busy, see CostModel::Usage.
  std::function<llvm::ArrayRef<unsigned>(unsigned Width)> Usage = nullptr;
  /// Inputs, by key, that are in a mask register, with the size of elements.
  llvm::DenseMap<uint32_t, unsigned> Inputs = {};
  /// For each root that is needed in a mask register, the size of elements, and
  /// 0 for all others. Empty if there are none.
  llvm::SmallVector<uint8_t> Roots = {};

  explicit operator bool() const { return bool(CanMask); }
};

/// Whether the instruction for \p N can have \p Operand, which has \p Width
/// bits, in memory. If that is a load that does not fill a vector register,
/// \p Bytes is what it reads, and 0 otherwise.
bool canHoldInMemory(const Node &N, uint32_t Operand, unsigned Width,
                     unsigned Bytes);

/// If the comparison \p N only asks whether A & B is zero, returns A and B.
/// That needs no register with zero, and includes the AND. \p NodeOf returns an
/// operand.
std::optional<std::pair<uint32_t, uint32_t>>
testedForZero(const Node &N, llvm::function_ref<const Node &(uint32_t)> NodeOf);

/// Which instructions compute some values. The costs count them, and the target
/// writes exactly these.
///
/// A mask is a vector of which all elements are ones or zero. The same value
/// can be needed in a vector register, in a mask register, or in both. Going
/// from the users to the operands shows what is needed, and what is not: a
/// comparison with zero needs no zero, for example.
///
/// Without mask registers, every value has its own instruction.
class Selection {
public:
  /// The signs of all elements of a value, or their opposite.
  struct Mask {
    uint32_t Value = 0;
    uint8_t ElementBytes = 0; // 0 for none
    bool IsInverted = false;

    bool operator==(const Mask &O) const {
      return Value == O.Value && ElementBytes == O.ElementBytes &&
             IsInverted == O.IsInverted;
    }
  };

  enum class VectorForm : uint8_t {
    Plain,     // the instruction for the node, if it needs one
    Broadcast, // of a number from a general purpose register
    Positions, // a permute, and a load of its positions
    Expand,    // from Where
    Select,    // IfSet where Where is set, and else IfClear or zero
  };
  /// How a value gets into a vector register, or a number into a general
  /// purpose one.
  struct Vector {
    VectorForm Form = VectorForm::Plain;
    bool IsNeeded = false;
    /// Whether it is a part of the Select that uses it.
    bool IsFolded = false;
    bool IsZeroing = false; // then IfClear does not matter
    bool HasPart = false;   // the instruction for IfSet
    Mask Where = {};
    uint32_t IfSet = 0, IfClear = 0;
  };

  enum class MaskForm : uint8_t {
    Compare, // the comparison Rhs, only where Lhs is set if that is a mask
    Logic,   // Lhs and Rhs with the operation of the node
    Unpack,  // Lhs, and Rhs behind it
    Same,    // as Lhs, in the same register
    Not,     // the opposite of Lhs
    Copy,    // of an input
    Signs,   // of the vector
  };
  /// How a value gets into a mask register.
  struct MaskStep {
    Mask Result;
    MaskForm Form;
    Mask Lhs = {}, Rhs = {};
  };

  /// \p Nodes are all that \p Roots need, operands first, with ids of any kind.
  Selection(llvm::ArrayRef<std::pair<uint32_t, const Node *>> Nodes,
            llvm::ArrayRef<uint32_t> Roots, const CostModel &Costs);
  Selection(const Dag &D, llvm::ArrayRef<NodeId> Roots, const CostModel &Costs);

  const Vector &vector(uint32_t Id) const { return at(Id).V; }
  /// Every step only needs earlier ones, or those of operands. Signs steps need
  /// the vector, and if that has the form Expand, it needs what is before them.
  llvm::ArrayRef<MaskStep> masks(uint32_t Id) const { return at(Id).Masks; }
  /// Whether anything needs the value as such.
  bool isNeeded(uint32_t Id) const {
    return at(Id).V.IsNeeded || !at(Id).Masks.empty();
  }
  /// The largest elements of which all bits are the same if the value comes
  /// from other masks or from comparisons, or else 0.
  unsigned maskBytes(uint32_t Id) const {
    return at(Id).IsNative ? at(Id).Bytes : 0;
  }

  /// Like CostModel::delay(), for the form that a value has. If it is needed in
  /// both kinds of registers, this is the slower one.
  unsigned delay(uint32_t Id, const CostModel &Costs) const;
  /// Whether a step reads vectors to get a mask, which has its own costs.
  bool makesMask(uint32_t Id) const;
  /// Whether it needs the instruction for the node, and not only as a part of
  /// another one.
  bool needsOwnInstruction(uint32_t Id) const;

  /// How many instructions this takes, without loads of inputs.
  unsigned numInstructions() const { return NumInstructions; }

private:
  struct Info {
    const Node *N;
    unsigned Bytes = 0;          // see uniformBytes()
    bool IsNative = false;       // from other masks or from comparisons
    bool IsBetterAsMask = false; // takes more in a vector register
    unsigned NumUses = 0;
    Vector V = {};
    llvm::SmallVector<MaskStep, 1> Masks = {};
  };

  const Info &at(uint32_t Id) const { return Infos[Index.find(Id)->second]; }
  Info &at(uint32_t Id) { return Infos[Index.find(Id)->second]; }

  void run(llvm::ArrayRef<uint32_t> Roots, const CostModel &Costs);
  void classify(Info &I, const MaskModel &Model);
  Vector choose(uint32_t Id, const Info &I, const MaskModel &Model) const;
  bool canFold(uint32_t Id, unsigned ElementBytes,
               const MaskModel &Model) const;
  bool canInvert(const Mask &M) const;
  void need(const Mask &M);
  void needFor(const Vector &V, const Info &I);
  bool needFor(const MaskStep &Step);
  void finish(Info &I);
  MaskStep makeMask(const Mask &M, const Info &I) const;

  llvm::SmallVector<std::pair<uint32_t, const Node *>, 0> Nodes;
  llvm::SmallVector<Info, 0> Infos; // like Nodes
  llvm::DenseMap<uint32_t, unsigned> Index;
  unsigned NumInstructions = 0;
};

} // namespace superopt

#endif
