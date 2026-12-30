#include "superopt/Optimize.h"
#include "superopt/Check.h"
#include "superopt/EGraph.h"
#include "superopt/Window.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/Sequence.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/SmallVectorExtras.h"
#include "llvm/Support/MathExtras.h"

using namespace llvm;

namespace superopt {

DenseMap<NodeId, unsigned> readyTimes(const Dag &D, ArrayRef<NodeId> Roots,
                                      const CostModel &Costs) {
  std::optional<Selection> Instructions;
  if (Costs.Masks)
    Instructions.emplace(D, Roots, Costs);
  DenseMap<NodeId, unsigned> Ready;
  for (NodeId Root : Roots) {
    for (NodeId Id : D.reachable(Root)) {
      auto [It, Inserted] = Ready.try_emplace(Id, 0);
      if (!Inserted)
        continue;
      const Node &N = D[Id];
      unsigned Start = 0;
      for (NodeId Operand : operands(N))
        Start = std::max(Start, Ready.lookup(Operand));
      It->second = Start + (Instructions ? Instructions->delay(Id, Costs)
                                         : Costs.delay(N));
    }
  }
  return Ready;
}

bool noneLater(ArrayRef<unsigned> A, ArrayRef<unsigned> B) {
  return all_of(zip_equal(A, B), [](const auto &Pair) {
    return std::get<0>(Pair) <= std::get<1>(Pair);
  });
}

bool Cost::operator<(const Cost &O) const {
  return Ops <= O.Ops && Constants <= O.Constants &&
         noneLater(Ready, O.Ready) &&
         (Ops != O.Ops || Constants != O.Constants || Ready != O.Ready);
}

/// How many foldable inputs need an instruction of their own: an instruction
/// has room for one, and no other may use the same value. \p Nodes are all that
/// the block needs, with their ids. Stores between the two are not considered.
static unsigned
countSeparateLoads(ArrayRef<std::pair<uint32_t, const Node *>> Nodes,
                   const CostModel &Costs) {
  if (Costs.FoldableInputs.empty())
    return 0;
  struct Load {
    unsigned Bytes; // as in CostModel::FoldableInputs
    unsigned Width;
    unsigned NumUses = 0;
  };
  DenseMap<uint32_t, Load> Loads;
  for (auto [Id, N] : Nodes)
    if (N->Opcode == Op::Input)
      if (auto It = Costs.FoldableInputs.find(N->Lhs);
          It != Costs.FoldableInputs.end())
        Loads.insert({Id, {It->second, N->Width}});
  for (auto [Id, N] : Nodes)
    for (uint32_t Operand : operands(*N))
      if (auto It = Loads.find(Operand); It != Loads.end())
        ++It->second.NumUses;
  unsigned Separate = Loads.size();
  for (auto [Id, N] : Nodes) {
    const auto Operands = operands(*N);
    Separate -= any_of(Operands, [&, N = N](uint32_t Operand) {
      auto It = Loads.find(Operand);
      return It != Loads.end() &&
             It->second.NumUses == unsigned(count(Operands, Operand)) &&
             canHoldInMemory(*N, Operand, It->second.Width, It->second.Bytes);
    });
  }
  return Separate;
}

namespace {

/// Adds up what a block needs, one value after the other. Ids are of nodes in a
/// Dag or of classes in an EGraph.
class CostCounter {
public:
  explicit CostCounter(const CostModel &Costs)
      : Costs(Costs), Busy(Costs.OtherUsage) {}

  /// Operands first, and each only once.
  void add(uint32_t Id, const Node &N) { Nodes.push_back({Id, &N}); }

  Cost finish(ArrayRef<uint32_t> Roots) {
    Total.Ops = countSeparateLoads(Nodes, Costs);
    std::optional<Selection> Instructions;
    if (Costs.Masks) {
      Instructions.emplace(Nodes, Roots, Costs);
      Total.Ops += Instructions->numInstructions();
    }
    auto Use = [&](ArrayRef<unsigned> Usage) {
      for (auto [Sum, Units] : zip_equal(Busy, Usage))
        Sum += Units;
    };
    for (auto [Id, N] : Nodes) {
      addTime(Id, *N,
              Instructions ? Instructions->delay(Id, Costs) : Costs.delay(*N));
      if (Instructions && !Instructions->isNeeded(Id))
        continue;
      Total.Constants += Costs.needsLoad(*N);
      if (!Costs.needsInstruction(*N))
        continue;
      Total.Ops += !Instructions;
      if (!Costs.Usage)
        continue;
      if (!Instructions || Instructions->needsOwnInstruction(Id))
        Use(Costs.Usage(*N));
      if (Instructions && Costs.Masks.Usage && Instructions->makesMask(Id))
        Use(Costs.Masks.Usage(N->Width));
    }
    unsigned Latency = 0;
    for (uint32_t Root : Roots) {
      Total.Ready.push_back(Ready.lookup(Root));
      Latency = std::max(Latency, Total.Ready.back());
    }
    Latency *= Costs.UnitsPerCycle;
    if (Costs.InLoop) {
      const unsigned Buffer = Costs.InLoop->BufferSize;
      if (!Buffer)
        Latency = 0;
      else if (Busy.front() < Buffer) // else iterations hardly overlap
        Latency = uint64_t(Latency) * Busy.front() / Buffer;
      Latency =
          std::max(Latency, longestRecurrence(Roots) * Costs.UnitsPerCycle);
    }
    Total.Time = Latency;
    for (unsigned Units : Busy)
      Total.Time = std::max(Total.Time, Units);
    return std::move(Total);
  }

private:
  static constexpr int NoPath = -1;

  /// Operands first.
  void addTime(uint32_t Id, const Node &N, unsigned Delay) {
    unsigned Start = 0;
    for (uint32_t Operand : operands(N))
      Start = std::max(Start, Ready.lookup(Operand));
    Ready[Id] = Start + Delay;
    if (Costs.InLoop && !Costs.InLoop->Dependencies.empty())
      addPaths(Id, N, Delay);
  }

  /// Updates Paths for a new value.
  void addPaths(uint32_t Id, const Node &N, unsigned Delay) {
    const ArrayRef<uint32_t> Inputs = Costs.InLoop->Inputs;
    SmallVector<int, 4> New;
    if (N.Opcode == Op::Input) {
      const auto *Input = find(Inputs, N.Lhs);
      if (Input == Inputs.end())
        return;
      New.assign(Inputs.size(), NoPath);
      New[Input - Inputs.begin()] = 0;
    }
    for (uint32_t Operand : operands(N)) {
      auto It = Paths.find(Operand);
      if (It == Paths.end())
        continue;
      New.resize(Inputs.size(), NoPath);
      for (auto [Longest, Path] : zip_equal(New, It->second))
        if (Path != NoPath)
          Longest = std::max(Longest, Path + int(Delay));
    }
    if (!New.empty())
      Paths[Id] = std::move(New);
  }

  /// The most cycles per iteration on any way from an input through the block
  /// and back to the same input, rounded up.
  unsigned longestRecurrence(ArrayRef<uint32_t> Roots) const {
    struct Step {
      unsigned From, To; // inputs
      int Latency;
      bool IsNextIteration;
    };
    const LoopModel &Loop = *Costs.InLoop;
    SmallVector<Step> Steps;
    unsigned Longest = 0;
    for (const auto &Dep : Loop.Dependencies) {
      auto It = Paths.find(Roots[Dep.Root]);
      if (It == Paths.end())
        continue;
      for (auto [From, Path] : enumerate(It->second)) {
        if (Path == NoPath)
          continue;
        const int Latency = Path + int(Dep.Latency);
        Steps.push_back(
            {unsigned(From), Dep.Input, Latency, Dep.IsNextIteration});
        Longest = std::max(Longest, unsigned(Latency));
      }
    }
    // Whether some way takes more than Cycles per iteration: then going around
    // it adds up without end.
    auto TakesLonger = [&](unsigned Cycles) {
      SmallVector<int64_t> Sum(Loop.Inputs.size(), 0);
      for (unsigned Round = 0; Round <= Loop.Inputs.size(); ++Round) {
        bool Changed = false;
        for (const Step &S : Steps) {
          const int64_t New =
              Sum[S.From] + S.Latency - int64_t(S.IsNextIteration) * Cycles;
          Changed |= New > Sum[S.To];
          Sum[S.To] = std::max(Sum[S.To], New);
        }
        if (!Changed)
          return false;
      }
      return true;
    };
    unsigned Low = 0, High = Longest * Loop.Inputs.size();
    while (Low < High) {
      const unsigned Middle = Low + (High - Low) / 2;
      if (TakesLonger(Middle))
        Low = Middle + 1;
      else
        High = Middle;
    }
    return Low;
  }

  const CostModel &Costs;
  Cost Total;
  SmallVector<std::pair<uint32_t, const Node *>> Nodes;
  DenseMap<uint32_t, unsigned> Ready;
  SmallVector<unsigned> Busy; // like CostModel::Usage
  /// The longest paths in cycles from each of LoopModel::Inputs, only for
  /// values that depend on one.
  DenseMap<uint32_t, SmallVector<int, 4>> Paths;
};

} // namespace

Cost cost(const Dag &D, ArrayRef<NodeId> Roots, const CostModel &Costs) {
  CostCounter Counter(Costs);
  DenseSet<NodeId> Seen;
  for (NodeId Root : Roots)
    for (NodeId Id : D.reachable(Root))
      if (Seen.insert(Id).second)
        Counter.add(Id, D[Id]);
  return Counter.finish(Roots);
}

bool OptimizeOptions::isCheaper(const Cost &New, const Cost &Best) const {
  if (New.Ops > Best.Ops || New.Time > Best.Time)
    return false;
  if (New.Ops == Best.Ops && New.Time == Best.Time)
    return New < Best;
  // What we pay adds up in the same way as what we save, so a series of
  // improvements is an improvement, too, and cannot go in circles.
  const unsigned Saved = Best.Ops - New.Ops;
  if (New.Constants > Best.Constants + (Costs.ConstantsBeforeLoop ? Saved : 0))
    return false;
  return all_of(seq(New.Ready.size()), [&](size_t Root) {
    return (Root < CanWait.size() && CanWait[Root]) ||
           New.Ready[Root] <= Best.Ready[Root];
  });
}

Cost OptimizeOptions::costOf(const Dag &D, ArrayRef<NodeId> Roots) const {
  Cost Result = cost(D, Roots, Costs);
  if (CountSpills)
    Result.Spills = CountSpills(Roots);
  return Result;
}

bool OptimizeOptions::accepts(ArrayRef<NodeId> Roots, const Cost &New,
                              const Cost &Best) const {
  const bool IsBetter = isCheaper(New, Best);
  const bool CanCompute = IsBetter && (!IsValid || IsValid(Roots));
  if (CanCompute) {
    const unsigned Spills = CountSpills ? CountSpills(Roots) : 0;
    if (Spills <= Best.Spills || New.Ops + Spills < Best.Ops + Best.Spills)
      return true;
  }
  if (Report && New.Ops < Best.Ops) {
    unsigned &Ops = CanCompute                       ? Report->TooManySpills
                    : IsBetter                       ? Report->Invalid
                    : New.Time > Best.Time           ? Report->TooSlow
                    : New.Constants > Best.Constants ? Report->TooManyConstants
                                                     : Report->TooLate;
    Ops = std::min(Ops, New.Ops);
  }
  return false;
}

namespace {

/// Picks one node for every class needed to compute the roots.
class Extractor {
public:
  Extractor(const EGraph &G, ArrayRef<ClassId> Roots,
            const OptimizeOptions &Options)
      : G(G), Roots(Roots), Options(Options), Choice(G.idBound(), nullptr) {}

  /// Starts with the smallest or with the fastest trees. Returns false if a
  /// root cannot be computed with the supported operations.
  bool run(bool StartFastest) {
    chooseCheapestTrees(StartFastest);
    if (any_of(Roots, [&](ClassId Root) { return !Choice[Root]; }))
      return false;
    improveSharing();
    return true;
  }

  /// Starts with code that is in the graph. \p Classes are those of its nodes.
  /// Returns false if it computes a value in two ways that depend on each
  /// other.
  bool run(const Dag &D, const DenseMap<NodeId, ClassId> &Classes) {
    for (auto [Id, C] : Classes) {
      const Node N =
          G.canonicalize(mapOperands(D[Id], [&, &Classes = Classes](NodeId O) {
            return Classes.lookup(O);
          }));
      Choice[G.find(C)] = find_if(G.nodes(G.find(C)), [&](const Node &O) {
        return NodeInfo::isEqual(N, O);
      });
    }
    if (!order())
      return false;
    improveSharing();
    return true;
  }

  SmallVector<NodeId> build(Dag &D) const {
    DenseMap<ClassId, NodeId> Ids;
    SmallVector<ClassId> Order = *order();
    for (ClassId C : Order) {
      Ids[C] =
          D.withOperands(*Choice[C], [&](ClassId O) { return Ids.lookup(O); });
    }
    return map_to_vector(Roots, [&](ClassId Root) { return Ids.lookup(Root); });
  }

private:
  bool usable(const Node &N) const {
    return N.Opcode == Op::Input || Options.IsSupported(N);
  }

  /// What it takes to compute a value if nothing is shared.
  struct TreeCost {
    uint64_t Ops = ~uint64_t(0); // large blocks can really reach this limit
    unsigned Ready = ~0u;        // but not this one
    uint64_t Constants = 0;      // may be free, but not better than none

    bool isPossible() const { return Ready != ~0u; }
  };

  /// Picks the node with the fewest operations per class, counting shared
  /// values repeatedly, or the one that is ready first.
  void chooseCheapestTrees(bool Fastest) {
    auto IsBetter = [&](const TreeCost &A, const TreeCost &B) {
      if (Fastest && A.Ready != B.Ready)
        return A.Ready < B.Ready;
      return std::tie(A.Ops, A.Ready, A.Constants) <
             std::tie(B.Ops, B.Ready, B.Constants);
    };
    SmallVector<TreeCost> Best(G.idBound());
    bool Changed;
    do {
      Changed = false;
      for (ClassId C = 0; C != G.idBound(); ++C) {
        for (const Node &N : G.nodes(C)) {
          if (!usable(N))
            continue;
          const auto Operands = operands(N);
          if (!all_of(Operands,
                      [&](ClassId O) { return Best[O].isPossible(); }))
            continue;
          TreeCost New{Options.Costs.needsInstruction(N), 0,
                       Options.Costs.needsLoad(N)};
          for (auto [I, Operand] : enumerate(Operands)) {
            const TreeCost &Part = Best[Operand];
            New.Ready = std::max(New.Ready, Part.Ready);
            if (is_contained(ArrayRef(Operands).take_front(I), Operand))
              continue;
            New.Ops = SaturatingAdd(New.Ops, Part.Ops);
            New.Constants = SaturatingAdd(New.Constants, Part.Constants);
          }
          New.Ready += Options.Costs.delay(N);
          if (IsBetter(New, Best[C])) {
            Best[C] = New;
            Choice[C] = &N;
            Changed = true;
          }
        }
      }
    } while (Changed);
  }

  /// Replaces single choices as long as that makes the whole block cheaper,
  /// this time counting shared values once.
  void improveSharing() {
    Cost Best = *cost();
    bool Changed;
    do {
      Changed = false;
      SmallVector<ClassId> Order = *order();
      for (ClassId C : Order) {
        for (const Node &N : G.nodes(C)) {
          const Node *Old = Choice[C];
          if (&N == Old || !usable(N))
            continue;
          Choice[C] = &N;
          std::optional<Cost> New = cost();
          if (New && Options.isCheaper(*New, Best)) {
            Best = *New;
            Changed = true;
          } else {
            Choice[C] = Old;
          }
        }
      }
    } while (Changed);
  }

  /// The chosen classes that the roots need, operands first. Nothing if the
  /// choices are cyclic or incomplete.
  std::optional<SmallVector<ClassId>> order() const {
    enum State : uint8_t { New, Active, Done };
    SmallVector<State> States(G.idBound(), New);
    SmallVector<ClassId> Order;
    SmallVector<ClassId> Stack(Roots);
    while (!Stack.empty()) {
      ClassId C = Stack.back();
      if (States[C] != New) {
        Stack.pop_back();
        if (States[C] == Active) {
          States[C] = Done;
          Order.push_back(C);
        }
        continue;
      }
      if (!Choice[C])
        return std::nullopt;
      States[C] = Active;
      for (ClassId Operand : operands(*Choice[C])) {
        if (States[Operand] == Active)
          return std::nullopt;
        if (States[Operand] == New)
          Stack.push_back(Operand);
      }
    }
    return Order;
  }

  std::optional<Cost> cost() const {
    std::optional<SmallVector<ClassId>> Order = order();
    if (!Order)
      return std::nullopt;
    CostCounter Counter(Options.Costs);
    for (ClassId C : *Order)
      Counter.add(C, *Choice[C]);
    return Counter.finish(Roots);
  }

  const EGraph &G;
  ArrayRef<ClassId> Roots;
  const OptimizeOptions &Options;
  SmallVector<const Node *> Choice;
};

/// Sorts chains of inserts into different elements so that the values that are
/// ready first go in first, which is the fastest order. Inserts that later ones
/// overwrite are dropped. Appends the proved equalities that make a chain
/// cheaper.
///
/// A rewrite rule that swaps two inserts could find the same, but it would fill
/// the graph with every subset of the elements.
void orderInserts(Dag &D, ArrayRef<NodeId> Roots, const CostModel &Costs,
                  SmallVectorImpl<WindowSearch::Equality> &Equalities) {
  DenseMap<NodeId, unsigned> Uses;
  SmallSetVector<NodeId, 16> Inserts;
  DenseSet<NodeId> Seen;
  for (NodeId Root : Roots) {
    ++Uses[Root];
    for (NodeId Id : D.reachable(Root)) {
      if (!hasOperands(D[Id].Opcode) || !Seen.insert(Id).second)
        continue;
      for (NodeId Operand : operands(D[Id]))
        ++Uses[Operand];
      if (isInsert(D[Id].Opcode))
        Inserts.insert(Id);
    }
  }
  // Intermediate values that something else needs too are not reordered: they
  // would have to be computed in addition.
  DenseSet<NodeId> Inner;
  for (NodeId Id : Inserts)
    if (Inserts.contains(D[Id].Lhs) && Uses.lookup(D[Id].Lhs) == 1)
      Inner.insert(D[Id].Lhs);

  const DenseMap<NodeId, unsigned> Ready = readyTimes(D, Roots, Costs);
  for (NodeId Last : Inserts) {
    if (Inner.contains(Last))
      continue;
    SmallVector<Node> Chain; // last insert first
    uint64_t Written = 0;    // bytes
    NodeId Base = Last;
    do {
      const Node &N = D[Base];
      uint64_t Bytes = maskTrailingOnes<uint64_t>(N.ElementBytes)
                       << N.firstByte();
      if (Bytes & ~Written) {
        if (Bytes & Written)
          break; // partly overwritten, so the order matters
        Chain.push_back(N);
        Written |= Bytes;
      }
      Base = N.Lhs;
    } while (Inner.contains(Base));

    std::reverse(Chain.begin(), Chain.end());
    stable_sort(Chain, [&](const Node &A, const Node &B) {
      return Ready.lookup(A.Rhs) < Ready.lookup(B.Rhs);
    });
    NodeId New = Base;
    for (const Node &N : Chain)
      New = D.withOperands(N, New, N.Rhs);
    if (cost(D, {New}, Costs) < cost(D, {Last}, Costs) &&
        checkLastOperations(D, Last, New) == Verdict::Equal)
      Equalities.push_back({Last, New});
  }
}

/// Rebuilds sums so that the values that are ready first are added first, which
/// is the fastest order. Appends the proved equalities that make a sum cheaper.
///
/// Like for inserts, a rewrite rule would fill the graph with all orders.
void orderSums(Dag &D, ArrayRef<NodeId> Roots, const CostModel &Costs,
               SmallVectorImpl<WindowSearch::Equality> &Equalities) {
  DenseMap<NodeId, unsigned> Uses;
  SmallSetVector<NodeId, 16> Sums;
  DenseSet<NodeId> Seen;
  for (NodeId Root : Roots) {
    ++Uses[Root];
    for (NodeId Id : D.reachable(Root)) {
      const Node &N = D[Id];
      if (!hasOperands(N.Opcode) || !Seen.insert(Id).second)
        continue;
      for (NodeId Operand : operands(N))
        ++Uses[Operand];
      if (isArithmetic(N.Opcode))
        Sums.insert(Id);
    }
  }
  // Parts of a larger sum that nothing else needs.
  auto IsPart = [&](NodeId Id, const Node &User) {
    return isArithmetic(D[Id].Opcode) &&
           D[Id].ElementBytes == User.ElementBytes && Uses.lookup(Id) == 1;
  };
  DenseSet<NodeId> Parts;
  for (NodeId Id : Sums)
    for (NodeId Operand : {D[Id].Lhs, D[Id].Rhs})
      if (IsPart(Operand, D[Id]))
        Parts.insert(Operand);

  struct Term {
    NodeId Id;
    bool IsNegated;
    unsigned Ready;
  };
  const DenseMap<NodeId, unsigned> Ready = readyTimes(D, Roots, Costs);
  for (NodeId Sum : Sums) {
    if (Parts.contains(Sum))
      continue;
    SmallVector<Term> Terms;
    SmallVector<std::pair<NodeId, bool>> Stack = {{Sum, false}};
    while (!Stack.empty()) {
      const auto [Id, IsNegated] = Stack.pop_back_val();
      const Node &N = D[Id];
      if (Id != Sum && !Parts.contains(Id)) {
        Terms.push_back({Id, IsNegated, Ready.lookup(Id)});
        continue;
      }
      Stack.push_back({N.Rhs, IsNegated != (N.Opcode == Op::Subtract)});
      Stack.push_back({N.Lhs, IsNegated});
    }
    if (Terms.size() < 3)
      continue;

    const unsigned Bytes = D[Sum].ElementBytes;
    while (Terms.size() > 1) {
      // Latest first, so that new terms are inserted near the end.
      stable_sort(Terms, [](const Term &A, const Term &B) {
        return A.Ready > B.Ready;
      });
      Term B = Terms.pop_back_val(), A = Terms.pop_back_val();
      if (A.IsNegated && !B.IsNegated)
        std::swap(A, B);
      const bool IsDifference = A.IsNegated != B.IsNegated;
      const NodeId New = D.arithmetic(IsDifference ? Op::Subtract : Op::Add,
                                      Bytes, A.Id, B.Id);
      Terms.push_back(
          {New, A.IsNegated, std::max(A.Ready, B.Ready) + Costs.delay(D[New])});
    }
    NodeId New = Terms[0].Id;
    if (Terms[0].IsNegated)
      New = D.arithmetic(Op::Subtract, Bytes,
                         D.constant(Op::Zero, D[Sum].Width), New);
    if (cost(D, {New}, Costs) < cost(D, {Sum}, Costs) &&
        checkLastOperations(D, Sum, New) == Verdict::Equal)
      Equalities.push_back({Sum, New});
  }
}

} // namespace

std::optional<SmallVector<NodeId>> optimize(Dag &D, ArrayRef<NodeId> Roots,
                                            const OptimizeOptions &Options) {
  EGraph G;
  unsigned NumAdded = 0; // nodes that do not come from the rules
  auto AddToGraph = [&](ArrayRef<NodeId> Values) {
    const unsigned Before = G.numNodes();
    DenseMap<NodeId, ClassId> Classes; // of everything the values need
    for (NodeId Value : Values) {
      for (NodeId Id : D.reachable(Value)) {
        Classes[Id] = G.add(
            mapOperands(D[Id], [&](NodeId O) { return Classes.lookup(O); }));
      }
    }
    NumAdded += G.numNodes() - Before;
    return Classes;
  };
  const DenseMap<NodeId, ClassId> Original = AddToGraph(Roots);
  // What is true for any value of a class. Values of other blocks that are
  // equal to an expression are in the same class as that.
  auto AddFacts = [&](ArrayRef<NodeId> Values,
                      const DenseMap<NodeId, ClassId> &Classes) {
    for (const auto &[Id, Facts] : bitFacts(D, Values))
      G.assume(Classes.lookup(Id), Facts);
  };
  AddFacts(Roots, Original);
  if (D.hasDefinitions()) {
    SetVector<NodeId> Values(Roots.begin(), Roots.end()), Inputs;
    for (unsigned I = 0; I != Values.size(); ++I) // grows
      for (NodeId Id : D.reachable(Values[I])) {
        if (D[Id].Opcode != Op::Input || !Inputs.insert(Id))
          continue;
        const std::optional<NodeId> Definition = D.definition(D[Id].Lhs);
        if (!Definition)
          continue;
        Values.insert(*Definition);
        const DenseMap<NodeId, ClassId> Classes = AddToGraph({Id, *Definition});
        AddFacts(*Definition, Classes);
        G.merge(Classes.lookup(Id), Classes.lookup(*Definition));
      }
  }

  WindowCache BlockCache;
  WindowCache &Cache = Options.Cache ? *Options.Cache : BlockCache;
  SmallVector<NodeId> Best(Roots);
  // Applies the rules and returns whether that made the block cheaper.
  auto Extract = [&] {
    // The rules that factor out common operands can grow the graph without
    // end. On random blocks, graphs 25 times larger gave no better results.
    const unsigned MaxNodes = std::max(200u, 10 * NumAdded);
    bool Finished = saturate(G, MaxNodes, Options.IsSupported);
    // What windows of other blocks or other places in this one have found.
    if (!Options.Solvers.empty() && Cache.Proved.apply(G, MaxNodes))
      Finished &= saturate(G, MaxNodes, Options.IsSupported);
    if (Options.Report)
      Options.Report->GraphFull |= !Finished;
    SmallVector<ClassId> Classes = map_to_vector(
        Roots, [&](NodeId Root) { return G.find(Original.lookup(Root)); });
    bool Improved = false;
    auto Try = [&](function_ref<bool(Extractor &)> Run) {
      Extractor E(G, Classes, Options);
      if (!Run(E))
        return;
      SmallVector<NodeId> New = E.build(D);
      if (!Options.accepts(New, cost(D, New, Options.Costs),
                           Options.costOf(D, Best)))
        return;
      Best = std::move(New);
      Improved = true;
    };
    // The smallest version may be too slow or load too many constants. Then the
    // fastest one, or single changes to the best one so far, can still be an
    // improvement.
    Try([](Extractor &E) { return E.run(/*StartFastest=*/false); });
    Try([](Extractor &E) { return E.run(/*StartFastest=*/true); });
    const DenseMap<NodeId, ClassId> Current = AddToGraph(Best);
    AddFacts(Best, Current);
    Try([&](Extractor &E) { return E.run(D, Current); });
    return Improved;
  };
  Extract();

  // Windows are only replaced as a whole, so start from supported code.
  auto IsSupported = [&](ArrayRef<NodeId> Values) {
    return all_of(Values, [&](NodeId Value) {
      return all_of(D.reachable(Value), [&](NodeId Id) {
        return D[Id].Opcode == Op::Input || Options.IsSupported(D[Id]);
      });
    });
  };
  if (!IsSupported(Best)) {
    if (Options.Report)
      Options.Report->UnsupportedByTarget = true;
    return std::nullopt;
  }

  // For parts of the block. Dependencies are between its roots and inputs.
  CostModel PartCosts = Options.Costs;
  PartCosts.InLoop.reset();
  auto Learn = [&](ArrayRef<WindowSearch::Equality> Equalities) {
    for (auto [Old, New] : Equalities) {
      const DenseMap<NodeId, ClassId> Classes = AddToGraph({Old, New});
      G.merge(Classes.lookup(Old), Classes.lookup(New));
    }
  };
  using Kind = WindowSearch::Kind;
  SearchHistory History;
  DenseSet<NodeId> TriedToNarrow;
  // Every use has its own steps, so that new ones take nothing from others.
  // The later ones find less, and get only a part.
  using Steps = SmallVector<uint64_t>; // by solver
  auto StepsFor = [&](unsigned Divisor) {
    return Steps(Options.Solvers.size(),
                 Options.WindowSteps * WindowSearch::FullWindows / Divisor);
  };
  auto MakeSearches = [&](Steps &StepsLeft) {
    std::vector<WindowSearch> Searches;
    for (auto [Solver, Left] : zip_equal(Options.Solvers, StepsLeft))
      Searches.emplace_back(D, *Solver, Options, Cache, History, Left);
    return Searches;
  };
  auto PrintStatistics = [&](ArrayRef<WindowSearch> Searches) {
    if (Options.Log)
      for (const WindowSearch &Search : Searches)
        Search.printStatistics();
  };

  Steps FirstSteps = StepsFor(1), DependentSteps = StepsFor(16),
        OtherSteps = StepsFor(4);
  std::vector<WindowSearch> Searches = MakeSearches(FirstSteps);
  std::vector<WindowSearch> Dependent = MakeSearches(DependentSteps);
  // Makes the best version cheaper as long as that is possible.
  auto Improve = [&] {
    while (true) {
      SmallVector<WindowSearch::Equality> Equalities;
      // Before the windows: this can remove whole operations from them.
      SmallVector<NodeId> Simpler =
          dropUnusedBits(D, Best, Options.Costs, Equalities);
      if (IsSupported(Simpler) &&
          Options.accepts(Simpler, cost(D, Simpler, Options.Costs),
                          Options.costOf(D, Best)))
        Best = std::move(Simpler);
      narrowElements(D, Best, Options, TriedToNarrow, Cache.NotNarrower,
                     Equalities);
      for (WindowSearch &Search : Searches)
        Search.run(Best, Equalities, Kind::Independent);
      orderInserts(D, Best, PartCosts, Equalities);
      orderSums(D, Best, PartCosts, Equalities);
      // The graph can combine what was found in different places.
      Learn(Equalities);
      if (!Equalities.empty() && Extract())
        continue;

      Equalities.clear();
      const SmallVector<NodeId> Before = Best;
      for (WindowSearch &Search : Dependent)
        Search.run(Best, Equalities, Kind::Dependent);
      Learn(Equalities);
      const bool Extracted = !Equalities.empty() && Extract();
      if (!Extracted && Best == Before)
        return;
    }
  };
  Improve();
  PrintStatistics(Searches);
  PrintStatistics(Dependent);

  // The first replacement that helps can prevent better ones. Go back and take
  // others there.
  unsigned NumVersions = 1;
  bool Improved = false;
  SmallVector<WindowSearch::Equality> Equalities;
  for (size_t I = 0;
       I != History.Forks.size() && NumVersions < Options.Versions; ++I) {
    const SearchHistory::Fork Fork = History.Forks[I]; // by value: they grow
    std::vector<WindowSearch> Others = MakeSearches(OtherSteps);
    SmallVector<NodeId> Other;
    if (none_of(Others, [&](WindowSearch &Search) {
          return Search.takeOther(Fork, Other, Equalities);
        }))
      continue;
    ++NumVersions;
    for (WindowSearch &Search : Others)
      if (!Search.run(Other, Equalities, Kind::Independent, /*OnlyNew=*/true))
        break;
    if (Options.accepts(Other, cost(D, Other, Options.Costs),
                        Options.costOf(D, Best))) {
      Best = std::move(Other);
      Improved = true;
    }
  }
  // Only once for all versions, because the rules can take long.
  Learn(Equalities);
  Improved |= !Equalities.empty() && Extract();
  if (Improved)
    Improve();
  if (Options.Log && NumVersions > 1)
    *Options.Log << "  " << NumVersions << " versions"
                 << (Improved ? ", improved\n" : "\n");

  if (!Options.isCheaper(cost(D, Best, Options.Costs),
                         cost(D, Roots, Options.Costs)))
    return std::nullopt;
  return Best;
}

} // namespace superopt
