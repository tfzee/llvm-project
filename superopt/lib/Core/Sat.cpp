#include "Sat.h"
#include "llvm/ADT/STLExtras.h"

using namespace llvm;

namespace superopt {

unsigned SatSolver::addVariable() {
  const unsigned V = Values.size();
  Values.push_back(IsOpen);
  Saved.push_back(false);
  Reasons.push_back(NoReason);
  Levels.push_back(0);
  Activity.push_back(0);
  HeapPosition.push_back(-1);
  Seen.push_back(false);
  Watches.resize(Watches.size() + 2);
  insert(V);
  return V;
}

void SatSolver::addClause(ArrayRef<Literal> New) {
  assert(level() == 0 && "only between searches");
  SmallVector<Literal, 8> Kept;
  for (Literal L : New) {
    if (valueOf(L) == IsTrue || is_contained(Kept, L ^ 1))
      return;
    if (valueOf(L) == IsOpen && !is_contained(Kept, L))
      Kept.push_back(L);
  }
  if (Kept.empty()) {
    IsContradictory = true;
  } else if (Kept.size() == 1) {
    assign(Kept[0], NoReason);
  } else {
    Clauses.push_back({unsigned(Literals.size()), unsigned(Kept.size())});
    append_range(Literals, Kept);
    addWatches(Clauses.size() - 1);
  }
}

void SatSolver::addWatches(unsigned Clause) {
  const Literal *L = &Literals[Clauses[Clause].First];
  Watches[L[0]].push_back({Clause, L[1]});
  Watches[L[1]].push_back({Clause, L[0]});
}

void SatSolver::assign(Literal L, unsigned Reason) {
  Values[L / 2] = !(L & 1);
  Reasons[L / 2] = Reason;
  Levels[L / 2] = level();
  Trail.push_back(L);
}

unsigned SatSolver::propagate() {
  while (NextToPropagate != Trail.size()) {
    const Literal False = Trail[NextToPropagate++] ^ 1;
    auto &List = Watches[False];
    unsigned Kept = 0;
    for (unsigned I = 0; I != List.size(); ++I) {
      const Watch W = List[I];
      if (valueOf(W.Other) == IsTrue) {
        List[Kept++] = W;
        continue;
      }
      Literal *L = &Literals[Clauses[W.Clause].First];
      if (L[0] == False)
        std::swap(L[0], L[1]);
      // Watch another literal that is not false, if there is one.
      const unsigned Size = Clauses[W.Clause].Size;
      unsigned Next = 2;
      if (valueOf(L[0]) != IsTrue)
        while (Next != Size && valueOf(L[Next]) == IsFalse)
          ++Next;
      if (valueOf(L[0]) != IsTrue && Next != Size) {
        std::swap(L[1], L[Next]);
        Watches[L[1]].push_back({W.Clause, L[0]}); // never the same list
        continue;
      }
      List[Kept++] = {W.Clause, L[0]};
      if (valueOf(L[0]) == IsTrue)
        continue;
      if (valueOf(L[0]) == IsFalse) {
        while (++I != List.size())
          List[Kept++] = List[I];
        List.truncate(Kept);
        return W.Clause;
      }
      assign(L[0], W.Clause);
    }
    List.truncate(Kept);
  }
  return NoReason;
}

void SatSolver::undo(unsigned Level) {
  if (level() <= Level)
    return;
  for (size_t I = Trail.size(); I-- != LevelStart[Level];) {
    const unsigned V = Trail[I] / 2;
    Saved[V] = Values[V];
    Values[V] = IsOpen;
    insert(V);
  }
  Trail.resize(LevelStart[Level]);
  LevelStart.resize(Level);
  NextToPropagate = Trail.size();
}

unsigned SatSolver::analyze(unsigned Conflict,
                            SmallVectorImpl<Literal> &Learned) {
  // Replace literals by their reasons until only one of this level is left.
  Learned.assign(1, 0);
  SmallVector<unsigned, 32> Marked;
  unsigned Open = 0;
  size_t Position = Trail.size();
  Literal Last = 0;
  for (unsigned Reason = Conflict;; Reason = Reasons[Last / 2]) {
    const Clause &C = Clauses[Reason];
    for (Literal L : ArrayRef(Literals).slice(C.First, C.Size)) {
      const unsigned V = L / 2;
      if ((Reason != Conflict && L == Last) || Seen[V] || Levels[V] == 0)
        continue;
      Seen[V] = true;
      Marked.push_back(V);
      raise(V);
      if (Levels[V] == level())
        ++Open;
      else
        Learned.push_back(L);
    }
    do
      Last = Trail[--Position];
    while (!Seen[Last / 2]);
    if (--Open == 0)
      break;
  }
  Learned[0] = Last ^ 1;
  // Drop what follows from the others.
  erase_if(Learned, [&](Literal L) {
    if (L == Learned[0] || Reasons[L / 2] == NoReason)
      return false;
    const Clause &C = Clauses[Reasons[L / 2]];
    return all_of(ArrayRef(Literals).slice(C.First, C.Size), [&](Literal R) {
      return R / 2 == L / 2 || Seen[R / 2] || Levels[R / 2] == 0;
    });
  });
  for (unsigned V : Marked)
    Seen[V] = false;

  if (Learned.size() == 1)
    return 0;
  auto *Highest = std::max_element(
      Learned.begin() + 1, Learned.end(),
      [&](Literal A, Literal B) { return Levels[A / 2] < Levels[B / 2]; });
  std::swap(Learned[1], *Highest);
  return Levels[Learned[1] / 2];
}

/// 1 1 2 1 1 2 4 1 1 2 1 1 2 4 8 ...
static uint64_t restartFactor(uint64_t I) {
  uint64_t Size = 1, Power = 0;
  while (Size < I + 1) {
    Size = 2 * Size + 1;
    ++Power;
  }
  while (Size - 1 != I) {
    Size = (Size - 1) / 2;
    --Power;
    I %= Size;
  }
  return uint64_t(1) << Power;
}

SatSolver::Answer SatSolver::solve(Literal Assumption, uint64_t MaxConflicts) {
  constexpr uint64_t FirstRestart = 100;
  const uint64_t End = Conflicts + MaxConflicts;
  uint64_t Restarts = 0, NextRestart = Conflicts + FirstRestart;
  SmallVector<Literal, 32> Learned;
  while (!IsContradictory) {
    if (const unsigned Conflict = propagate(); Conflict != NoReason) {
      ++Conflicts;
      if (level() == 0) {
        IsContradictory = true;
        break;
      }
      undo(analyze(Conflict, Learned));
      if (Learned.size() == 1) {
        assign(Learned[0], NoReason);
      } else {
        Clauses.push_back(
            {unsigned(Literals.size()), unsigned(Learned.size())});
        append_range(Literals, Learned);
        addWatches(Clauses.size() - 1);
        assign(Learned[0], Clauses.size() - 1);
      }
      Increment /= 0.95;
      continue;
    }
    if (Conflicts >= End) {
      undo(0);
      return Answer::Unknown;
    }
    if (Conflicts >= NextRestart) {
      NextRestart = Conflicts + FirstRestart * restartFactor(++Restarts);
      undo(0);
      continue;
    }
    Literal Next = Assumption;
    if (level() == 0) {
      if (valueOf(Assumption) == IsFalse)
        return Answer::No;
    } else {
      unsigned V;
      do {
        if (Heap.empty()) { // everything has a value
          undo(0);
          return Answer::Yes;
        }
        V = removeTop();
      } while (Values[V] != IsOpen);
      Next = 2 * V + !Saved[V];
    }
    LevelStart.push_back(Trail.size());
    if (valueOf(Next) == IsOpen)
      assign(Next, NoReason);
  }
  undo(0);
  return Answer::No;
}

void SatSolver::raise(unsigned Variable) {
  if ((Activity[Variable] += Increment) > 1e100) {
    for (double &A : Activity)
      A *= 1e-100;
    Increment *= 1e-100;
  }
  if (HeapPosition[Variable] >= 0)
    siftUp(HeapPosition[Variable]);
}

void SatSolver::siftUp(unsigned Position) {
  const unsigned V = Heap[Position];
  while (Position) {
    const unsigned Parent = (Position - 1) / 2;
    if (Activity[Heap[Parent]] >= Activity[V])
      break;
    Heap[Position] = Heap[Parent];
    HeapPosition[Heap[Position]] = Position;
    Position = Parent;
  }
  Heap[Position] = V;
  HeapPosition[V] = Position;
}

void SatSolver::siftDown(unsigned Position) {
  const unsigned V = Heap[Position];
  while (true) {
    unsigned Child = 2 * Position + 1;
    if (Child >= Heap.size())
      break;
    if (Child + 1 < Heap.size() &&
        Activity[Heap[Child + 1]] > Activity[Heap[Child]])
      ++Child;
    if (Activity[Heap[Child]] <= Activity[V])
      break;
    Heap[Position] = Heap[Child];
    HeapPosition[Heap[Position]] = Position;
    Position = Child;
  }
  Heap[Position] = V;
  HeapPosition[V] = Position;
}

void SatSolver::insert(unsigned Variable) {
  if (HeapPosition[Variable] >= 0)
    return;
  HeapPosition[Variable] = Heap.size();
  Heap.push_back(Variable);
  siftUp(Heap.size() - 1);
}

unsigned SatSolver::removeTop() {
  const unsigned Top = Heap.front(), Last = Heap.back();
  HeapPosition[Top] = -1;
  Heap.pop_back();
  if (!Heap.empty()) {
    Heap[0] = Last;
    HeapPosition[Last] = 0;
    siftDown(0);
  }
  return Top;
}

} // namespace superopt
