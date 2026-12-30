#include "superopt/Dag.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/Hashing.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/Sequence.h"
#include "llvm/ADT/SmallVectorExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/raw_ostream.h"

using namespace llvm;

namespace superopt {

Node constantNode(unsigned Width, const ByteValue &Value) {
  Node N{Op::Const, static_cast<uint16_t>(Width), 0, 0};
  const ArrayRef<uint8_t> Bytes = ArrayRef(Value).take_front(Width / 8);
  if (all_equal(Bytes) && (Bytes[0] == 0 || Bytes[0] == 0xff))
    N.Opcode = Bytes[0] ? Op::Ones : Op::Zero;
  else
    copy(Bytes, N.Mask.begin());
  return N;
}

ByteValue constantValue(const Node &N) {
  assert(isConstant(N.Opcode) && "not a constant");
  ByteValue Value = N.Mask;
  if (N.Opcode == Op::Ones)
    std::fill_n(Value.begin(), N.Width / 8, 0xff);
  return Value;
}

ByteMask byteSources(const Node &N) {
  assert(movesBytes(N.Opcode) && "bytes have no fixed source");
  if (N.Opcode == Op::Shuffle)
    return N.Mask;
  ByteMask Mask = {};
  if (N.Opcode == Op::ScalarToVector || N.Opcode == Op::ExtractScalar) {
    for (unsigned Byte = 0; Byte != N.Width / 8u; ++Byte)
      Mask[Byte] = Byte < N.ElementBytes ? N.firstByte() + Byte : ZeroByte;
    return Mask;
  }
  for (unsigned Byte = 0; Byte != N.Width / 8u; ++Byte)
    Mask[Byte] = Byte;
  for (unsigned I = 0; I != N.ElementBytes; ++I)
    Mask[N.firstByte() + I] = FromRhs + I;
  return Mask;
}

void normalizeShuffle(Node &N) {
  assert(N.Opcode == Op::Shuffle && "not a shuffle");
  MutableArrayRef<uint8_t> Mask(N.Mask.data(), N.Width / 8);
  if (N.Lhs == N.Rhs)
    for (uint8_t &Source : Mask)
      if (Source != ZeroByte)
        Source %= FromRhs;
  auto *First = find_if(Mask, [](uint8_t S) { return S != ZeroByte; });
  if (First != Mask.end() && *First >= FromRhs) {
    std::swap(N.Lhs, N.Rhs);
    for (uint8_t &Source : Mask)
      if (Source != ZeroByte)
        Source ^= FromRhs;
  }
  if (none_of(Mask, [](uint8_t S) { return S != ZeroByte && S >= FromRhs; }))
    N.Rhs = N.Lhs;
}

void normalizeTernary(Node &N) {
  assert(N.Opcode == Op::Ternary && "not a ternary operation");
  uint32_t Operands[] = {N.Lhs, N.Rhs, N.Third};
  for (unsigned I = 0; I != 3; ++I)
    if (!dependsOn(N.Amount, I))
      for (unsigned Other = 0; Other != 3; ++Other)
        if (dependsOn(N.Amount, Other)) {
          Operands[I] = Operands[Other];
          break;
        }
  // The table for sorted operands. Where equal ones would have different bits,
  // it says the same as for the first of them.
  uint32_t Sorted[] = {Operands[0], Operands[1], Operands[2]};
  sort(Sorted);
  uint8_t Table = 0;
  for (unsigned Row = 0; Row != 8; ++Row) {
    unsigned OldRow = 0;
    for (unsigned I = 0; I != 3; ++I) {
      const unsigned At = find(Sorted, Operands[I]) - Sorted;
      OldRow |= (Row >> (2 - At) & 1) << (2 - I);
    }
    Table |= (N.Amount >> OldRow & 1) << Row;
  }
  N.Amount = Table;
  N.Lhs = Sorted[0];
  N.Rhs = Sorted[1];
  N.Third = Sorted[2];
}

unsigned repeatedBytes(const Node &N) {
  if (N.Opcode != Op::Shuffle || N.Lhs != N.Rhs)
    return 0;
  const auto Mask = ArrayRef(N.Mask).take_front(N.Width / 8);
  for (unsigned Size : {1, 2, 4, 8})
    if (all_of(enumerate(Mask),
               [&](auto Byte) { return Byte.value() == Byte.index() % Size; }))
      return Size;
  return 0;
}

bool isLowHalf(const Node &N) {
  return N.Opcode == Op::Shuffle && N.Width >= 128 &&
         all_of(seq(N.Width / 8u),
                [&](unsigned Byte) { return N.Mask[Byte] == Byte; });
}

unsigned uniformBytes(const Node &N,
                      function_ref<unsigned(uint32_t)> OfOperand) {
  auto Uniform = [&](function_ref<unsigned(unsigned)> KeyOf) {
    for (unsigned Bytes : {8, 4, 2})
      if (all_of(seq(N.Width / 8u), [&](unsigned Byte) {
            return KeyOf(Byte) == KeyOf(Byte / Bytes * Bytes);
          }))
        return Bytes;
    return 1u;
  };
  switch (N.Opcode) {
  case Op::Zero:
  case Op::Ones:
    return 8;
  case Op::Const:
    if (any_of(ArrayRef(N.Mask).take_front(N.Width / 8),
               [](uint8_t Byte) { return Byte && Byte != 0xff; }))
      return 0;
    return Uniform([&](unsigned Byte) { return N.Mask[Byte]; });
  case Op::CompareEqual:
  case Op::CompareGreater:
  case Op::CompareGreaterUnsigned:
    return N.ElementBytes;
  case Op::And:
  case Op::Or:
  case Op::Xor:
  case Op::AndN:
    return std::min(OfOperand(N.Lhs), OfOperand(N.Rhs));
  case Op::Shuffle: {
    const unsigned L = OfOperand(N.Lhs), R = OfOperand(N.Rhs);
    if (!L || !R)
      return 0;
    return Uniform([&](unsigned Byte) -> unsigned {
      const unsigned From = N.Mask[Byte];
      if (From == ZeroByte)
        return From;
      const unsigned Size = From < FromRhs ? L : R;
      return From / FromRhs * FromRhs + From % FromRhs / Size * Size;
    });
  }
  default:
    return 0;
  }
}

std::optional<ResizedElements> resizedElements(const Node &N,
                                               unsigned ElementBytes) {
  if (N.Opcode != Op::Shuffle)
    return std::nullopt;
  const unsigned Bytes = N.Width / 8;
  for (bool IsPair : {false, true})
    for (uint8_t Size : {8, 4, 2, 1})
      for (uint8_t SourceSize : {8, 4, 2, 1}) {
        const unsigned PerSource = Bytes / Size / (IsPair ? 2 : 1);
        if ((ElementBytes && Size != ElementBytes) || Size == SourceSize ||
            IsPair == (N.Lhs == N.Rhs) || PerSource * SourceSize > MaxBytes)
          continue;
        if (all_of(seq(Bytes), [&](unsigned Byte) {
              const unsigned Element = Byte / Size, From = N.Mask[Byte];
              return From != ZeroByte &&
                     From / FromRhs == Element / PerSource &&
                     From % FromRhs / SourceSize == Element % PerSource;
            }))
          return ResizedElements{Size, SourceSize, IsPair};
      }
  return std::nullopt;
}

unsigned NodeInfo::getHashValue(const Node &N) {
  auto [Lhs, Rhs] = std::pair(N.Lhs, N.Rhs);
  if (isCommutative(N.Opcode) && Lhs > Rhs)
    std::swap(Lhs, Rhs);
  hash_code Hash =
      hash_combine(unsigned(N.Opcode), N.Width, Lhs, Rhs, N.ElementBytes,
                   N.Lane, N.Amount, N.SourceBytes, N.Third);
  if (N.Opcode == Op::Shuffle || N.Opcode == Op::Const)
    Hash = hash_combine(Hash, hash_combine_range(N.Mask));
  return static_cast<unsigned>(size_t(Hash));
}

NodeId Dag::get(Node N) {
  auto [It, Inserted] = Ids.try_emplace(N, Nodes.size());
  if (Inserted)
    Nodes.push_back(N);
  return It->second;
}

NodeId Dag::binary(Op O, NodeId Lhs, NodeId Rhs) {
  assert(hasOperands(O) && isBitwise(O) && "not a bitwise operation");
  assert(Nodes[Lhs].Width == Nodes[Rhs].Width && "operand widths differ");
  return get({O, Nodes[Lhs].Width, Lhs, Rhs});
}

NodeId Dag::arithmetic(Op O, unsigned ElementBytes, NodeId Lhs, NodeId Rhs) {
  assert((isElementwise(O) || isPack(O)) && "not an elementwise operation");
  assert((!isPack(O) || ElementBytes == 2 || ElementBytes == 4) &&
         "no such pack");
  assert((!isMultiply(O) ||
          ElementBytes == (O == Op::MultiplyAddWords ? 4
                           : O == Op::MultiplyHalves ? 8
                                                     : 2) ||
          (O == Op::MultiplyLow && ElementBytes == 4)) &&
         "no such multiplication");
  assert((O != Op::SumOfDifferences || ElementBytes == 8) && "no such sum");
  if (O == Op::Absolute)
    Rhs = Lhs;
  assert(Nodes[Lhs].Width == Nodes[Rhs].Width && "operand widths differ");
  return get(
      {O, Nodes[Lhs].Width, Lhs, Rhs, static_cast<uint8_t>(ElementBytes)});
}

NodeId Dag::moveMask(unsigned ElementBytes, NodeId Value) {
  assert(Nodes[Value].Width <= 32 * ElementBytes * 8 && "too many elements");
  Node N{Op::MoveMask, 32, Value, Value};
  N.ElementBytes = ElementBytes;
  N.SourceBytes = Nodes[Value].Width / 8;
  return get(N);
}

NodeId Dag::test(Op O, unsigned ElementBytes, NodeId Lhs, NodeId Rhs) {
  assert(isTest(O) && "not a test");
  assert(Nodes[Lhs].Width == Nodes[Rhs].Width && "operand widths differ");
  Node N{O, 8, Lhs, Rhs};
  N.ElementBytes = ElementBytes;
  N.SourceBytes = Nodes[Lhs].Width / 8;
  return get(N);
}

NodeId Dag::insert(Op O, NodeId Vector, NodeId Element, unsigned ElementBytes,
                   unsigned Lane) {
  assert(isInsert(O) && "not an insert");
  assert(isPowerOf2_32(ElementBytes) && "elements would overlap words");
  assert(ElementBytes * 8 <= Nodes[Element].Width && "element is too small");
  assert((Lane + 1) * ElementBytes * 8 <= Nodes[Vector].Width &&
         "no such lane");
  return get({O, Nodes[Vector].Width, Vector, Element,
              static_cast<uint8_t>(ElementBytes), static_cast<uint8_t>(Lane)});
}

NodeId Dag::scalarToVector(NodeId Value) {
  const unsigned Width = Nodes[Value].Width;
  assert((Width == 32 || Width == 64) && "not a general purpose register");
  return get(
      {Op::ScalarToVector, 128, Value, Value, static_cast<uint8_t>(Width / 8)});
}

NodeId Dag::extract(unsigned ElementBytes, unsigned Lane, NodeId Vector) {
  assert(Nodes[Vector].Width == 128 && "only for narrow registers");
  assert(isPowerOf2_32(ElementBytes) && ElementBytes <= 8 &&
         (Lane + 1) * ElementBytes <= 16 && "no such element");
  Node N{Op::ExtractScalar,
         static_cast<uint16_t>(ElementBytes == 8 ? 64 : 32),
         Vector,
         Vector,
         static_cast<uint8_t>(ElementBytes),
         static_cast<uint8_t>(Lane)};
  N.SourceBytes = 16;
  return get(N);
}

NodeId Dag::shift(Op O, unsigned ElementBytes, unsigned Amount, NodeId Value) {
  assert(isShift(O) && "not a shift");
  const unsigned Width = Nodes[Value].Width;
  const unsigned Bits = ElementBytes * 8;
  if (O == Op::RotateLeft)
    Amount %= Bits;
  if (Amount >= Bits) {
    if (O != Op::ShiftRightSigned)
      return constant(Op::Zero, Width);
    Amount = Bits - 1;
  }
  if (Amount == 0)
    return Value;
  if (O != Op::ShiftRightSigned && Amount % 8 == 0) {
    const unsigned Distance = Amount / 8;
    ByteMask Mask;
    Mask.fill(ZeroByte);
    for (unsigned Byte = 0; Byte != Width / 8; ++Byte) {
      const unsigned InElement = Byte % ElementBytes;
      if (O == Op::RotateLeft)
        Mask[Byte] = Byte - InElement +
                     (InElement + ElementBytes - Distance) % ElementBytes;
      else if (O == Op::ShiftLeft && InElement >= Distance)
        Mask[Byte] = Byte - Distance;
      else if (O == Op::ShiftRight && InElement + Distance < ElementBytes)
        Mask[Byte] = Byte + Distance;
    }
    return shuffle(Width, Mask, Value, Value);
  }
  Node N{O, static_cast<uint16_t>(Width), Value, Value};
  N.ElementBytes = ElementBytes;
  N.Amount = Amount;
  return get(N);
}

NodeId Dag::signExtend(unsigned Width, unsigned ElementBytes, unsigned FromBits,
                       NodeId Value) {
  assert(Nodes[Value].Width >= 128 &&
         Nodes[Value].Width >= Width / 8 / ElementBytes * FromBits &&
         "too few elements");
  assert(FromBits < ElementBytes * 8 && "does not extend");
  Node N{Op::SignExtend, static_cast<uint16_t>(Width), Value, Value};
  N.ElementBytes = ElementBytes;
  N.Amount = FromBits;
  return get(N);
}

NodeId Dag::shuffleBytes(NodeId Value, NodeId Positions) {
  assert(Nodes[Value].Width == Nodes[Positions].Width &&
         "operand widths differ");
  return get({Op::ShuffleBytes, Nodes[Value].Width, Value, Positions});
}

NodeId Dag::permuteElements(NodeId Value, NodeId Positions,
                            unsigned ElementBytes) {
  assert(Nodes[Value].Width == Nodes[Positions].Width &&
         "operand widths differ");
  Node N{Op::PermuteElements, Nodes[Value].Width, Value, Positions};
  N.ElementBytes = ElementBytes;
  return get(N);
}

NodeId Dag::permuteTwo(unsigned ElementBytes, NodeId First, NodeId Positions,
                       NodeId Second) {
  assert(Nodes[First].Width == Nodes[Positions].Width &&
         Nodes[First].Width == Nodes[Second].Width && "operand widths differ");
  Node N{Op::PermuteTwo, Nodes[First].Width, First, Positions};
  N.ElementBytes = ElementBytes;
  N.Third = Second;
  return get(N);
}

NodeId Dag::ternary(uint8_t Table, NodeId A, NodeId B, NodeId C) {
  assert(Nodes[A].Width == Nodes[B].Width && Nodes[A].Width == Nodes[C].Width &&
         "operand widths differ");
  Node N{Op::Ternary, Nodes[A].Width, A, B};
  N.Third = C;
  N.Amount = Table;
  normalizeTernary(N);
  if (N.Amount == 0 || N.Amount == 0xff)
    return constant(N.Amount ? Op::Ones : Op::Zero, N.Width);
  for (auto [I, Operand] : enumerate(operands(N)))
    if (N.Amount == TernaryOperands[I])
      return Operand;
  // With two operands, one of them is there twice.
  if (N.Lhs == N.Rhs || N.Rhs == N.Third)
    for (Op O : {Op::And, Op::Or, Op::Xor, Op::AndN})
      for (auto [L, R] : {std::pair(N.Lhs, N.Third), {N.Third, N.Lhs}}) {
        Node Same = N;
        Same.Lhs = Same.Rhs = L;
        Same.Third = R;
        Same.Amount = evalWord(O, TernaryOperands[0], TernaryOperands[2]);
        normalizeTernary(Same);
        if (L != R && Same.Amount == N.Amount && Same.Rhs == N.Rhs)
          return binary(O, L, R);
      }
  return get(N);
}

NodeId Dag::blend(unsigned ElementBytes, NodeId IfClear, NodeId IfSet,
                  NodeId Selector) {
  assert(Nodes[IfClear].Width == Nodes[IfSet].Width &&
         Nodes[IfClear].Width == Nodes[Selector].Width &&
         "operand widths differ");
  Node N{Op::Blend, Nodes[IfClear].Width, IfClear, IfSet};
  N.ElementBytes = ElementBytes;
  N.Third = Selector;
  return get(N);
}

NodeId Dag::shuffle(unsigned Width, const ByteMask &Mask, NodeId Lhs,
                    NodeId Rhs) {
  Node N{Op::Shuffle, static_cast<uint16_t>(Width), Lhs, Rhs};
  const unsigned Bytes = Width / 8;
  std::copy_n(Mask.begin(), Bytes, N.Mask.begin());
  normalizeShuffle(N);
  const ArrayRef<uint8_t> Used(N.Mask.data(), Bytes);
  assert(all_of(Used,
                [&](uint8_t S) {
                  return S == ZeroByte ||
                         (S < FromRhs ? S * 8 < Nodes[N.Lhs].Width
                                      : (S - FromRhs) * 8 < Nodes[N.Rhs].Width);
                }) &&
         "no such byte");
  if (all_of(Used, [](uint8_t S) { return S == ZeroByte; }))
    return constant(Op::Zero, Width);
  if (Nodes[N.Lhs].Width == Width && equal(Used, seq(Bytes)))
    return N.Lhs;
  return get(N);
}

NodeId Dag::withOperands(Node N, NodeId Lhs, NodeId Rhs) {
  assert(!hasThird(N.Opcode) && "needs three operands");
  if (N.Opcode == Op::Shuffle)
    return shuffle(N.Width, N.Mask, Lhs, Rhs);
  if (hasOperands(N.Opcode)) {
    N.Lhs = Lhs;
    N.Rhs = Rhs;
  }
  return get(N);
}

NodeId Dag::withOperands(const Node &N, function_ref<NodeId(uint32_t)> Map) {
  const Node New = mapOperands(N, Map);
  if (New.Opcode == Op::Shuffle)
    return shuffle(New.Width, New.Mask, New.Lhs, New.Rhs);
  if (New.Opcode == Op::Ternary)
    return ternary(New.Amount, New.Lhs, New.Rhs, New.Third);
  return get(New);
}

unsigned extendedBytes(const Node &N) {
  const unsigned Bytes = N.Width / 8;
  if (N.Opcode == Op::SignExtend)
    return Bytes / N.ElementBytes * N.Amount / 8;
  if (N.Opcode != Op::Shuffle)
    return 0;
  for (unsigned From : {1, 2, 4})
    for (unsigned To = 2 * From; To <= 8; To *= 2)
      if (all_of(seq(Bytes), [&](unsigned I) {
            return N.Mask[I] ==
                   (I % To < From ? I / To * From + I % To : ZeroByte);
          }))
        return Bytes / To * From;
  return 0;
}

BitFacts::BitFacts() {
  for (auto [I, First] : enumerate(Same))
    First = I;
}

BitFacts uniformFacts(unsigned Width, unsigned ElementBytes) {
  BitFacts Facts;
  for (unsigned I = 0; I != Width; ++I)
    Facts.Same[I] = I - I % (ElementBytes * 8);
  return Facts;
}

bool BitFacts::areSame(unsigned First, unsigned Number) const {
  return all_equal(ArrayRef(Same).slice(First, Number));
}

bool BitFacts::areZero(unsigned First, unsigned Number) const {
  return all_of(ArrayRef(Same).slice(First, Number),
                [](uint16_t Bit) { return Bit == Zero; });
}

BitFacts combineFacts(const BitFacts &A, const BitFacts &B) {
  // Zero and One come first, so that they represent everything equal to them.
  constexpr unsigned NumConstants = 2;
  std::array<uint16_t, MaxBytes * 8 + NumConstants> Parent;
  for (auto [I, P] : enumerate(Parent))
    P = I;
  auto Find = [&](unsigned I) {
    while (Parent[I] != I)
      I = Parent[I] = Parent[Parent[I]];
    return I;
  };
  for (const BitFacts *Facts : {&A, &B})
    for (auto [I, First] : enumerate(Facts->Same)) {
      unsigned L = Find(I + NumConstants),
               R = Find(First == BitFacts::Zero  ? 0
                        : First == BitFacts::One ? 1
                                                 : First + NumConstants);
      if (L > R)
        std::swap(L, R);
      if (L == 0 && R == 1)
        report_fatal_error("superopt: facts contradict each other");
      Parent[R] = L;
    }
  BitFacts Result;
  for (auto [I, First] : enumerate(Result.Same)) {
    const unsigned Root = Find(I + NumConstants);
    First = Root == 0   ? BitFacts::Zero
            : Root == 1 ? BitFacts::One
                        : Root - NumConstants;
  }
  return Result;
}

BitFacts commonFacts(const BitFacts &A, const BitFacts &B) {
  BitFacts Result;
  DenseMap<std::pair<uint16_t, uint16_t>, uint16_t> First;
  for (auto [I, Bit] : enumerate(Result.Same)) {
    const std::pair Key(A.Same[I], B.Same[I]);
    if (Key.first == Key.second && Key.first >= BitFacts::Zero)
      Bit = Key.first;
    else
      Bit = First.try_emplace(Key, I).first->second;
  }
  return Result;
}

void Dag::assume(uint32_t Key, const BitFacts &New) {
  if (New.isNothing())
    Facts.erase(Key);
  else
    Facts[Key] = New;
}

SmallVector<NodeId> Dag::expandInputs(ArrayRef<NodeId> Values) {
  DenseMap<NodeId, NodeId> Expanded;
  SmallVector<NodeId> Stack(Values);
  while (!Stack.empty()) {
    const NodeId Id = Stack.back();
    if (Expanded.contains(Id)) {
      Stack.pop_back();
      continue;
    }
    const Node N = Nodes[Id]; // by value: they grow
    SmallVector<NodeId, 3> Needed(operands(N));
    const std::optional<NodeId> Definition =
        N.Opcode == Op::Input ? definition(N.Lhs) : std::nullopt;
    if (Definition)
      Needed.push_back(*Definition);
    const size_t Before = Stack.size();
    copy_if(Needed, std::back_inserter(Stack),
            [&](NodeId O) { return !Expanded.contains(O); });
    if (Stack.size() != Before)
      continue;
    Stack.pop_back();
    Expanded[Id] =
        Definition
            ? Expanded.lookup(*Definition)
            : withOperands(N, [&](NodeId O) { return Expanded.lookup(O); });
  }
  return map_to_vector(Values, [&](NodeId Id) { return Expanded.lookup(Id); });
}

SmallVector<NodeId> Dag::reachable(NodeId Root) const {
  BitVector Seen(Root + 1);
  Seen.set(Root);
  for (NodeId Id = Root + 1; Id-- > 0;)
    if (Seen[Id])
      for (NodeId Operand : operands(Nodes[Id]))
        Seen.set(Operand);
  SmallVector<NodeId> Result;
  for (unsigned Id : Seen.set_bits())
    Result.push_back(Id);
  return Result;
}

/// Applies the shift \p N to the elements in one word.
static uint64_t shiftWord(const Node &N, uint64_t Word) {
  const unsigned Bits = N.ElementBytes * 8;
  const uint64_t Element = maskTrailingOnes<uint64_t>(Bits);
  uint64_t Result = 0;
  for (unsigned First = 0; First != 64; First += Bits) {
    uint64_t Value = Word >> First & Element;
    if (N.Opcode == Op::ShiftLeft)
      Value <<= N.Amount;
    else if (N.Opcode == Op::ShiftRight)
      Value >>= N.Amount;
    else if (N.Opcode == Op::RotateLeft)
      Value = Value << N.Amount | Value >> (Bits - N.Amount);
    else
      Value = SignExtend64(Value, Bits) >> N.Amount;
    Result |= (Value & Element) << First;
  }
  return Result;
}

/// Applies the addition or subtraction \p N to the elements in one word.
static uint64_t addWord(const Node &N, uint64_t Lhs, uint64_t Rhs) {
  const unsigned Bits = N.ElementBytes * 8;
  const uint64_t Element = maskTrailingOnes<uint64_t>(Bits);
  uint64_t Result = 0;
  for (unsigned First = 0; First != 64; First += Bits) {
    const uint64_t L = Lhs >> First, R = Rhs >> First;
    Result |= ((N.Opcode == Op::Add ? L + R : L - R) & Element) << First;
  }
  return Result;
}

/// Compares the elements in one word as \p N does.
static uint64_t compareWord(const Node &N, uint64_t Lhs, uint64_t Rhs) {
  const unsigned Bits = N.ElementBytes * 8;
  const uint64_t Element = maskTrailingOnes<uint64_t>(Bits);
  uint64_t Result = 0;
  for (unsigned First = 0; First != 64; First += Bits) {
    const uint64_t L = Lhs >> First & Element, R = Rhs >> First & Element;
    if (N.Opcode == Op::CompareEqual ? L == R
        : N.Opcode == Op::CompareGreater
            ? SignExtend64(L, Bits) > SignExtend64(R, Bits)
            : L > R)
      Result |= Element << First;
  }
  return Result;
}

/// Applies the multiplication \p N to the elements in one word.
static uint64_t multiplyWord(const Node &N, uint64_t Lhs, uint64_t Rhs) {
  auto Word = [](uint64_t Value, unsigned I) -> uint16_t {
    return Value >> I * 16;
  };
  auto Byte = [](uint64_t Value, unsigned I) -> uint8_t {
    return Value >> I * 8;
  };
  uint64_t Result = 0;
  switch (N.Opcode) {
  case Op::MultiplyLow:
    for (unsigned I = 0; I != 64; I += N.ElementBytes * 8)
      Result |= ((Lhs >> I) * (Rhs >> I) &
                 maskTrailingOnes<uint64_t>(N.ElementBytes * 8))
                << I;
    return Result;
  case Op::MultiplyHigh:
  case Op::MultiplyHighSigned:
    for (unsigned I = 0; I != 4; ++I) {
      const uint32_t Product =
          N.Opcode == Op::MultiplyHighSigned
              ? uint32_t(int32_t(int16_t(Word(Lhs, I))) * int16_t(Word(Rhs, I)))
              : uint32_t(Word(Lhs, I)) * Word(Rhs, I);
      Result |= uint64_t(Product >> 16) << I * 16;
    }
    return Result;
  case Op::MultiplyAddWords:
    for (unsigned I = 0; I != 4; I += 2) {
      int64_t Sum = 0;
      for (unsigned J : {I, I + 1})
        Sum += int32_t(int16_t(Word(Lhs, J))) * int16_t(Word(Rhs, J));
      Result |= uint64_t(uint32_t(Sum)) << I * 16; // wraps around
    }
    return Result;
  case Op::MultiplyAddBytes:
    for (unsigned I = 0; I != 8; I += 2) {
      int32_t Sum = 0;
      for (unsigned J : {I, I + 1})
        Sum += int32_t(Byte(Lhs, J)) * int8_t(Byte(Rhs, J));
      Sum = std::clamp<int32_t>(Sum, INT16_MIN, INT16_MAX);
      Result |= uint64_t(uint16_t(Sum)) << I * 8;
    }
    return Result;
  case Op::MultiplyHalves:
    return uint64_t(uint32_t(Lhs)) * uint32_t(Rhs);
  default:
    llvm_unreachable("not a multiplication");
  }
}

/// Applies one of the remaining operations on elements \p N to one word.
static uint64_t elementWord(const Node &N, uint64_t Lhs, uint64_t Rhs) {
  const unsigned Bits = N.ElementBytes * 8;
  const uint64_t Element = maskTrailingOnes<uint64_t>(Bits);
  auto Apply = [&](uint64_t L, uint64_t R) -> uint64_t {
    const bool IsLess = SignExtend64(L, Bits) < SignExtend64(R, Bits);
    switch (N.Opcode) {
    case Op::MinUnsigned:
      return std::min(L, R);
    case Op::MaxUnsigned:
      return std::max(L, R);
    case Op::AddSaturated:
      return R > Element - L ? Element : L + R;
    case Op::SubtractSaturated:
      return L > R ? L - R : 0;
    case Op::MinSigned:
      return IsLess ? L : R;
    case Op::MaxSigned:
      return IsLess ? R : L;
    case Op::Average:
      return (L + R + 1) >> 1; // only for small elements
    case Op::AddSaturatedSigned:
    case Op::SubtractSaturatedSigned: {
      const int64_t A = SignExtend64(L, Bits), B = SignExtend64(R, Bits);
      return uint64_t(
                 std::clamp(N.Opcode == Op::AddSaturatedSigned ? A + B : A - B,
                            minIntN(Bits), maxIntN(Bits))) &
             Element;
    }
    case Op::Absolute:
      return L >> (Bits - 1) ? -L & Element : L;
    case Op::SumOfDifferences: {
      uint64_t Sum = 0;
      for (unsigned I = 0; I != 64; I += 8)
        Sum += std::abs(int(L >> I & 0xff) - int(R >> I & 0xff));
      return Sum;
    }
    case Op::ShiftLeftVariable:
      return R < Bits ? L << R & Element : 0;
    case Op::ShiftRightVariable:
      return R < Bits ? L >> R : 0;
    default:
      llvm_unreachable("handled elsewhere");
    }
  };
  uint64_t Result = 0;
  for (unsigned First = 0; First != 64; First += Bits)
    Result |= Apply(Lhs >> First & Element, Rhs >> First & Element) << First;
  return Result;
}

/// Applies the blend \p N to one word.
static uint64_t blendWord(const Node &N, uint64_t Lhs, uint64_t Rhs,
                          uint64_t Selector) {
  const unsigned Bits = N.ElementBytes * 8;
  const uint64_t Element = maskTrailingOnes<uint64_t>(Bits);
  uint64_t IsSet = 0;
  for (unsigned First = 0; First != 64; First += Bits)
    if (Selector >> (First + Bits - 1) & 1)
      IsSet |= Element << First;
  return (Lhs & ~IsSet) | (Rhs & IsSet);
}

uint64_t evalElements(const Node &N, uint64_t Lhs, uint64_t Rhs,
                      uint64_t Third) {
  assert(isWordwise(N.Opcode) && "words depend on each other");
  if (isBitwise(N.Opcode))
    return evalWord(N.Opcode, Lhs, Rhs);
  if (N.Opcode == Op::Ternary)
    return evalTernary(N.Amount, Lhs, Rhs, Third);
  if (isShift(N.Opcode))
    return shiftWord(N, Lhs);
  if (isArithmetic(N.Opcode))
    return addWord(N, Lhs, Rhs);
  if (isCompare(N.Opcode))
    return compareWord(N, Lhs, Rhs);
  if (isMultiply(N.Opcode))
    return multiplyWord(N, Lhs, Rhs);
  if (N.Opcode == Op::Blend)
    return blendWord(N, Lhs, Rhs, Third);
  return elementWord(N, Lhs, Rhs);
}

bool productMovesBits(Op O, uint32_t Factor) {
  // As a signed number, 0x8000 also changes the sign.
  return (Factor & (Factor - 1)) == 0 &&
         (O != Op::MultiplyHighSigned || Factor != 0x8000);
}

std::optional<unsigned> bitOfProduct(Op O, uint32_t Factor, unsigned I) {
  assert(isMultiply(O) && O <= Op::MultiplyHighSigned && "adds products");
  assert(productMovesBits(O, Factor) && "needs an addition");
  if (Factor == 0)
    return std::nullopt;
  // The product is the other number shifted to the left.
  const unsigned Distance = Log2_32(Factor);
  if (O != Op::MultiplyLow)
    I += 16;
  if (I < Distance)
    return std::nullopt;
  if (O == Op::MultiplyLow || I - Distance < 16)
    return I - Distance;
  return O == Op::MultiplyHighSigned ? std::optional(15u) : std::nullopt;
}

ByteMask positionSources(const Node &N, const ByteValue &Positions) {
  assert(hasPositions(N.Opcode) && "has no positions");
  ByteMask Mask = {};
  const unsigned Size = N.ElementBytes;
  for (unsigned Byte = 0; Byte != N.Width / 8u; ++Byte) {
    if (N.Opcode != Op::ShuffleBytes) {
      const unsigned Number = N.Width / 8 / Size;
      const unsigned Position = Positions[Byte / Size * Size];
      Mask[Byte] = Position % Number * Size + Byte % Size;
      if (N.Opcode == Op::PermuteTwo && Position & Number)
        Mask[Byte] += FromRhs;
    } else
      Mask[Byte] = Positions[Byte] & 0x80
                       ? ZeroByte
                       : Byte / 16 * 16 + Positions[Byte] % 16;
  }
  return Mask;
}

PositionedBit positionedBit(const Node &N, unsigned I) {
  assert(hasPositions(N.Opcode) && "has no positions");
  PositionedBit Result;
  const bool IsPermute = N.Opcode != Op::ShuffleBytes;
  const unsigned Size = IsPermute ? N.ElementBytes * 8 : 8,
                 First = I / Size * Size;
  const unsigned NumPositions =
      IsPermute ? N.Width / Size * (N.Opcode == Op::PermuteTwo ? 2 : 1) : 16;
  for (unsigned Bit = 0; Bit != Log2_32(NumPositions); ++Bit)
    Result.Position.push_back(First + Bit);
  if (!IsPermute)
    Result.IsZero = First + 7;
  for (unsigned Position = 0; Position != NumPositions; ++Position)
    Result.Sources.push_back((IsPermute ? 0 : I / 128 * 128) + Position * Size +
                             I % Size);
  return Result;
}

static uint64_t moveMask(const Node &N, const uint64_t *Value) {
  uint64_t Result = 0;
  for (unsigned I = 0; I != N.SourceBytes / N.ElementBytes; ++I) {
    const unsigned Sign = (I + 1) * N.ElementBytes * 8 - 1;
    Result |= (Value[Sign / 64] >> Sign % 64 & 1) << I;
  }
  return Result;
}

static void pack(const Node &N, const uint64_t *Lhs, const uint64_t *Rhs,
                 uint64_t *Out) {
  const unsigned Bits = N.ElementBytes * 8, Half = Bits / 2;
  const bool IsSigned = N.Opcode == Op::PackSigned;
  const int64_t Low = IsSigned ? minIntN(Half) : 0;
  const int64_t High = IsSigned ? maxIntN(Half) : maxUIntN(Half);
  for (unsigned I = 0; I != N.Width / Half; ++I) {
    const PackedElement From = packedElement(N, I);
    const unsigned First = From.Number * Bits;
    const int64_t Value =
        SignExtend64((From.IsRhs ? Rhs : Lhs)[First / 64] >> First % 64, Bits);
    Out[I * Half / 64] |= (uint64_t(std::clamp(Value, Low, High)) &
                           maskTrailingOnes<uint64_t>(Half))
                          << I * Half % 64;
  }
}

static bool testBits(const Node &N, const uint64_t *Lhs, const uint64_t *Rhs) {
  uint64_t Counts = ~uint64_t(0);
  if (N.ElementBytes) {
    const unsigned Bits = N.ElementBytes * 8;
    Counts = 0;
    for (unsigned Sign = Bits - 1; Sign < 64; Sign += Bits)
      Counts |= uint64_t(1) << Sign;
  }
  return all_of(seq(N.SourceBytes / 8u), [&](unsigned I) {
    const uint64_t L = N.Opcode == Op::TestZero ? Lhs[I] : ~Lhs[I];
    return (L & Rhs[I] & Counts) == 0;
  });
}

SmallVector<uint64_t, 0>
evaluateAll(const Dag &D, ArrayRef<NodeId> Order, unsigned Words,
            function_ref<uint64_t(uint32_t Key, unsigned I)> Input) {
  DenseMap<NodeId, unsigned> Slot;
  SmallVector<uint64_t, 0> Values(Order.size() * Words);
  for (auto [Index, Id] : enumerate(Order)) {
    Slot[Id] = Index;
    const Node &N = D[Id];
    uint64_t *Out = &Values[Index * Words];
    if (hasOperands(N.Opcode)) {
      const uint64_t *Lhs = &Values[Slot.lookup(N.Lhs) * Words];
      const uint64_t *Rhs = &Values[Slot.lookup(N.Rhs) * Words];
      if (movesBytes(N.Opcode) && !isInsert(N.Opcode)) {
        const ByteMask Mask = byteSources(N);
        for (unsigned Byte = 0; Byte != N.Width / 8u; ++Byte) {
          unsigned Source = Mask[Byte];
          if (Source == ZeroByte)
            continue;
          const uint64_t *From = Source < FromRhs ? Lhs : Rhs;
          Source %= FromRhs;
          assert(Source / 8 < Words && "too few words for an operand");
          uint64_t Value = From[Source / 8] >> Source % 8 * 8 & 0xff;
          Out[Byte / 8] |= Value << Byte % 8 * 8;
        }
        continue;
      }
      if (isInsert(N.Opcode)) {
        std::copy_n(Lhs, Words, Out);
        uint64_t &First = Out[N.firstByte() / 8];
        if (N.ElementBytes >= 8) {
          std::copy_n(Rhs, N.ElementBytes / 8, &First);
        } else {
          unsigned Shift = N.firstByte() % 8 * 8;
          uint64_t Mask = maskTrailingOnes<uint64_t>(N.ElementBytes * 8);
          First = (First & ~(Mask << Shift)) | (Rhs[0] & Mask) << Shift;
        }
        continue;
      }
      if (isWordwise(N.Opcode)) {
        const uint64_t *Third =
            hasThird(N.Opcode) ? &Values[Slot.lookup(N.Third) * Words] : Lhs;
        for (unsigned I = 0; I != Words; ++I)
          Out[I] = evalElements(N, Lhs[I], Rhs[I], Third[I]);
        continue;
      }
      if (N.Opcode == Op::MoveMask) {
        Out[0] = superopt::moveMask(N, Lhs);
        continue;
      }
      if (isPack(N.Opcode)) {
        pack(N, Lhs, Rhs, Out);
        continue;
      }
      if (isTest(N.Opcode)) {
        Out[0] = testBits(N, Lhs, Rhs);
        continue;
      }
      if (N.Opcode == Op::SignExtend) {
        for (unsigned I = 0; I != N.Width; ++I) {
          const unsigned From = signExtendSource(N, I);
          Out[I / 64] |= (Lhs[From / 64] >> From % 64 & 1) << I % 64;
        }
        continue;
      }
      assert(hasPositions(N.Opcode) && "unknown operation");
      ByteValue Positions = {};
      for (unsigned Byte = 0; Byte != N.Width / 8u; ++Byte)
        Positions[Byte] = Rhs[Byte / 8] >> Byte % 8 * 8 & 0xff;
      const ByteMask Mask = positionSources(N, Positions);
      const uint64_t *Third =
          hasThird(N.Opcode) ? &Values[Slot.lookup(N.Third) * Words] : Lhs;
      for (unsigned Byte = 0; Byte != N.Width / 8u; ++Byte) {
        if (Mask[Byte] == ZeroByte)
          continue;
        const unsigned Source = Mask[Byte] % FromRhs;
        const uint64_t *From = Mask[Byte] < FromRhs ? Lhs : Third;
        const uint64_t Value = From[Source / 8] >> Source % 8 * 8 & 0xff;
        Out[Byte / 8] |= Value << Byte % 8 * 8;
      }
    } else if (N.Opcode == Op::Input) {
      for (unsigned I = 0; I != Words; ++I)
        Out[I] = Input(N.Lhs, I);
      if (const BitFacts *Facts = D.facts(N.Lhs))
        for (unsigned I = 0; I != std::min<unsigned>(N.Width, Words * 64);
             ++I) {
          // The first bit that is the same comes before this one.
          const unsigned Same = Facts->Same[I];
          const uint64_t Bit = Same >= BitFacts::Zero
                                   ? Same == BitFacts::One
                                   : Out[Same / 64] >> Same % 64 & 1;
          uint64_t &Word = Out[I / 64];
          Word = (Word & ~(uint64_t(1) << I % 64)) | Bit << I % 64;
        }
    } else if (N.Opcode == Op::Const) {
      for (unsigned Byte = 0; Byte != std::min(Words * 8, MaxBytes); ++Byte)
        Out[Byte / 8] |= uint64_t(N.Mask[Byte]) << Byte % 8 * 8;
    } else {
      std::fill_n(Out, Words, N.Opcode == Op::Ones ? ~uint64_t(0) : 0);
    }
  }
  return Values;
}

SmallVector<uint64_t>
evaluate(const Dag &D, NodeId Root, unsigned Words,
         function_ref<uint64_t(uint32_t Key, unsigned I)> Input) {
  // Root has the largest id, so its values come last.
  const auto Values = evaluateAll(D, D.reachable(Root), Words, Input);
  return SmallVector<uint64_t>(ArrayRef(Values).take_back(Words));
}

std::optional<ByteValue> evaluateConstant(const Dag &D, NodeId Root) {
  if (isConstant(D[Root].Opcode))
    return constantValue(D[Root]);
  if (any_of(D.reachable(Root),
             [&](NodeId Id) { return D[Id].Opcode == Op::Input; }))
    return std::nullopt;
  const SmallVector<uint64_t> Words =
      evaluate(D, Root, MaxBytes / 8, [](uint32_t, unsigned) -> uint64_t {
        llvm_unreachable("there are no inputs");
      });
  ByteValue Value = {};
  for (unsigned Byte = 0; Byte != D[Root].Width / 8u; ++Byte)
    Value[Byte] = Words[Byte / 8] >> Byte % 8 * 8 & 0xff;
  return Value;
}

/// Prints the shortest pattern that the constant repeats, highest byte first.
static void printConstant(raw_ostream &OS, const Node &N) {
  const ArrayRef<uint8_t> Bytes = ArrayRef(N.Mask).take_front(N.Width / 8);
  unsigned Size = 1;
  while (!all_of(seq<unsigned>(Size, Bytes.size()),
                 [&](unsigned I) { return Bytes[I] == Bytes[I - Size]; }))
    Size *= 2;
  OS << "splat" << Size * 8 << "(0x";
  for (uint8_t Byte : reverse(Bytes.take_front(Size)))
    OS << hexdigit(Byte >> 4, true) << hexdigit(Byte & 15, true);
  OS << ')';
}

/// Prints the mask with the largest elements that can express it: a number is
/// an element of the first operand, a number after r one of the second.
static void printMask(raw_ostream &OS, const Node &N) {
  const unsigned Bytes = N.Width / 8;
  unsigned Size = 16;
  auto MovesWhole = [&](unsigned First) {
    unsigned Source = N.Mask[First];
    return (Source == ZeroByte || Source % Size == 0) &&
           all_of(seq(Size), [&](unsigned I) {
             return N.Mask[First + I] ==
                    (Source == ZeroByte ? Source : Source + I);
           });
  };
  while (!all_of(seq(Bytes / Size),
                 [&](unsigned I) { return MovesWhole(I * Size); }))
    Size /= 2;
  OS << "shuffle" << Size * 8 << "<";
  for (unsigned First = 0; First != Bytes; First += Size) {
    unsigned Source = N.Mask[First];
    OS << (First ? " " : "");
    if (Source == ZeroByte)
      OS << 'z';
    else
      OS << (Source < FromRhs ? "" : "r") << Source % FromRhs / Size;
  }
  OS << '>';
}

void print(raw_ostream &OS, const Dag &D, NodeId Root) {
  const Node &N = D[Root];
  auto Operand = [&](NodeId Id) {
    bool Parentheses = hasOperands(D[Id].Opcode) && isBitwise(D[Id].Opcode);
    OS << (Parentheses ? "(" : "");
    print(OS, D, Id);
    OS << (Parentheses ? ")" : "");
  };
  auto Binary = [&](StringRef Symbol) {
    Operand(N.Lhs);
    OS << Symbol;
    Operand(N.Rhs);
  };
  switch (N.Opcode) {
  case Op::Input:
    if (N.Lhs < 26)
      OS << char('a' + N.Lhs);
    else
      OS << 'v' << N.Lhs;
    return;
  case Op::Zero:
    OS << "0";
    return;
  case Op::Ones:
    OS << "ones";
    return;
  case Op::Const:
    return printConstant(OS, N);
  case Op::And:
    return Binary(" & ");
  case Op::Or:
    return Binary(" | ");
  case Op::Xor:
    return Binary(" ^ ");
  case Op::AndN:
    OS << '~';
    return Binary(" & ");
  case Op::InsertScalar:
  case Op::InsertVector:
    OS << "insert" << N.ElementBytes * 8 << '(';
    print(OS, D, N.Lhs);
    OS << ", ";
    print(OS, D, N.Rhs);
    OS << ", " << unsigned(N.Lane) << ')';
    return;
  case Op::ScalarToVector:
    OS << "scalar" << N.ElementBytes * 8 << '(';
    print(OS, D, N.Lhs);
    OS << ')';
    return;
  case Op::ExtractScalar:
    OS << "extract" << N.ElementBytes * 8 << '(';
    print(OS, D, N.Lhs);
    OS << ", " << unsigned(N.Lane) << ')';
    return;
  case Op::ShiftLeft:
  case Op::ShiftRight:
  case Op::ShiftRightSigned:
  case Op::RotateLeft:
    OS << (N.Opcode == Op::ShiftLeft    ? "shl"
           : N.Opcode == Op::ShiftRight ? "lshr"
           : N.Opcode == Op::RotateLeft ? "rotl"
                                        : "ashr")
       << N.ElementBytes * 8 << '(';
    print(OS, D, N.Lhs);
    OS << ", " << unsigned(N.Amount) << ')';
    return;
  case Op::SignExtend:
    OS << "sext" << unsigned(N.Amount) << "to" << N.ElementBytes * 8 << '(';
    print(OS, D, N.Lhs);
    OS << ')';
    return;
  case Op::Add:
  case Op::Subtract:
    OS << (N.Opcode == Op::Add ? "add" : "sub") << N.ElementBytes * 8 << '(';
    print(OS, D, N.Lhs);
    OS << ", ";
    print(OS, D, N.Rhs);
    OS << ')';
    return;
  case Op::CompareEqual:
  case Op::CompareGreater:
  case Op::CompareGreaterUnsigned:
    OS << (N.Opcode == Op::CompareEqual     ? "eq"
           : N.Opcode == Op::CompareGreater ? "gt"
                                            : "ugt")
       << N.ElementBytes * 8 << '(';
    print(OS, D, N.Lhs);
    OS << ", ";
    print(OS, D, N.Rhs);
    OS << ')';
    return;
  case Op::MultiplyLow:
  case Op::MultiplyHigh:
  case Op::MultiplyHighSigned:
  case Op::MultiplyAddWords:
  case Op::MultiplyAddBytes:
  case Op::MultiplyHalves:
    OS << (N.Opcode == Op::MultiplyLow
               ? (N.ElementBytes == 4 ? "mullo32" : "mullo16")
           : N.Opcode == Op::MultiplyHigh       ? "mulhi16"
           : N.Opcode == Op::MultiplyHighSigned ? "mulhis16"
           : N.Opcode == Op::MultiplyAddWords   ? "maddwd"
           : N.Opcode == Op::MultiplyHalves     ? "muludq"
                                                : "maddubsw")
       << '(';
    print(OS, D, N.Lhs);
    OS << ", ";
    print(OS, D, N.Rhs);
    OS << ')';
    return;
  case Op::Absolute:
    OS << "abs" << N.ElementBytes * 8 << '(';
    print(OS, D, N.Lhs);
    OS << ')';
    return;
  case Op::SumOfDifferences:
    OS << "psadbw(";
    print(OS, D, N.Lhs);
    OS << ", ";
    print(OS, D, N.Rhs);
    OS << ')';
    return;
  case Op::MinUnsigned:
  case Op::MaxUnsigned:
  case Op::AddSaturated:
  case Op::SubtractSaturated:
  case Op::MinSigned:
  case Op::MaxSigned:
  case Op::Average:
  case Op::AddSaturatedSigned:
  case Op::SubtractSaturatedSigned:
  case Op::ShiftLeftVariable:
  case Op::ShiftRightVariable:
    OS << (N.Opcode == Op::MinUnsigned               ? "umin"
           : N.Opcode == Op::MaxUnsigned             ? "umax"
           : N.Opcode == Op::AddSaturated            ? "uaddsat"
           : N.Opcode == Op::SubtractSaturated       ? "usubsat"
           : N.Opcode == Op::MinSigned               ? "smin"
           : N.Opcode == Op::MaxSigned               ? "smax"
           : N.Opcode == Op::Average                 ? "avg"
           : N.Opcode == Op::AddSaturatedSigned      ? "saddsat"
           : N.Opcode == Op::SubtractSaturatedSigned ? "ssubsat"
           : N.Opcode == Op::ShiftLeftVariable       ? "shlv"
                                                     : "lshrv")
       << N.ElementBytes * 8 << '(';
    print(OS, D, N.Lhs);
    OS << ", ";
    print(OS, D, N.Rhs);
    OS << ')';
    return;
  case Op::PackSigned:
  case Op::PackUnsigned:
    OS << (N.Opcode == Op::PackSigned ? "packs" : "packu") << N.ElementBytes * 8
       << '(';
    print(OS, D, N.Lhs);
    OS << ", ";
    print(OS, D, N.Rhs);
    OS << ')';
    return;
  case Op::MoveMask:
    OS << "movemask" << N.ElementBytes * 8 << '(';
    print(OS, D, N.Lhs);
    OS << ')';
    return;
  case Op::TestZero:
  case Op::TestCarry:
    OS << (N.Opcode == Op::TestZero ? "testz" : "testc")
       << (N.ElementBytes ? N.ElementBytes * 8 : 1) << '(';
    print(OS, D, N.Lhs);
    OS << ", ";
    print(OS, D, N.Rhs);
    OS << ')';
    return;
  case Op::Ternary:
    OS << "ternlog(0x" << hexdigit(N.Amount >> 4) << hexdigit(N.Amount & 15);
    for (NodeId Operand : operands(N)) {
      OS << ", ";
      print(OS, D, Operand);
    }
    OS << ')';
    return;
  case Op::PermuteTwo:
    OS << "permtwo" << N.ElementBytes * 8 << '(';
    print(OS, D, N.Lhs);
    OS << ", ";
    print(OS, D, N.Rhs);
    OS << ", ";
    print(OS, D, N.Third);
    OS << ')';
    return;
  case Op::ShuffleBytes:
  case Op::PermuteElements:
    if (N.Opcode == Op::ShuffleBytes)
      OS << "pshufb(";
    else if (N.ElementBytes == 4)
      OS << "permd("; // files have that name
    else
      OS << "perm" << N.ElementBytes * 8 << '(';
    print(OS, D, N.Lhs);
    OS << ", ";
    print(OS, D, N.Rhs);
    OS << ')';
    return;
  case Op::Blend:
    OS << "blend" << N.ElementBytes * 8 << '(';
    print(OS, D, N.Lhs);
    OS << ", ";
    print(OS, D, N.Rhs);
    OS << ", ";
    print(OS, D, N.Third);
    OS << ')';
    return;
  case Op::Shuffle:
    printMask(OS, N);
    OS << '(';
    print(OS, D, N.Lhs);
    if (N.Rhs != N.Lhs) {
      OS << ", ";
      print(OS, D, N.Rhs);
    }
    OS << ')';
    return;
  }
}

} // namespace superopt
