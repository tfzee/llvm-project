#include "superopt/Findings.h"
#include "superopt/Check.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/Hashing.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/xxhash.h"
#include <set>

using namespace llvm;

namespace superopt {

namespace {

/// One pair of equal values, and the parts of them that can become inputs.
class Difference {
public:
  Difference(const Dag &D, NodeId Old, NodeId New,
             const DenseMap<NodeId, unsigned> &EqualTo)
      : D(D), Old(Old), New(New), EqualTo(EqualTo) {
    auto Collect = [&](NodeId Root, DenseMap<unsigned, NodeId> &Values) {
      for (NodeId Id : D.reachable(Root))
        if (const auto Number = numberOf(Id))
          Values.try_emplace(*Number, Id);
    };
    Collect(Old, OfOld);
    Collect(New, OfNew);
  }

  /// The parts for which the proof works, or nothing.
  std::optional<Finding> find() {
    // If it does not work, the next value may matter. Those close to the end
    // are the most likely ones.
    constexpr unsigned MaxTries = 24;
    for (unsigned Try = 0; Try != MaxTries; ++Try) {
      Finding F = copy(/*WithFacts=*/false);
      if (F.Old == F.New)
        return std::nullopt;
      if (isProved(F))
        return F;
      std::optional<unsigned> Last;
      for (unsigned Number : Cut)
        if (hasOperands(D[OfNew.lookup(Number)].Opcode) ||
            hasOperands(D[OfOld.lookup(Number)].Opcode))
          if (!Last || OfOld.lookup(Number) > OfOld.lookup(*Last))
            Last = Number;
      if (!Last)
        break;
      Expanded.insert(*Last);
    }
    Finding F = copy(/*WithFacts=*/true);
    F.NeedsFacts = true;
    return isProved(F) ? std::optional(std::move(F)) : std::nullopt;
  }

  /// The values that became inputs, with the old and the new version.
  SmallVector<std::pair<NodeId, NodeId>> inputs() const {
    SmallVector<std::pair<NodeId, NodeId>> Result;
    for (unsigned Number : Cut)
      Result.push_back({OfOld.lookup(Number), OfNew.lookup(Number)});
    return Result;
  }

private:
  static bool isProved(const Finding &F) {
    constexpr uint64_t MaxConflicts = 2000;
    return checkEquivalent(F.D, F.Old, F.New, DefaultMaxNodes, nullptr,
                           MaxConflicts) == Verdict::Equal;
  }

  /// That of a value that could be an input.
  std::optional<unsigned> numberOf(NodeId Id) const {
    const auto It = EqualTo.find(Id);
    if (It == EqualTo.end() || isConstant(D[Id].Opcode) ||
        It->second == EqualTo.lookup(Old))
      return std::nullopt;
    return It->second;
  }

  bool isCut(NodeId Id) const {
    const auto Number = numberOf(Id);
    if (!Number || Expanded.contains(*Number))
      return false;
    const auto A = OfOld.find(*Number), B = OfNew.find(*Number);
    return A != OfOld.end() && B != OfNew.end() &&
           D[A->second].Width == D[B->second].Width &&
           D[Id].Width == D[A->second].Width;
  }

  Finding copy(bool WithFacts) {
    Cut.clear();
    std::set<NodeId, std::greater<>> Needed = {Old, New};
    for (NodeId Id : Needed) // also visits what we add
      if (!isCut(Id))
        for (NodeId Operand : operands(D[Id]))
          Needed.insert(Operand);
    // Equal patterns should look the same. So operands that can be swapped are
    // sorted by what they do, and inputs are numbered by their first use.
    DenseMap<NodeId, uint64_t> Shapes;
    for (NodeId Id : reverse(Needed))
      Shapes[Id] = shape(Id, Shapes);
    Finding F;
    DenseMap<NodeId, NodeId> Copy;
    DenseMap<unsigned, NodeId> Inputs; // by number
    auto Visit = [&](auto &Self, NodeId Id) -> NodeId {
      if (auto It = Copy.find(Id); It != Copy.end())
        return It->second;
      const Node &N = D[Id];
      NodeId Result;
      if (isCut(Id) || N.Opcode == Op::Input) {
        const unsigned Number = EqualTo.lookup(Id);
        auto [It, Inserted] = Inputs.try_emplace(Number, 0);
        if (Inserted) {
          if (isCut(Id))
            Cut.insert(Number);
          if (const BitFacts *Facts =
                  WithFacts && N.Opcode == Op::Input ? D.facts(N.Lhs) : nullptr)
            F.D.assume(F.NumInputs, *Facts);
          It->second = F.D.input(F.NumInputs++, N.Width);
        }
        Result = It->second;
      } else if (isConstant(N.Opcode)) {
        Result = F.D.withOperands(N, 0, 0);
      } else {
        Node Sorted = N;
        if (isCommutative(N.Opcode) &&
            std::pair(isConstant(D[N.Lhs].Opcode), Shapes.lookup(N.Lhs)) >
                std::pair(isConstant(D[N.Rhs].Opcode), Shapes.lookup(N.Rhs)))
          std::swap(Sorted.Lhs, Sorted.Rhs);
        DenseMap<NodeId, NodeId> Operands;
        for (NodeId Operand : operands(Sorted))
          Operands[Operand] = Self(Self, Operand);
        Result = F.D.withOperands(Sorted,
                                  [&](NodeId O) { return Operands.lookup(O); });
      }
      return Copy[Id] = Result;
    };
    F.Old = Visit(Visit, Old);
    F.New = Visit(Visit, New);
    return F;
  }

  uint64_t shape(NodeId Id, const DenseMap<NodeId, uint64_t> &Shapes) const {
    const Node &N = D[Id];
    SmallVector<uint8_t, 128> Bytes;
    auto Add = [&](uint64_t Value) {
      for (unsigned I = 0; I != 8; ++I)
        Bytes.push_back(Value >> 8 * I);
    };
    Add(N.Width);
    if (!isCut(Id) && N.Opcode != Op::Input) {
      for (unsigned Value : {unsigned(N.Opcode), unsigned(N.ElementBytes),
                             unsigned(N.Lane), unsigned(N.Amount)})
        Add(Value + 1);
      append_range(Bytes, N.Mask);
      SmallVector<uint64_t, 3> Operands;
      for (NodeId Operand : operands(N))
        Operands.push_back(Shapes.lookup(Operand));
      if (isCommutative(N.Opcode))
        sort(Operands);
      for (uint64_t Operand : Operands)
        Add(Operand);
    }
    return xxh3_64bits(Bytes);
  }

  const Dag &D;
  const NodeId Old, New;
  const DenseMap<NodeId, unsigned> &EqualTo;
  DenseMap<unsigned, NodeId> OfOld, OfNew; // by number
  DenseSet<unsigned> Expanded;             // cannot be inputs
  std::set<unsigned> Cut;                  // are inputs now
};

} // namespace

SmallVector<Finding>
findDifferences(const Dag &D, ArrayRef<NodeId> Old, ArrayRef<NodeId> New,
                const DenseMap<NodeId, unsigned> &EqualTo) {
  SmallVector<Finding> Result;
  SmallVector<std::pair<NodeId, NodeId>> ToVisit;
  for (auto Pair : zip_equal(Old, New))
    ToVisit.push_back({std::get<0>(Pair), std::get<1>(Pair)});
  DenseSet<std::pair<NodeId, NodeId>> Seen;
  while (!ToVisit.empty()) {
    const auto Pair = ToVisit.pop_back_val();
    if (Pair.first == Pair.second || !Seen.insert(Pair).second)
      continue;
    Difference Difference(D, Pair.first, Pair.second, EqualTo);
    if (std::optional<Finding> F = Difference.find())
      Result.push_back(std::move(*F));
    append_range(ToVisit, Difference.inputs());
  }
  return Result;
}

} // namespace superopt
