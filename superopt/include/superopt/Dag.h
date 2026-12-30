#ifndef SUPEROPT_DAG_H
#define SUPEROPT_DAG_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/ErrorHandling.h"
#include <array>
#include <cstdint>
#include <optional>
#include <tuple>

namespace llvm {
class raw_ostream;
class StringRef;
} // namespace llvm

namespace superopt {

enum class Op : uint8_t {
  Input,
  Zero,
  Ones,
  Const, // any other constant, see Node::Mask
  And,
  Or,
  Xor,
  AndN, // ~Lhs & Rhs, the operand order of PANDN

  // Lhs with one element replaced by the low bits of Rhs. They only differ in
  // where Rhs is, which matters to the target.
  InsertScalar, // general purpose register
  InsertVector, // vector register

  // MOVD and MOVQ: a whole general purpose register, followed by zeros.
  ScalarToVector,
  // One element of a 128-bit register in a general purpose register, followed
  // by zeros. The result has 64 bits if the element does, and 32 otherwise.
  ExtractScalar,

  // Every element shifted by a fixed amount. Logical shifts by whole bytes are
  // shuffles instead.
  ShiftLeft,
  ShiftRight,
  ShiftRightSigned,
  // VPROL: bits that leave an element at the top come back at the bottom.
  RotateLeft,

  // PMOVSX: the lowest elements of a 128-bit register, with Amount bits each,
  // as larger ones with the same signed number.
  SignExtend,

  // On every element, without a carry between them.
  Add,
  Subtract, // Lhs - Rhs

  // Every element is all ones if the comparison is true, and zero otherwise.
  CompareEqual,
  CompareGreater,         // Lhs > Rhs, signed
  CompareGreaterUnsigned, // the same for unsigned numbers

  // Products of 16-bit elements: the low half, or the high one of a product of
  // unsigned or signed numbers. The low half also of 32-bit elements.
  MultiplyLow,
  MultiplyHigh,
  MultiplyHighSigned,
  // The sum of two neighbouring products, as an element of twice the size.
  // PMADDWD: signed 16-bit numbers. PMADDUBSW: unsigned bytes of Lhs times
  // signed bytes of Rhs, limited to the range of the result.
  MultiplyAddWords,
  MultiplyAddBytes,
  // PMULUDQ: the product of the lower halves of 8-byte elements, as unsigned
  // numbers. Nothing is lost.
  MultiplyHalves,

  // On every element, as unsigned numbers. The saturated ones return the
  // closest number that fits.
  MinUnsigned,
  MaxUnsigned,
  AddSaturated,
  SubtractSaturated,
  // The same for signed numbers.
  MinSigned,
  MaxSigned,
  // (Lhs + Rhs + 1) / 2, of unsigned numbers and without losing the carry.
  Average,
  // The saturated ones for signed numbers.
  AddSaturatedSigned,
  SubtractSaturatedSigned,
  // The absolute value of signed numbers, as an unsigned one.
  Absolute,
  // PSADBW: for 8-byte elements, the sum of the absolute differences of their
  // bytes, as unsigned numbers.
  SumOfDifferences,

  // Every element of Lhs shifted by the one of Rhs. Zero if that is too far.
  ShiftLeftVariable,
  ShiftRightVariable,

  // In every 16 bytes: the elements of Lhs and then those of Rhs, in half the
  // size. They are signed numbers, and become the closest one that fits, as a
  // signed or unsigned number.
  PackSigned,
  PackUnsigned,

  // The sign bit of every element, as the low bits of a 32-bit number.
  MoveMask,

  // A flag, as a number: whether Lhs & Rhs is zero, or ~Lhs & Rhs. If the node
  // has an element size, only the sign bits of the elements count.
  TestZero,
  TestCarry,

  // PSHUFB: Rhs has the position of every byte in the same 16 bytes of Lhs, or
  // a negative number for zero. If Rhs is constant, it is also a Shuffle, but
  // one that shows what the target needs.
  ShuffleBytes,

  // VPERMD and others: the low bits of every element of Rhs have the position
  // of an element of Lhs, anywhere in the register. Rhs is as for ShuffleBytes.
  PermuteElements,

  // Every element is the one of Rhs if the sign bit of the same element of
  // Third is set, and the one of Lhs otherwise. The operand order of VPBLENDVB.
  Blend,

  // VPTERNLOG: bit N of the table in Amount is the result where the bits of
  // Lhs, Rhs and Third are the number N, highest first.
  Ternary,

  // VPERMT2: like PermuteElements, but the positions in Rhs count the elements
  // of Lhs and then those of Third.
  PermuteTwo,

  // Every byte is a fixed byte of an operand or zero, see Node::Mask. The
  // operands may be wider or narrower than the result.
  Shuffle,
};

/// Whether the operation has operands. All have two, which are the same if it
/// only needs one, and some have a third one. See operands().
inline bool hasOperands(Op O) { return O >= Op::And; }
inline bool hasThird(Op O) { return O >= Op::Blend && O <= Op::PermuteTwo; }
inline bool isConstant(Op O) { return O >= Op::Zero && O <= Op::Const; }
/// Whether the operation treats all bits alike, and has at most two operands.
inline bool isBitwise(Op O) {
  return O == Op::Zero || O == Op::Ones || (O >= Op::And && O <= Op::AndN);
}
/// The same for any number of operands.
inline bool isLogic(Op O) { return isBitwise(O) || O == Op::Ternary; }
inline bool isInsert(Op O) {
  return O == Op::InsertScalar || O == Op::InsertVector;
}
inline bool isShift(Op O) { return O >= Op::ShiftLeft && O <= Op::RotateLeft; }
inline bool isArithmetic(Op O) { return O == Op::Add || O == Op::Subtract; }
inline bool isCompare(Op O) {
  return O >= Op::CompareEqual && O <= Op::CompareGreaterUnsigned;
}
inline bool isMultiply(Op O) {
  return O >= Op::MultiplyLow && O <= Op::MultiplyHalves;
}
inline bool isSignedMinMax(Op O) {
  return O == Op::MinSigned || O == Op::MaxSigned;
}
inline bool isMinMax(Op O) {
  return O == Op::MinUnsigned || O == Op::MaxUnsigned || isSignedMinMax(O);
}
inline bool isSaturated(Op O) {
  return O == Op::AddSaturated || O == Op::SubtractSaturated;
}
inline bool isSignedSaturated(Op O) {
  return O == Op::AddSaturatedSigned || O == Op::SubtractSaturatedSigned;
}
inline bool isVariableShift(Op O) {
  return O == Op::ShiftLeftVariable || O == Op::ShiftRightVariable;
}
/// Whether every element of the result depends on the same one of both
/// operands.
inline bool isElementwise(Op O) {
  return O >= Op::Add && O <= Op::ShiftRightVariable;
}
inline bool isPack(Op O) {
  return O == Op::PackSigned || O == Op::PackUnsigned;
}
/// Whether Rhs has the positions of what to take from Lhs.
inline bool hasPositions(Op O) {
  return O == Op::ShuffleBytes || O == Op::PermuteElements ||
         O == Op::PermuteTwo;
}
/// Whether the result is a flag and not in a register.
inline bool isTest(Op O) { return O == Op::TestZero || O == Op::TestCarry; }
/// Whether the operands are in vector registers, but the result is not.
inline bool leavesVectors(Op O) {
  return O == Op::MoveMask || O == Op::ExtractScalar || isTest(O);
}
/// Whether every byte of the result is zero or a fixed byte of an operand.
inline bool movesBytes(Op O) {
  return isInsert(O) || O == Op::ScalarToVector || O == Op::ExtractScalar ||
         O == Op::Shuffle;
}
inline bool isCommutative(Op O) {
  return O == Op::And || O == Op::Or || O == Op::Xor || O == Op::Add ||
         O == Op::CompareEqual || O == Op::TestZero || O == Op::MultiplyLow ||
         O == Op::MultiplyHigh || O == Op::MultiplyHighSigned ||
         O == Op::MultiplyAddWords || O == Op::MultiplyHalves || isMinMax(O) ||
         O == Op::AddSaturated || O == Op::AddSaturatedSigned ||
         O == Op::Average || O == Op::SumOfDifferences;
}

/// Semantics of the bitwise operations on 64 independent bits.
inline uint64_t evalWord(Op O, uint64_t Lhs, uint64_t Rhs) {
  switch (O) {
  case Op::And:
    return Lhs & Rhs;
  case Op::Or:
    return Lhs | Rhs;
  case Op::Xor:
    return Lhs ^ Rhs;
  case Op::AndN:
    return ~Lhs & Rhs;
  case Op::Input:
  case Op::Zero:
  case Op::Ones:
  case Op::Const:
  case Op::InsertScalar:
  case Op::InsertVector:
  case Op::ScalarToVector:
  case Op::ExtractScalar:
  case Op::ShiftLeft:
  case Op::ShiftRight:
  case Op::ShiftRightSigned:
  case Op::RotateLeft:
  case Op::SignExtend:
  case Op::Add:
  case Op::Subtract:
  case Op::CompareEqual:
  case Op::CompareGreater:
  case Op::CompareGreaterUnsigned:
  case Op::MultiplyLow:
  case Op::MultiplyHigh:
  case Op::MultiplyHighSigned:
  case Op::MultiplyAddWords:
  case Op::MultiplyAddBytes:
  case Op::MultiplyHalves:
  case Op::MinUnsigned:
  case Op::MaxUnsigned:
  case Op::AddSaturated:
  case Op::SubtractSaturated:
  case Op::MinSigned:
  case Op::MaxSigned:
  case Op::Average:
  case Op::AddSaturatedSigned:
  case Op::SubtractSaturatedSigned:
  case Op::Absolute:
  case Op::SumOfDifferences:
  case Op::ShiftLeftVariable:
  case Op::ShiftRightVariable:
  case Op::PackSigned:
  case Op::PackUnsigned:
  case Op::MoveMask:
  case Op::TestZero:
  case Op::TestCarry:
  case Op::ShuffleBytes:
  case Op::PermuteElements:
  case Op::Blend:
  case Op::Ternary:
  case Op::PermuteTwo:
  case Op::Shuffle:
    break;
  }
  llvm_unreachable("not a bitwise operation");
}

/// Semantics of a Ternary on 64 independent bits.
inline uint64_t evalTernary(uint8_t Table, uint64_t Lhs, uint64_t Rhs,
                            uint64_t Third) {
  uint64_t Result = 0;
  for (unsigned I = 0; I != 8; ++I)
    if (Table >> I & 1)
      Result |= (I & 4 ? Lhs : ~Lhs) & (I & 2 ? Rhs : ~Rhs) &
                (I & 1 ? Third : ~Third);
  return Result;
}
/// The tables that return one of the operands.
constexpr uint8_t TernaryOperands[] = {0xf0, 0xcc, 0xaa};
/// Whether the result for \p Table depends on an operand.
inline bool dependsOn(uint8_t Table, unsigned Operand) {
  return ((Table >> (4 >> Operand) ^ Table) & ~TernaryOperands[Operand] &
          0xff) != 0;
}

using NodeId = uint32_t;

constexpr unsigned MaxBytes = 64; // of a register

/// Where each byte of a result comes from: a byte of Lhs, FromRhs plus a byte
/// of Rhs, or ZeroByte. Entries beyond the width of the result are 0.
using ByteMask = std::array<uint8_t, MaxBytes>;
constexpr uint8_t FromRhs = MaxBytes;
constexpr uint8_t ZeroByte = 2 * MaxBytes;

/// The value of a register, lowest byte first. Bytes beyond its width are 0.
using ByteValue = std::array<uint8_t, MaxBytes>;

struct Node {
  Op Opcode;
  uint16_t Width; // bits
  uint32_t Lhs;   // operand node, or the key of an Input
  uint32_t Rhs;
  uint8_t ElementBytes = 0; // a power of two; not for bitwise operations and
                            // shuffles
  uint8_t Lane = 0;         // of an insert or extract: counted in elements
  uint8_t Amount = 0;       // of a shift: less than the bits of an element;
                            // or the table of a Ternary
  uint8_t SourceBytes = 0;  // of the operands if leavesVectors()
  ByteMask Mask = {};       // of a Shuffle, or the ByteValue of a Const
  uint32_t Third = 0;       // operand node if hasThird()

  unsigned firstByte() const { return unsigned(Lane) * ElementBytes; }
};

/// The operands of \p N, none if it is an input or a constant.
inline llvm::SmallVector<uint32_t, 3> operands(const Node &N) {
  if (!hasOperands(N.Opcode))
    return {};
  if (hasThird(N.Opcode))
    return {N.Lhs, N.Rhs, N.Third};
  return {N.Lhs, N.Rhs};
}

/// \p N with \p Map applied to every operand.
template <typename Function> Node mapOperands(Node N, Function Map) {
  if (!hasOperands(N.Opcode))
    return N;
  N.Lhs = Map(N.Lhs);
  N.Rhs = Map(N.Rhs);
  if (hasThird(N.Opcode))
    N.Third = Map(N.Third);
  return N;
}

/// Whether a product with \p Factor only has bits of the other number, or
/// zeros.
/// \p O is MultiplyLow, MultiplyHigh or MultiplyHighSigned.
bool productMovesBits(Op O, uint32_t Factor);
/// Where bit \p I of the product of an element and such a \p Factor comes from:
/// a bit of that element, or nothing for zero.
std::optional<unsigned> bitOfProduct(Op O, uint32_t Factor, unsigned I);

/// The node for a constant: Zero, Ones or Const.
Node constantNode(unsigned Width, const ByteValue &Value);
/// The value of such a node.
ByteValue constantValue(const Node &N);

/// Where the bytes come from, for an operation that movesBytes().
ByteMask byteSources(const Node &N);
/// The same for an operation that hasPositions(). FromRhs stands for Third.
ByteMask positionSources(const Node &N, const ByteValue &Positions);

/// Where the RotateLeft \p N takes bit \p I from.
inline unsigned rotateSource(const Node &N, unsigned I) {
  const unsigned Size = N.ElementBytes * 8, InElement = I % Size;
  return I - InElement + (InElement + Size - N.Amount) % Size;
}

/// Where the sign extension \p N takes bit \p I from.
inline unsigned signExtendSource(const Node &N, unsigned I) {
  const unsigned Size = N.ElementBytes * 8, Last = N.Amount - 1u;
  return I / Size * N.Amount + (I % Size < Last ? I % Size : Last);
}

/// How many bytes from the start of its operand \p N makes into larger numbers,
/// as PMOVZX and PMOVSX do, or 0 if it does anything else.
unsigned extendedBytes(const Node &N);

/// How an operation that hasPositions() computes one bit.
struct PositionedBit {
  /// The bits of Rhs that have the position, lowest first.
  llvm::SmallVector<unsigned, 4> Position;
  /// The bit of Rhs that selects zero instead.
  std::optional<unsigned> IsZero;
  /// The bit of Lhs for every position, or of Third if it is not less than the
  /// width.
  llvm::SmallVector<unsigned, 16> Sources;
};
PositionedBit positionedBit(const Node &N, unsigned I);

/// Which element of the operands is element \p I of the pack \p N.
struct PackedElement {
  bool IsRhs;
  unsigned Number;
};
inline PackedElement packedElement(const Node &N, unsigned I) {
  const unsigned PerOperand = 16 / N.ElementBytes; // in every 16 bytes
  return {I / PerOperand % 2 != 0,
          I / (2 * PerOperand) * PerOperand + I % PerOperand};
}

/// Whether \p O treats all 64-bit words of its operands alike. True for
/// bitwise and elementwise operations, shifts and blends.
inline bool isWordwise(Op O) {
  return (isBitwise(O) && hasOperands(O)) || isShift(O) || isElementwise(O) ||
         O == Op::Blend || O == Op::Ternary;
}
/// One 64-bit word of such an operation.
uint64_t evalElements(const Node &N, uint64_t Lhs, uint64_t Rhs,
                      uint64_t Third = 0);

/// Rewrites a shuffle so that equal ones are the same node: the first byte that
/// is not zero comes from Lhs, and Rhs is Lhs if only one operand is used.
void normalizeShuffle(Node &N);
/// The same for a Ternary: sorts the operands, and uses no operand that does
/// not matter.
void normalizeTernary(Node &N);

/// Whether \p N is the lower half of a register, which needs no instruction.
/// The same mask on an operand as narrow as the result is just the operand.
bool isLowHalf(const Node &N);

/// If the shuffle \p N only repeats the lowest element of its operand, the size
/// of that in bytes, or else 0.
unsigned repeatedBytes(const Node &N);

/// The largest elements of \p N, in bytes, of which all bits are the same in
/// any case, or 0. \p OfOperand returns that for its operands. Such a value can
/// be a mask, with one bit for each element.
unsigned uniformBytes(const Node &N,
                      llvm::function_ref<unsigned(uint32_t)> OfOperand);

/// A shuffle that puts elements in the same order, but in another size. If they
/// are masks, AVX-512 has a simple instruction for that, or needs none.
struct ResizedElements {
  uint8_t Bytes;       // of an element of the result
  uint8_t SourceBytes; // of the same element in the operand
  bool IsPair;         // first those of Lhs, and then as many of Rhs
};
/// Several sizes can fit. With \p Bytes, only returns one with such elements.
std::optional<ResizedElements> resizedElements(const Node &N,
                                               unsigned Bytes = 0);

/// Whether the shuffle \p N is only about registers with at most \p Bytes
/// bytes.
inline bool staysWithin(const Node &N, unsigned Bytes) {
  return N.Width <= Bytes * 8 && llvm::none_of(N.Mask, [&](uint8_t Source) {
           return Source != ZeroByte && Source % FromRhs >= Bytes;
         });
}

/// Whether computing \p N takes an instruction.
inline bool isInstruction(const Node &N) {
  return N.Opcode != Op::Input && !isLowHalf(N);
}

/// Hash-consing of nodes. A + B and B + A are equal. Containers keep the one
/// that came first: the order in the original code can matter for later passes,
/// because only one of the operands can come from memory.
struct NodeInfo {
  static unsigned getHashValue(const Node &N);
  static bool isEqual(const Node &A, const Node &B) {
    auto Key = [](const Node &N) {
      return std::tie(N.Opcode, N.Width, N.ElementBytes, N.Lane, N.Amount,
                      N.SourceBytes, N.Mask, N.Third);
    };
    return Key(A) == Key(B) &&
           ((A.Lhs == B.Lhs && A.Rhs == B.Rhs) ||
            (isCommutative(A.Opcode) && A.Lhs == B.Rhs && A.Rhs == B.Lhs));
  }
};

/// What is known about the bits of a value: which are always zero or one, and
/// which are always the same as others.
struct BitFacts {
  static constexpr uint16_t Zero = 0x7ffe, One = 0x7fff;
  /// For every bit, the first one that is the same, or Zero or One.
  std::array<uint16_t, MaxBytes * 8> Same;

  BitFacts(); // nothing is known
  bool isNothing() const { return *this == BitFacts(); }
  bool operator==(const BitFacts &O) const { return Same == O.Same; }

  /// Whether \p Number bits from \p First on are all the same.
  bool areSame(unsigned First, unsigned Number) const;
  /// Whether they are all zero.
  bool areZero(unsigned First, unsigned Number) const;
};
/// What is true for a mask: all bits of an element are the same.
BitFacts uniformFacts(unsigned Width, unsigned ElementBytes);
/// What follows if both are true.
BitFacts combineFacts(const BitFacts &A, const BitFacts &B);
/// What is true if at least one of them is.
BitFacts commonFacts(const BitFacts &A, const BitFacts &B);

/// Hash-consed expression DAG. Operands always have smaller ids than their
/// users, so ascending id order is a topological order.
class Dag {
public:
  NodeId input(uint32_t Key, unsigned Width) {
    return get({Op::Input, static_cast<uint16_t>(Width), Key, 0});
  }
  NodeId constant(Op O, unsigned Width) {
    assert((O == Op::Zero || O == Op::Ones) && "needs a value");
    return get({O, static_cast<uint16_t>(Width), 0, 0});
  }
  NodeId constant(unsigned Width, const ByteValue &Value) {
    return get(constantNode(Width, Value));
  }
  /// A bitwise operation.
  NodeId binary(Op O, NodeId Lhs, NodeId Rhs);
  /// An elementwise operation or a pack, which has the size of the operands'
  /// elements. An operation with one operand gets it twice.
  NodeId arithmetic(Op O, unsigned ElementBytes, NodeId Lhs, NodeId Rhs);
  NodeId moveMask(unsigned ElementBytes, NodeId Value);
  /// \p ElementBytes is 0 if all bits count.
  NodeId test(Op O, unsigned ElementBytes, NodeId Lhs, NodeId Rhs);
  NodeId insert(Op O, NodeId Vector, NodeId Element, unsigned ElementBytes,
                unsigned Lane);
  /// \p Value is a general purpose register.
  NodeId scalarToVector(NodeId Value);
  NodeId extract(unsigned ElementBytes, unsigned Lane, NodeId Vector);
  /// \p Amount can be anything, as for the instructions. Returns a simpler node
  /// if there is one.
  NodeId shift(Op O, unsigned ElementBytes, unsigned Amount, NodeId Value);
  /// From numbers with \p FromBits to \p Width bits with \p ElementBytes each.
  NodeId signExtend(unsigned Width, unsigned ElementBytes, unsigned FromBits,
                    NodeId Value);
  NodeId shuffleBytes(NodeId Value, NodeId Positions);
  NodeId permuteElements(NodeId Value, NodeId Positions,
                         unsigned ElementBytes = 4);
  NodeId permuteTwo(unsigned ElementBytes, NodeId First, NodeId Positions,
                    NodeId Second);
  /// Returns a simpler node if there is one.
  NodeId ternary(uint8_t Table, NodeId A, NodeId B, NodeId C);
  NodeId blend(unsigned ElementBytes, NodeId IfClear, NodeId IfSet,
               NodeId Selector);
  /// Returns an operand or a zero if that is all the shuffle computes.
  NodeId shuffle(unsigned Width, const ByteMask &Mask, NodeId Lhs, NodeId Rhs);
  /// A node like \p N, which may be from another Dag. \p Lhs and \p Rhs are its
  /// operands in this one, and ignored if it has none. Not if hasThird().
  NodeId withOperands(Node N, NodeId Lhs, NodeId Rhs);
  /// The same for any number of operands: \p Map returns the node in this Dag
  /// for each of them.
  NodeId withOperands(const Node &N, llvm::function_ref<NodeId(uint32_t)> Map);

  /// Assumes \p Facts about the input \p Key from now on. evaluate() makes them
  /// true for any values, and proofs can rely on them.
  void assume(uint32_t Key, const BitFacts &Facts);
  /// What is assumed about the input \p Key, or null if nothing is.
  const BitFacts *facts(uint32_t Key) const {
    auto It = Facts.find(Key);
    return It == Facts.end() ? nullptr : &It->second;
  }
  void copyFacts(const Dag &From) { Facts = From.Facts; }

  /// Remembers that the input \p Key has the value \p Definition, which was
  /// computed before. Nothing relies on that unless it asks for it.
  void define(uint32_t Key, NodeId Definition) {
    Definitions[Key] = Definition;
  }
  std::optional<NodeId> definition(uint32_t Key) const {
    auto It = Definitions.find(Key);
    return It == Definitions.end() ? std::nullopt : std::optional(It->second);
  }
  bool hasDefinitions() const { return !Definitions.empty(); }
  /// \p Values with the definitions of all inputs in their place.
  llvm::SmallVector<NodeId> expandInputs(llvm::ArrayRef<NodeId> Values);

  const Node &operator[](NodeId Id) const { return Nodes[Id]; }
  /// Ids are below this bound.
  size_t size() const { return Nodes.size(); }

  /// All nodes that \p Root depends on, itself included, in topological order.
  llvm::SmallVector<NodeId> reachable(NodeId Root) const;

private:
  NodeId get(Node N);

  llvm::SmallVector<Node> Nodes;
  llvm::DenseMap<Node, NodeId, NodeInfo> Ids;
  llvm::DenseMap<uint32_t, BitFacts> Facts;     // by input key
  llvm::DenseMap<uint32_t, NodeId> Definitions; // the same
};

/// Evaluates \p Root on \p Words 64-bit words. \p Input returns word I of the
/// input with the given key. Unless all operations are bitwise, the words have
/// to be the contents of a register as wide as the widest value, lowest first.
/// Words beyond the width of a value are meaningless.
llvm::SmallVector<uint64_t>
evaluate(const Dag &D, NodeId Root, unsigned Words,
         llvm::function_ref<uint64_t(uint32_t Key, unsigned I)> Input);

/// The same for several nodes at once: \p Order has them and everything they
/// depend on, sorted. The values follow each other in the result.
llvm::SmallVector<uint64_t, 0>
evaluateAll(const Dag &D, llvm::ArrayRef<NodeId> Order, unsigned Words,
            llvm::function_ref<uint64_t(uint32_t Key, unsigned I)> Input);

/// The value of \p Root if it does not depend on any input.
std::optional<ByteValue> evaluateConstant(const Dag &D, NodeId Root);

/// Prints \p Root as a formula. Inputs are letters.
void print(llvm::raw_ostream &OS, const Dag &D, NodeId Root);

/// Reads what print() writes, if all values are \p Width bits wide, except for
/// a final move-mask or test. Letters are inputs, by their position in the
/// alphabet. Returns nothing if there is anything else in it.
std::optional<NodeId> parse(Dag &D, llvm::StringRef Formula, unsigned Width);

} // namespace superopt

#endif
