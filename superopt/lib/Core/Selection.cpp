#include "superopt/Selection.h"
#include "superopt/Optimize.h"
#include "llvm/ADT/STLExtras.h"

using namespace llvm;

namespace superopt {

bool canHoldInMemory(const Node &N, uint32_t Operand, unsigned Width,
                     unsigned Bytes) {
  // Numbers from general purpose registers.
  if (N.Opcode == Op::InsertScalar || N.Opcode == Op::ScalarToVector)
    return Width < 128 && Bytes == N.ElementBytes &&
           Operand == (N.Opcode == Op::InsertScalar ? N.Rhs : N.Lhs);
  if (!hasOperands(N.Opcode) || isShift(N.Opcode) || isLowHalf(N) ||
      N.Opcode == Op::MoveMask || Width < 128)
    return false;
  if (Bytes && extendedBytes(N) != Bytes)
    return false;
  switch (N.Opcode) {
  case Op::Ternary:
    return true;
  case Op::PermuteTwo:
    return Operand == N.Third && Operand != N.Lhs && Operand != N.Rhs;
  case Op::PermuteElements: // has its positions in a register
    return Operand == N.Lhs && Operand != N.Rhs;
  case Op::Blend:
    return Operand == N.Rhs && Operand != N.Lhs && Operand != N.Third;
  case Op::Absolute:
  case Op::SignExtend:
    return true;
  case Op::Shuffle: // the operands can often be swapped
    return Width <= N.Width;
  default:
    return N.Lhs != N.Rhs && (Operand == N.Rhs || isCommutative(N.Opcode));
  }
}

std::optional<std::pair<uint32_t, uint32_t>>
testedForZero(const Node &N, function_ref<const Node &(uint32_t)> NodeOf) {
  if (N.Opcode == Op::CompareEqual)
    for (auto [Value, Other] :
         {std::pair(N.Lhs, N.Rhs), std::pair(N.Rhs, N.Lhs)})
      if (NodeOf(Other).Opcode == Op::Zero) {
        const Node &V = NodeOf(Value);
        return V.Opcode == Op::And ? std::pair(V.Lhs, V.Rhs)
                                   : std::pair(Value, Value);
      }
  return std::nullopt;
}

Selection::Selection(ArrayRef<std::pair<uint32_t, const Node *>> Nodes,
                     ArrayRef<uint32_t> Roots, const CostModel &Costs)
    : Nodes(Nodes) {
  run(Roots, Costs);
}

Selection::Selection(const Dag &D, ArrayRef<NodeId> Roots,
                     const CostModel &Costs) {
  DenseSet<NodeId> Seen;
  for (NodeId Root : Roots)
    for (NodeId Id : D.reachable(Root))
      if (Seen.insert(Id).second)
        Nodes.push_back({Id, &D[Id]});
  run(Roots, Costs);
}

void Selection::run(ArrayRef<uint32_t> Roots, const CostModel &Costs) {
  const MaskModel &Model = Costs.Masks;
  Index.reserve(Nodes.size());
  Infos.reserve(Nodes.size());
  for (auto [Id, N] : Nodes) {
    Index[Id] = Infos.size();
    Infos.push_back({N});
    for (uint32_t Operand : operands(*N))
      ++at(Operand).NumUses;
    if (Model)
      classify(Infos.back(), Model);
  }
  for (uint32_t Root : Roots)
    ++at(Root).NumUses;
  if (Model)
    for (auto [Entry, I] : zip_equal(Nodes, Infos))
      I.V = choose(Entry.first, I, Model);

  for (auto [Number, Root] : enumerate(Roots)) {
    const unsigned Bytes =
        Number < Model.Roots.size() ? Model.Roots[Number] : 0;
    if (Bytes)
      need(Mask{Root, uint8_t(Bytes)});
    else
      at(Root).V.IsNeeded = true;
  }
  for (unsigned Number = Nodes.size(); Number-- != 0;) // users first
    finish(Infos[Number]);

  for (const Info &I : Infos) {
    for (const MaskStep &Step : I.Masks)
      NumInstructions +=
          Step.Form != MaskForm::Same && Step.Form != MaskForm::Copy;
    if (!I.V.IsNeeded || I.V.IsFolded)
      continue;
    switch (I.V.Form) {
    case VectorForm::Plain:
      NumInstructions += Costs.needsInstruction(*I.N);
      // It overwrites a source or the positions. Constants are usually needed
      // again, so if the source is, too, this takes a copy.
      NumInstructions += I.N->Opcode == Op::PermuteTwo &&
                         isConstant(at(I.N->Rhs).N->Opcode) &&
                         at(I.N->Lhs).NumUses > 1;
      break;
    case VectorForm::Positions:
      NumInstructions += 2;
      break;
    case VectorForm::Broadcast:
    case VectorForm::Expand:
    case VectorForm::Select:
      ++NumInstructions;
      break;
    }
  }
}

bool Selection::makesMask(uint32_t Id) const {
  return any_of(masks(Id), [](const MaskStep &Step) {
    return Step.Form == MaskForm::Compare || Step.Form == MaskForm::Signs;
  });
}

bool Selection::needsOwnInstruction(uint32_t Id) const {
  const Vector &V = vector(Id);
  const bool IsInVector = V.IsNeeded && V.Form != VectorForm::Expand &&
                          !(V.Form == VectorForm::Select && V.HasPart);
  return IsInVector || any_of(masks(Id), [](const MaskStep &Step) {
           return Step.Form == MaskForm::Logic ||
                  Step.Form == MaskForm::Unpack || Step.Form == MaskForm::Not;
         });
}

unsigned Selection::delay(uint32_t Id, const CostModel &Costs) const {
  const Node &N = *at(Id).N;
  if (!hasOperands(N.Opcode))
    return Costs.delay(N);
  const Vector &V = vector(Id);
  // Operations on masks take a cycle, and so does getting one into a vector.
  unsigned Mask = 0;
  if (makesMask(Id))
    Mask = Costs.Masks.Latency(N.Width);
  Mask += any_of(masks(Id), [](const MaskStep &Step) {
    return Step.Form == MaskForm::Logic || Step.Form == MaskForm::Unpack ||
           Step.Form == MaskForm::Not;
  });
  if (!V.IsNeeded)
    return Mask;
  if (V.Form == VectorForm::Expand)
    return Mask + 1;
  const bool IsOnlyPart = V.Form == VectorForm::Select && V.HasPart;
  return std::max(Mask, IsOnlyPart ? 0 : Costs.delay(N));
}

/// Whether the shuffle \p N only changes the size of elements, or puts those of
/// two masks next to each other with one instruction.
static bool joinsMasks(const Node &N, unsigned Bytes) {
  const auto Resized = resizedElements(N, Bytes);
  return Resized && (!Resized->IsPair || N.Width / 8 / Bytes >= 16);
}

void Selection::classify(Info &I, const MaskModel &Model) {
  const Node &N = *I.N;
  if (N.Opcode == Op::Input) {
    I.Bytes = Model.Inputs.lookup(N.Lhs);
    I.IsNative = I.IsBetterAsMask = I.Bytes != 0;
    return;
  }
  I.Bytes = uniformBytes(N, [&](uint32_t O) { return at(O).Bytes; });
  if (!I.Bytes || !hasOperands(N.Opcode))
    return;
  const Info &L = at(N.Lhs), &R = at(N.Rhs);
  const bool IsLogic = isBitwise(N.Opcode), IsShuffle = N.Opcode == Op::Shuffle;
  I.IsNative =
      isCompare(N.Opcode) || (IsLogic && (L.IsNative || R.IsNative)) ||
      (IsShuffle && L.IsNative && R.IsNative && joinsMasks(N, I.Bytes));
  auto IsOnes = [](const Info &O) { return O.N->Opcode == Op::Ones; };
  I.IsBetterAsMask =
      I.IsNative &&
      (N.Width == 512 || N.Opcode == Op::CompareGreaterUnsigned || IsShuffle ||
       (N.Opcode == Op::Xor && (IsOnes(L) || IsOnes(R))) ||
       (IsLogic && (L.IsBetterAsMask || R.IsBetterAsMask)));
}

/// Whether \p Id can be a part of the Select that uses it. Its own form is
/// known already, because operands come first.
bool Selection::canFold(uint32_t Id, unsigned ElementBytes,
                        const MaskModel &Model) const {
  const Info &I = at(Id);
  if (I.NumUses != 1 || !hasOperands(I.N->Opcode) || !isInstruction(*I.N))
    return false;
  return I.V.Form == VectorForm::Broadcast
             ? repeatedBytes(*I.N) == ElementBytes
             : I.V.Form == VectorForm::Plain &&
                   Model.CanMask(*I.N, ElementBytes);
}

/// The best way to get a value into a vector register.
Selection::Vector Selection::choose(uint32_t Id, const Info &I,
                                    const MaskModel &Model) const {
  const Node &N = *I.N;
  auto Expand = [&](unsigned Bytes) {
    Vector V;
    V.Form = VectorForm::Expand;
    V.Where = {Id, uint8_t(Bytes)};
    return V;
  };
  if (N.Opcode == Op::Input)
    return I.IsNative ? Expand(I.Bytes) : Vector();
  if (!hasOperands(N.Opcode))
    return {};
  if (I.IsBetterAsMask)
    return Expand(isCompare(N.Opcode) ? N.ElementBytes : I.Bytes);
  if (N.Opcode == Op::Shuffle) {
    Vector V;
    const unsigned Bytes = repeatedBytes(N);
    const Node &Source = *at(N.Lhs).N;
    if (Bytes && Source.Opcode == Op::ScalarToVector &&
        Bytes <= Source.ElementBytes)
      V.Form = VectorForm::Broadcast;
    else if (Model.NeedsPositions(N))
      V.Form = VectorForm::Positions;
    return V;
  }

  Vector V;
  V.Form = VectorForm::Select;
  auto IsZero = [&](uint32_t O) { return at(O).N->Opcode == Op::Zero; };
  if (N.Opcode == Op::Blend) {
    const Info &Selector = at(N.Third);
    const unsigned Bytes =
        Selector.IsNative ? std::max<unsigned>(Selector.Bytes, N.ElementBytes)
                          : N.ElementBytes;
    // Else, only the signs count.
    const bool IsMask = Selector.IsNative && Selector.Bytes >= N.ElementBytes;
    if (!IsMask && N.Width != 512)
      return {};
    V.Where = {N.Third, uint8_t(Bytes)};
    V.IfSet = N.Rhs;
    V.IfClear = N.Lhs;
    // What can be a part of it has to be where the mask is set. If nothing else
    // needs the comparison, the opposite one is as good.
    const bool CanFold = canFold(N.Rhs, Bytes, Model);
    const bool Swaps = !CanFold && isCompare(Selector.N->Opcode) &&
                       Selector.N->ElementBytes == Bytes &&
                       Selector.NumUses == 1 && canFold(N.Lhs, Bytes, Model);
    if (Swaps) {
      std::swap(V.IfSet, V.IfClear);
      V.Where.IsInverted = true;
    }
    V.IsZeroing = IsZero(V.IfClear);
    V.HasPart = CanFold || Swaps;
    if (N.Width != 512 && !Selector.IsBetterAsMask && !CanFold && !Swaps)
      return {};
    return V;
  }
  if (N.Opcode == Op::And || N.Opcode == Op::AndN)
    for (auto [M, Value] : {std::pair(N.Lhs, N.Rhs), std::pair(N.Rhs, N.Lhs)}) {
      if (N.Opcode == Op::AndN && M == N.Rhs)
        continue; // only the other one selects
      const Info &Selector = at(M);
      V.Where = {M, uint8_t(Selector.Bytes), N.Opcode == Op::AndN};
      if (!Selector.IsNative || at(Value).Bytes ||
          !(Selector.IsBetterAsMask || canFold(Value, Selector.Bytes, Model)) ||
          (V.Where.IsInverted && !canInvert(V.Where)))
        continue;
      V.IfSet = Value;
      V.IsZeroing = true;
      V.HasPart = canFold(Value, Selector.Bytes, Model);
      return V;
    }
  return {};
}

/// Whether the opposite of \p M takes no more than an instruction. Small masks
/// have no instruction for that: it would set bits that no element stands for.
bool Selection::canInvert(const Mask &M) const {
  const Info &I = at(M.Value);
  const Node &N = *I.N;
  if (N.Width / 8 / M.ElementBytes >= 8)
    return true;
  if (!I.IsNative)
    return false;
  if (isCompare(N.Opcode))
    return N.ElementBytes == M.ElementBytes;
  if (N.Opcode == Op::Shuffle) {
    const auto Resized = resizedElements(N, M.ElementBytes);
    return Resized && !Resized->IsPair &&
           canInvert({N.Lhs, uint8_t(Resized->SourceBytes)});
  }
  return N.Opcode == Op::Xor &&
         (at(N.Lhs).N->Opcode == Op::Ones || at(N.Rhs).N->Opcode == Op::Ones);
}

void Selection::need(const Mask &M) {
  SmallVector<MaskStep, 1> &Masks = at(M.Value).Masks;
  if (none_of(Masks, [&](const MaskStep &S) { return S.Result == M; }))
    Masks.push_back({M, MaskForm::Same}); // finish() picks the form
}

/// How to compute \p M, which belongs to \p I.
Selection::MaskStep Selection::makeMask(const Mask &M, const Info &I) const {
  const Node &N = *I.N;
  const uint8_t Bytes = M.ElementBytes;
  const Mask Opposite{M.Value, Bytes, !M.IsInverted};
  if (isCompare(N.Opcode) && N.ElementBytes == Bytes)
    return {M, MaskForm::Compare, {}, {M.Value, Bytes}};
  if (I.IsNative && N.Opcode == Op::Shuffle) {
    const auto Resized = resizedElements(N, Bytes);
    if (Resized && !Resized->IsPair) {
      const Mask Source{N.Lhs, uint8_t(Resized->SourceBytes), M.IsInverted};
      if (!M.IsInverted || canInvert(Source))
        return {M, MaskForm::Same, Source};
    }
    if (Resized && Resized->IsPair && N.Width / 8 / Bytes >= 16 &&
        !M.IsInverted)
      return {M, MaskForm::Unpack, Mask{N.Lhs, uint8_t(Resized->SourceBytes)},
              Mask{N.Rhs, uint8_t(Resized->SourceBytes)}};
  }
  if (I.IsNative && N.Opcode == Op::Xor)
    for (auto [Value, Ones] :
         {std::pair(N.Lhs, N.Rhs), std::pair(N.Rhs, N.Lhs)}) {
      const Mask Source{Value, Bytes, !M.IsInverted};
      if (at(Ones).N->Opcode == Op::Ones &&
          (!Source.IsInverted || canInvert(Source)))
        return {M, MaskForm::Same, Source};
    }
  if (M.IsInverted)
    return {M, MaskForm::Not, Opposite};
  if (I.IsNative && N.Opcode == Op::Input)
    return {M, I.Bytes == Bytes ? MaskForm::Copy : MaskForm::Signs};
  if (!I.IsNative || N.Opcode == Op::Input || !isBitwise(N.Opcode))
    return {M, MaskForm::Signs};
  // A comparison only where another mask is set.
  for (auto [Value, Other] :
       {std::pair(N.Rhs, N.Lhs), std::pair(N.Lhs, N.Rhs)}) {
    const Info &V = at(Value);
    const Mask Where{Other, Bytes, N.Opcode == Op::AndN};
    if ((N.Opcode == Op::And || (N.Opcode == Op::AndN && Value == N.Rhs)) &&
        Value != Other && isCompare(V.N->Opcode) &&
        V.N->ElementBytes == Bytes && V.NumUses == 1 &&
        (!Where.IsInverted || canInvert(Where)))
      return {M, MaskForm::Compare, Where, Mask{Value, Bytes}};
  }
  return {M, MaskForm::Logic, Mask{N.Lhs, Bytes}, Mask{N.Rhs, Bytes}};
}

/// Adds what \p V, which gets the value of \p I, needs.
void Selection::needFor(const Vector &V, const Info &I) {
  switch (V.Form) {
  case VectorForm::Plain:
  case VectorForm::Positions:
    for (uint32_t Operand : operands(*I.N))
      at(Operand).V.IsNeeded = true;
    return;
  case VectorForm::Broadcast:
    at(at(I.N->Lhs).N->Lhs).V.IsNeeded = true;
    return;
  case VectorForm::Expand:
    return need(V.Where);
  case VectorForm::Select:
    need(V.Where);
    at(V.IfSet).V.IsNeeded = true;
    at(V.IfSet).V.IsFolded = V.HasPart;
    if (!V.IsZeroing)
      at(V.IfClear).V.IsNeeded = true;
    return;
  }
}

/// The same for a mask. Returns whether that needs the vector.
bool Selection::needFor(const MaskStep &Step) {
  switch (Step.Form) {
  case MaskForm::Compare: {
    if (Step.Lhs.ElementBytes)
      need(Step.Lhs);
    const Node &N = *at(Step.Rhs.Value).N;
    auto Operands = std::pair(N.Lhs, N.Rhs);
    if (const auto Tested = testedForZero(
            N, [&](uint32_t O) -> const Node & { return *at(O).N; }))
      Operands = *Tested;
    at(Operands.first).V.IsNeeded = at(Operands.second).V.IsNeeded = true;
    return false;
  }
  case MaskForm::Logic:
  case MaskForm::Unpack:
    need(Step.Lhs);
    need(Step.Rhs);
    return false;
  case MaskForm::Same:
  case MaskForm::Not:
    need(Step.Lhs);
    return false;
  case MaskForm::Copy:
    return false;
  case MaskForm::Signs:
    return true;
  }
  llvm_unreachable("unknown form");
}

/// Decides how \p I is computed, now that all users are known.
void Selection::finish(Info &I) {
  bool HasVector = false;
  // A mask can need the vector, and the vector a mask, but not the same one.
  for (unsigned Number = 0;;) {
    if (I.V.IsNeeded && !HasVector) {
      HasVector = true;
      needFor(I.V, I);
    } else if (Number != I.Masks.size()) {
      const MaskStep Step = makeMask(I.Masks[Number].Result, I);
      I.Masks[Number++] = Step;
      I.V.IsNeeded |= needFor(Step);
    } else {
      break;
    }
  }
  auto Rank = [](const MaskStep &S) {
    return S.Form == MaskForm::Not ? 2 : S.Form == MaskForm::Signs;
  };
  stable_sort(I.Masks, [&](const MaskStep &A, const MaskStep &B) {
    return Rank(A) < Rank(B);
  });
}

} // namespace superopt
