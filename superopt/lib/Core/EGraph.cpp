#include "superopt/EGraph.h"
#include "llvm/Support/ErrorHandling.h"

using namespace llvm;

namespace superopt {

Node EGraph::canonicalize(Node N) const {
  if (!hasOperands(N.Opcode))
    return N;
  N = mapOperands(N, [&](ClassId C) { return find(C); });
  if (N.Opcode == Op::Shuffle)
    normalizeShuffle(N);
  if (N.Opcode == Op::Ternary)
    normalizeTernary(N);
  return N;
}

ClassId EGraph::add(Node N) {
  N = canonicalize(N);
  auto [It, Inserted] = Memo.try_emplace(N, Classes.size());
  if (!Inserted)
    return find(It->second);
  Parent.push_back(Classes.size());
  Classes.push_back({N});
  return It->second;
}

const Node *EGraph::constant(ClassId C) const {
  const Node *Result = nullptr;
  for (const Node &N : nodes(C)) {
    if (!isConstant(N.Opcode))
      continue;
    if (Result)
      report_fatal_error("superopt: two different constants are equal");
    Result = &N;
  }
  return Result;
}

bool EGraph::merge(ClassId A, ClassId B) {
  A = find(A);
  B = find(B);
  if (A == B)
    return false;
  assert(width(A) == width(B) && "merging values of different widths");
  if (Classes[A].size() < Classes[B].size())
    std::swap(A, B);
  Classes[A].append(Classes[B]);
  Classes[B].clear();
  Parent[B] = A;
  if (auto It = Facts.find(B); It != Facts.end()) {
    const BitFacts OfB = It->second; // by value, because the map changes
    Facts.erase(It);
    assume(A, OfB);
  }
  return true;
}

void EGraph::assume(ClassId C, const BitFacts &New) {
  auto [It, Inserted] = Facts.try_emplace(find(C), New);
  if (!Inserted && !(It->second == New))
    It->second = combineFacts(It->second, New);
}

void EGraph::rebuild() {
  // Merging classes can make nodes that use them equal, which merges further
  // classes. Blocks are small, so rescanning everything is fast enough.
  SmallVector<std::pair<ClassId, ClassId>> Equal;
  do {
    for (auto [Equal1, Equal2] : Equal)
      merge(Equal1, Equal2);
    Equal.clear();
    for (ClassId C = 0; C != Parent.size(); ++C)
      Parent[C] = find(C);

    Memo.clear();
    for (ClassId C = 0; C != Classes.size(); ++C) {
      erase_if(Classes[C], [&](Node &N) {
        N = canonicalize(N);
        auto [It, Inserted] = Memo.try_emplace(N, C);
        if (!Inserted && It->second != C)
          Equal.push_back({It->second, C});
        return !Inserted && It->second == C;
      });
    }
  } while (!Equal.empty());
}

} // namespace superopt
