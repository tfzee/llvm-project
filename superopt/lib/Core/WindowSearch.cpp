#include "superopt/Check.h"
#include "superopt/Window.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVectorExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/ThreadPool.h"
#include "llvm/Support/raw_ostream.h"

using namespace llvm;

namespace superopt {

struct WindowSearch::Limits {
  unsigned Instructions = ~0u;
  unsigned Inputs = ~0u;
  unsigned Outputs = ~0u;
};

/// The instructions of a window and its connections to the rest of the block.
/// All lists are sorted.
struct WindowSearch::Cut {
  SmallVector<NodeId> Members;
  SmallVector<NodeId> Inputs;
  SmallVector<NodeId> Constants; // operands that the solver wants to know
  /// Those of them that no other instruction needs. Without them, the block
  /// loads one constant less.
  SmallVector<NodeId> OwnConstants;
  SmallVector<NodeId> Outputs;
};

class WindowSearch::Program {
public:
  Program(const Dag &D, ArrayRef<NodeId> Roots, const WindowSolver &Solver)
      : D(D), Solver(Solver), Roots(Roots.begin(), Roots.end()) {
    DenseSet<NodeId> Seen;
    for (NodeId Root : Roots) {
      for (NodeId Id : D.reachable(Root)) {
        const Node &N = D[Id];
        if (!Seen.insert(Id).second || N.Opcode == Op::Input)
          continue;
        // What the solver does not know stays outside of all windows, as
        // inputs and as users of outputs.
        if (Solver.supports(D, Id))
          Instructions.push_back(Id);
        const auto Operands = operands(N);
        for (auto [I, Operand] : enumerate(Operands))
          if (!is_contained(ArrayRef(Operands).take_front(I), Operand))
            Users[Operand].push_back(Id);
      }
    }
    sort(Instructions);
  }

  ArrayRef<NodeId> instructions() const { return Instructions; }

  /// The connections of a window, which may depend on itself.
  Cut connect(ArrayRef<NodeId> Members) const {
    Cut C;
    C.Members.assign(Members.begin(), Members.end());
    auto IsMember = [&](NodeId Id) { return binary_search(Members, Id); };
    const bool ShowConstants = Solver.wantsConstants();
    for (NodeId Id : Members) {
      for (NodeId Operand : operands(D[Id])) {
        if (IsMember(Operand))
          continue;
        const bool IsShown = ShowConstants && isConstant(D[Operand].Opcode);
        (IsShown ? C.Constants : C.Inputs).push_back(Operand);
      }
      if (Roots.contains(Id) || !all_of(users(Id), IsMember))
        C.Outputs.push_back(Id);
    }
    for (SmallVector<NodeId> *List : {&C.Inputs, &C.Constants}) {
      sort(*List);
      List->erase(unique(*List), List->end());
    }
    for (NodeId Id : C.Constants)
      if (!Roots.contains(Id) && all_of(users(Id), IsMember))
        C.OwnConstants.push_back(Id);
    return C;
  }

  /// Whether no input of the window depends on one of its outputs.
  bool isConvex(const Cut &C) const {
    // Operands have smaller ids, so nothing below the first member matters.
    SmallVector<NodeId> Stack(C.Inputs);
    DenseSet<NodeId> Seen;
    while (!Stack.empty()) {
      NodeId Id = Stack.pop_back_val();
      if (Id < C.Members.front() || !Seen.insert(Id).second)
        continue;
      if (binary_search(C.Members, Id))
        return false;
      append_range(Stack, operands(D[Id]));
    }
    return true;
  }

  /// Windows of related instructions within the limits, largest first. At most
  /// \p MaxPerSeedAndSize with the same first instruction and size. Sets
  /// \p LeftOut if there are more.
  std::vector<Cut> cutAll(const Limits &L, Kind Windows,
                          unsigned MaxPerSeedAndSize, bool &LeftOut) const {
    // Bounds the work on large blocks, where the number of windows explodes.
    constexpr unsigned MaxInstructions = 12;

    std::vector<Cut> Cuts;
    unsigned MaxSize = std::min(L.Instructions, MaxInstructions);
    LeftOut = MaxInstructions < L.Instructions &&
              MaxInstructions < Instructions.size();
    for (NodeId Seed : Instructions) {
      // All windows whose smallest member is Seed, one size after the other.
      std::set<SmallVector<NodeId>> Current = {{Seed}};
      for (unsigned Size = 2; Size <= MaxSize && !Current.empty(); ++Size) {
        std::set<SmallVector<NodeId>> Next;
        for (const SmallVector<NodeId> &Members : Current) {
          for (NodeId Id : related(Members)) {
            if (Id < Seed)
              continue;
            if (Next.size() >= MaxPerSeedAndSize) {
              LeftOut = true;
              continue;
            }
            SmallVector<NodeId> Larger = Members;
            Larger.insert(lower_bound(Larger, Id), Id);
            Next.insert(std::move(Larger));
          }
        }
        for (const SmallVector<NodeId> &Members : Next)
          if (Cut C = connect(Members);
              C.Inputs.size() <= L.Inputs && C.Outputs.size() <= L.Outputs &&
              isConvex(C) == (Windows == Kind::Independent))
            Cuts.push_back(std::move(C));
        Current = std::move(Next);
      }
    }
    stable_sort(Cuts, [](const Cut &A, const Cut &B) {
      return A.Members.size() > B.Members.size();
    });
    return Cuts;
  }

private:
  ArrayRef<NodeId> users(NodeId Id) const {
    auto It = Users.find(Id);
    return It == Users.end() ? ArrayRef<NodeId>() : ArrayRef(It->second);
  }

  /// Instructions connected to \p Members directly or by a common operand. The
  /// latter matters because the outputs of a window need not use each other.
  std::set<NodeId> related(ArrayRef<NodeId> Members) const {
    std::set<NodeId> Result;
    for (NodeId Id : Members) {
      Result.insert(users(Id).begin(), users(Id).end());
      for (NodeId Operand : operands(D[Id])) {
        if (D[Operand].Opcode != Op::Input)
          Result.insert(Operand);
        Result.insert(users(Operand).begin(), users(Operand).end());
      }
    }
    for (NodeId Id : Members)
      Result.erase(Id);
    for (auto It = Result.begin(); It != Result.end();)
      It = Solver.supports(D, *It) ? std::next(It) : Result.erase(It);
    return Result;
  }

  const Dag &D;
  const WindowSolver &Solver;
  DenseSet<NodeId> Roots;
  SmallVector<NodeId> Instructions; // sorted
  DenseMap<NodeId, SmallVector<NodeId, 2>> Users;
};

/// Copies the expression \p Root from one Dag to another. \p Map holds the
/// nodes that are already translated.
static NodeId copyExpression(const Dag &From, NodeId Root, Dag &To,
                             DenseMap<NodeId, NodeId> &Map) {
  for (NodeId Id : From.reachable(Root)) {
    if (Map.contains(Id))
      continue;
    const Node N = From[Id]; // by value: From and To may be the same
    Map[Id] = To.withOperands(N, [&](NodeId O) { return Map.lookup(O); });
  }
  return Map.lookup(Root);
}

/// Recomputes \p Roots with the outputs \p Old replaced by \p New, which are
/// nodes of \p Window. Its inputs stand for \p Inputs. Returns nothing if a new
/// output would depend on itself, which can only happen if an input depends on
/// an old output.
static std::optional<SmallVector<NodeId>>
replaceOutputs(Dag &D, ArrayRef<NodeId> Roots, ArrayRef<NodeId> Old,
               const Dag &Window, ArrayRef<NodeId> New,
               ArrayRef<NodeId> Inputs) {
  using Value = std::pair<unsigned, NodeId>; // whether in the window, and node
  DenseMap<Value, Value> Same;
  for (auto [From, To] : zip_equal(Old, New))
    Same[{0, From}] = {1, To};
  for (NodeId Output : New)
    for (NodeId Id : Window.reachable(Output))
      if (Window[Id].Opcode == Op::Input)
        Same[{1, Id}] = {0, Inputs[Window[Id].Lhs]};

  // Nothing for values that are not finished.
  DenseMap<Value, std::optional<NodeId>> Results;
  SmallVector<Value> Stack;
  for (NodeId Root : Roots)
    Stack.push_back({0, Root});
  while (!Stack.empty()) {
    const Value V = Stack.back();
    const auto It = Same.find(V);
    const Node N = (V.first ? Window : D)[V.second]; // by value: D grows
    SmallVector<Value, 3> Needed;
    if (It != Same.end())
      Needed.push_back(It->second);
    else
      for (NodeId Operand : operands(N))
        Needed.push_back({V.first, Operand});

    if (auto [Result, IsNew] = Results.try_emplace(V); !IsNew) {
      Stack.pop_back();
      if (Result->second)
        continue;
      Results[V] = It != Same.end()
                       ? *Results.lookup(It->second)
                       : D.withOperands(N, [&](NodeId Operand) {
                           return *Results.lookup({V.first, Operand});
                         });
      continue;
    }
    for (const Value &Operand : Needed) {
      const auto Known = Results.find(Operand);
      if (Known == Results.end())
        Stack.push_back(Operand);
      else if (!Known->second)
        return std::nullopt;
    }
  }
  return map_to_vector(Roots,
                       [&](NodeId Root) { return *Results.lookup({0, Root}); });
}

Window WindowSearch::makeWindow(const Cut &C,
                                const DenseMap<NodeId, unsigned> &Ready,
                                const Selection *Instructions) const {
  Window W;
  W.Width = D[C.Members.front()].Width;
  W.NumInputs = C.Inputs.size();
  DenseMap<NodeId, NodeId> Map;
  W.Costs.Latency = Options.Costs.Latency;
  // Solvers only compare times. Without the cycles before all inputs are ready,
  // the same code in several places is the same window. Constants do not wait
  // for inputs, so leave enough time to load them.
  constexpr unsigned TimeForConstants = 16;
  unsigned Start = C.Inputs.empty() ? 0 : ~0u;
  for (NodeId Id : C.Inputs)
    Start = std::min(Start, Ready.lookup(Id));
  Start -= std::min(Start, TimeForConstants);
  for (auto [Key, Id] : enumerate(C.Inputs)) {
    Map[Id] = W.D.input(Key, D[Id].Width);
    W.Costs.InputReady[Key] = Ready.lookup(Id) - Start;
    if (const unsigned Bytes = Instructions ? Instructions->maskBytes(Id) : 0) {
      W.Costs.Masks.Inputs[Key] = Bytes;
      W.D.assume(Key, uniformFacts(D[Id].Width, Bytes));
    }
    if (D[Id].Width != W.Width)
      W.Width = 0;
  }
  for (NodeId Id : C.Constants) {
    Map[Id] = W.D.withOperands(D[Id], 0, 0);
    const bool IsOwn = is_contained(C.OwnConstants, Id);
    if (!IsOwn || !Options.Costs.needsLoad(D[Id]))
      W.Costs.Available.insert(D[Id]);
  }
  if (Solver.wantsConstants())
    W.Costs.ConstantsBeforeLoop = Options.Costs.ConstantsBeforeLoop;
  for (NodeId Id : C.Members) {
    Map[Id] = W.D.withOperands(D[Id], [&](NodeId O) { return Map.lookup(O); });
    if (D[Id].Width != W.Width)
      W.Width = 0;
  }
  for (NodeId Id : C.Outputs)
    W.Outputs.push_back(Map.lookup(Id));
  if (Instructions) {
    W.Costs.Masks.CanMask = Options.Costs.Masks.CanMask;
    W.Costs.Masks.NeedsPositions = Options.Costs.Masks.NeedsPositions;
    W.Costs.Masks.Latency = Options.Costs.Masks.Latency;
    for (NodeId Id : C.Outputs) {
      const auto Steps = Instructions->masks(Id);
      const bool IsOnlyMask =
          !Instructions->vector(Id).IsNeeded && !Steps.empty();
      W.Costs.Masks.Roots.push_back(
          IsOnlyMask ? Steps.front().Result.ElementBytes : 0);
    }
  }
  if (W.Width)
    for (Op O : {Op::Zero, Op::Ones, Op::And, Op::Or, Op::Xor, Op::AndN})
      if (Options.IsSupported({O, static_cast<uint16_t>(W.Width), 0, 0}))
        W.AllowedOps.push_back(O);
  W.Current = cost(W.D, W.Outputs, W.Costs);
  return W;
}

bool WindowSearch::isProved(const Window &W, ArrayRef<NodeId> Outputs,
                            ArrayRef<NodeId> Candidate) const {
  if (Candidate.size() != Outputs.size())
    return false;
  for (auto [Old, New] : zip_equal(Outputs, Candidate)) {
    if (W.D[New].Width != W.D[Old].Width ||
        checkEquivalent(W.D, Old, New) != Verdict::Equal)
      return false;
    for (NodeId Id : W.D.reachable(New)) {
      const Node &N = W.D[Id];
      if (N.Opcode == Op::Input ? N.Lhs >= W.NumInputs
                                : !Options.IsSupported(N))
        return false;
    }
  }
  return true;
}

static void printRewrite(raw_ostream &OS, const Dag &D, ArrayRef<NodeId> Old,
                         ArrayRef<NodeId> New) {
  auto Print = [&](ArrayRef<NodeId> Values) {
    interleave(Values, OS, [&](NodeId Id) { print(OS, D, Id); }, "; ");
  };
  OS << "    ";
  Print(Old);
  OS << "\n      => ";
  Print(New);
  OS << '\n';
}

/// Everything about \p N but its operands.
static void describeOperation(raw_ostream &OS, const Window &W, const Node &N) {
  OS << unsigned(N.Opcode) << ',' << N.Width << ',' << unsigned(N.ElementBytes)
     << ',' << unsigned(N.Lane) << ',' << unsigned(N.Amount) << ',';
  if (N.Opcode == Op::Shuffle || N.Opcode == Op::Const)
    OS << toHex(ArrayRef(N.Mask).take_front(N.Width / 8));
  if (N.Opcode == Op::Const)
    OS << (W.Costs.Available.contains(N) ? "" : "!");
  if (N.Opcode == Op::Input)
    if (const unsigned Bytes = W.Costs.Masks.Inputs.lookup(N.Lhs))
      OS << 'k' << Bytes;
}

/// Which outputs of \p W only have to be in a mask register.
static void describeMasks(raw_ostream &OS, const Window &W) {
  for (const uint8_t Bytes : W.Costs.Masks.Roots)
    OS << " k" << unsigned(Bytes);
}

/// Everything that the result for a window depends on.
static std::string describe(const Window &W, StringRef Solver) {
  std::string Key = Solver.str();
  raw_string_ostream OS(Key);
  OS << ' ' << W.MinOps << ' ' << W.Costs.ConstantsBeforeLoop;
  describeMasks(OS, W);
  for (unsigned I = 0; I != W.NumInputs; ++I)
    OS << ' ' << W.D[I].Width << ':' << W.Costs.InputReady.lookup(I);
  std::set<NodeId> Nodes;
  for (NodeId Output : W.Outputs) {
    OS << " =" << Output;
    const SmallVector<NodeId> Needed = W.D.reachable(Output);
    Nodes.insert(Needed.begin(), Needed.end());
  }
  for (NodeId Id : Nodes) {
    const Node &N = W.D[Id];
    OS << ' ' << Id << ':' << N.Lhs << ',' << N.Rhs << ',' << N.Third << ',';
    describeOperation(OS, W, N);
  }
  return Key;
}

/// What a window computes, no matter when its inputs are ready or how its nodes
/// and inputs are numbered.
static std::string describeShape(const Window &W, StringRef Solver) {
  std::string Key = Solver.str();
  raw_string_ostream OS(Key);
  OS << ' ' << W.Costs.ConstantsBeforeLoop;
  describeMasks(OS, W);
  DenseMap<NodeId, unsigned> Numbers; // in the order in which we reach them
  auto Add = [&](auto &Self, NodeId Id) -> void {
    auto [It, IsNew] = Numbers.try_emplace(Id, Numbers.size());
    if (!IsNew) {
      OS << '#' << It->second << ' ';
      return;
    }
    describeOperation(OS, W, W.D[Id]);
    OS << '(';
    for (NodeId Operand : operands(W.D[Id]))
      Self(Self, Operand);
    OS << ')';
  };
  for (NodeId Output : W.Outputs) {
    OS << " =";
    Add(Add, Output);
  }
  return Key;
}

/// What is known about \p W from the same code with other inputs or at other
/// times. If nothing, but there is no shorter version, the bound of \p W says
/// so.
std::optional<SolveResult> WindowSearch::lookUp(Window &W,
                                                uint64_t MaxSteps) const {
  auto It = Cache.TimelessEntries.find(describeShape(W, Solver.name()));
  if (It == Cache.TimelessEntries.end())
    return std::nullopt;
  const WindowCache::Timeless &Known = It->second;
  switch (Known.Status) {
  case SolveStatus::Optimal:
  case SolveStatus::Smallest:
    W.MinOps = W.Current.Ops;
    return std::nullopt;
  case SolveStatus::NotFound:
    return SolveResult{SolveStatus::NotFound, {}};
  case SolveStatus::OutOfBudget:
    if (MaxSteps <= Known.MaxSteps)
      return SolveResult{SolveStatus::OutOfBudget, {}};
    return std::nullopt;
  case SolveStatus::Improved:
    break;
  }
  llvm_unreachable("has found something");
}

/// Solves \p W and proves the candidates. May run in any thread.
WindowSearch::Solution WindowSearch::solveNow(Window W,
                                              uint64_t MaxSteps) const {
  Solution S;
  S.Result = Solver.solve(W, MaxSteps);
  for (const SmallVector<NodeId> &Candidate : S.Result.Candidates)
    S.IsProved.push_back(isProved(W, W.Outputs, Candidate));
  S.W = std::move(W);
  return S;
}

/// The same as solveNow, but uses the time to solve some of the windows that
/// \p Next returns in other threads. They are probably needed soon. What
/// solveNow returns only depends on its arguments, so this changes nothing.
WindowSearch::Solution WindowSearch::solveAhead(Window W, uint64_t MaxSteps,
                                                NextWindow Next) {
  const std::string Key = describe(W, Solver.name());
  if (!Ahead.count(Key)) {
    ThreadPoolTaskGroup Tasks(*Options.Threads);
    unsigned NumTasks = 0;
    auto Start = [&](std::string Key, Window W) {
      auto [It, IsNew] = Ahead.try_emplace(std::move(Key));
      if (!IsNew)
        return;
      ++NumTasks;
      Tasks.async([this, MaxSteps, Result = &It->second,
                   W = std::make_shared<Window>(std::move(W))] {
        *Result = solveNow(std::move(*W), MaxSteps);
      });
    };
    Start(Key, std::move(W));
    // Most windows may be known already, so do not look at all of them.
    for (unsigned I = 0; I != 4 * BatchSize && NumTasks < BatchLeft; ++I) {
      std::optional<Window> Other = Next();
      if (!Other)
        break;
      if (isKnown(Cache.Entries.find(describe(*Other, Solver.name())),
                  MaxSteps) ||
          !Solver.check(*Other).empty() || lookUp(*Other, MaxSteps))
        continue;
      std::string OtherKey = describe(*Other, Solver.name());
      Start(std::move(OtherKey), std::move(*Other));
    }
    Tasks.wait();
  }
  const auto It = Ahead.find(Key);
  Solution S = std::move(It->second);
  Ahead.erase(It);
  return S;
}

/// Whether there is no need to solve a window again, with up to \p MaxSteps.
bool WindowSearch::isKnown(WindowCache::EntryMap::const_iterator It,
                           uint64_t MaxSteps) const {
  if (It == Cache.Entries.end() || !It->second)
    return false;
  const WindowCache::Entry &Known = *It->second;
  return Known.IsRejected || Known.MaxSteps >= MaxSteps ||
         Known.Status != SolveStatus::OutOfBudget;
}

/// Solves \p W and proves the answers, or looks them up. Returns null if the
/// solver rejects the window.
std::shared_ptr<const WindowCache::Entry> WindowSearch::solve(Window W,
                                                              NextWindow Next) {
  // The steps stay the same for some windows, so that they do not have to wait
  // for each other.
  if (BatchLeft == 0) {
    BatchLeft = BatchSize;
    BatchSteps = std::min(Options.WindowSteps, StepsLeft / FullWindows);
    Ahead.clear();
  }
  const uint64_t MaxSteps = BatchSteps;
  const auto Place =
      Cache.Entries.try_emplace(describe(W, Solver.name())).first;
  if (!isKnown(Place, MaxSteps)) {
    auto New = std::make_shared<WindowCache::Entry>();
    New->IsRejected = !Solver.check(W).empty();
    New->MaxSteps = MaxSteps;
    if (!New->IsRejected) {
      const std::string Shape = describeShape(W, Solver.name());
      if (std::optional<SolveResult> Known = lookUp(W, MaxSteps)) {
        New->Status = Known->Status;
      } else {
        // What the caller knows may only be true for these times.
        const bool HasBound = W.MinOps != 0;
        Solution S = Options.Threads ? solveAhead(std::move(W), MaxSteps, Next)
                                     : solveNow(std::move(W), MaxSteps);
        W = std::move(S.W);
        --BatchLeft;
        StepsLeft -= std::min(StepsLeft, S.Result.Steps);
        New->Status = S.Result.Status;
        if (S.Result.IsTimeless && !HasBound)
          Cache.TimelessEntries[Shape] = {S.Result.Status, MaxSteps};
        for (auto [Candidate, IsProved] :
             zip_equal(S.Result.Candidates, S.IsProved)) {
          if (!IsProved) {
            ++NumWrong;
            continue;
          }
          // Equally good ones would only make the graphs of all blocks larger.
          const Cost C = cost(W.D, Candidate, W.Costs);
          // Nor are those that only hold for masks true for other values.
          if (Candidate.size() == 1 && W.Costs.Masks.Inputs.empty() &&
              std::pair(C.Ops, C.Constants) <
                  std::pair(W.Current.Ops, W.Current.Constants))
            Cache.Proved.add(W.D, W.Outputs[0], Candidate[0]);
          New->Proved.push_back(std::move(Candidate));
        }
      }
    }
    New->W = std::move(W);
    Place->second = std::move(New);
  }
  return Place->second->IsRejected ? nullptr : Place->second;
}

/// Solves windows until one makes the block cheaper. Returns false if none do.
bool WindowSearch::improveOnce(SmallVector<NodeId> &Roots,
                               SmallVectorImpl<Equality> &Equalities,
                               Kind Windows, ArrayRef<NodeId> Overlapping) {
  Program P(D, Roots, Solver);
  if (P.instructions().empty())
    return false;

  const DenseMap<NodeId, unsigned> Ready = readyTimes(D, Roots, Options.Costs);
  std::optional<Selection> Instructions;
  if (Options.Costs.Masks && Solver.knowsMasks())
    Instructions.emplace(D, Roots, Options.Costs);
  const Selection *const Masks = Instructions ? &*Instructions : nullptr;

  // Ask about the whole block first. The objections tell how small the
  // windows have to be. Parts are needed even without objections, in case the
  // solver does not find the best version of the whole.
  std::vector<Cut> Cuts;
  Cut Whole = P.connect(P.instructions());
  Limits L;
  const SmallVector<Rejection> Rejections =
      Solver.check(makeWindow(Whole, Ready, Masks));
  for (const Rejection &R : Rejections) {
    switch (R.Reason) {
    case RejectReason::TooManyInstructions:
      L.Instructions = R.Limit;
      break;
    case RejectReason::TooManyInputs:
      L.Inputs = R.Limit;
      break;
    case RejectReason::TooManyOutputs:
      L.Outputs = R.Limit;
      break;
    case RejectReason::UnsupportedInstruction:
      break; // some of the windows will do without it
    }
  }
  if (Rejections.empty() && P.isConvex(Whole) == (Windows == Kind::Independent))
    Cuts.push_back(std::move(Whole));
  bool LeftOut;
  append_range(Cuts, P.cutAll(L, Windows, Options.Windows, LeftOut));
  if (!Overlapping.empty())
    erase_if(Cuts, [&](const Cut &C) {
      return none_of(C.Members,
                     [&](NodeId Id) { return binary_search(Overlapping, Id); });
    });
  if (SearchReport *Report = Options.Report) {
    Report->WindowsLeftOut |= LeftOut;
    Report->OnlyParts |= L.Instructions != ~0u;
  }

  Cost Best = Options.costOf(D, Roots);
  // Windows that cannot get smaller, by the instructions they contain.
  struct SmallestCut {
    const Cut *C;
    bool IsOptimal;
  };
  std::vector<SmallestCut> Smallest;
  DenseMap<NodeId, SmallVector<unsigned>> SmallestWith;

  // Whether a window is part of one that is optimal, and of one that is as
  // small as possible.
  auto PartOf = [&](const Cut &C) {
    std::pair<bool, bool> Result;
    if (auto It = SmallestWith.find(C.Members.front());
        It != SmallestWith.end())
      for (unsigned I : It->second)
        if (includes(Smallest[I].C->Members, C.Members)) {
          Result.second = true;
          Result.first |= Smallest[I].IsOptimal;
        }
    return Result;
  };
  auto KeyOf = [&](const Cut &C) {
    return CutKey{
        C.Members, C.Outputs, C.OwnConstants,
        map_to_vector(C.Inputs, [&](NodeId Id) { return Ready.lookup(Id); })};
  };
  auto WindowFor = [&](const Cut &C, bool IsSmallest) {
    Window W = makeWindow(C, Ready, Masks);
    if (IsSmallest)
      W.MinOps = W.Current.Ops;
    return W;
  };

  for (const Cut &C : Cuts) {
    // If a part could be improved, so could the whole.
    const auto [PartOfOptimal, PartOfSmallest] = PartOf(C);
    if (PartOfOptimal)
      continue;

    auto [Known, IsNew] =
        Finished.try_emplace(KeyOf(C), SolveStatus::OutOfBudget);
    // Candidates are only tried once in the same place.
    std::shared_ptr<const WindowCache::Entry> Solved;
    if (IsNew) {
      const Cut *Following = &C;
      Solved =
          solve(WindowFor(C, PartOfSmallest), [&]() -> std::optional<Window> {
            while (++Following != Cuts.data() + Cuts.size()) {
              const auto [IsOptimal, IsSmallest] = PartOf(*Following);
              if (!IsOptimal && !Finished.count(KeyOf(*Following)))
                return WindowFor(*Following, IsSmallest);
            }
            return std::nullopt;
          });
      if (!Solved)
        continue;
      Known->second = Solved->Status;
    }
    const SolveStatus Status = Known->second;
    if (IsNew) {
      NumOptimal += Status == SolveStatus::Optimal;
      NumSmallest += Status == SolveStatus::Smallest;
      NumNotFound += Status == SolveStatus::NotFound;
      NumOutOfBudget += Status == SolveStatus::OutOfBudget;
      if (SearchReport *Report = Options.Report) {
        Report->OutOfBudget += Status == SolveStatus::OutOfBudget;
        Report->MaybeSlow += Status == SolveStatus::Smallest;
      }
    }
    if (Status == SolveStatus::Optimal || Status == SolveStatus::Smallest) {
      for (NodeId Id : C.Members)
        SmallestWith[Id].push_back(Smallest.size());
      Smallest.push_back({&C, Status == SolveStatus::Optimal});
    }
    if (!Solved)
      continue;

    std::optional<SmallVector<NodeId>> NewRoots;
    for (const SmallVector<NodeId> &Candidate : Solved->Proved) {
      // Compute the outputs from the values the window's inputs stand for.
      DenseMap<NodeId, NodeId> ToBlock;
      for (auto [Key, Id] : enumerate(C.Inputs))
        ToBlock[Key] = Id; // they come first in a window
      for (auto [Old, New] : zip_equal(C.Outputs, Candidate))
        if (const NodeId Copy = copyExpression(Solved->W.D, New, D, ToBlock);
            Copy != Old)
          Equalities.push_back({Old, Copy});
      std::optional<SmallVector<NodeId>> Replaced =
          replaceOutputs(D, Roots, C.Outputs, Solved->W.D, Candidate, C.Inputs);
      if (!Replaced || (!Overlapping.empty() && History.Seen.count(*Replaced)))
        continue;
      SmallVector<NodeId> Changed = std::move(*Replaced);
      Cost New = cost(D, Changed, Options.Costs);
      if (Options.accepts(Changed, New, Best)) {
        if (Options.Log)
          printRewrite(*Options.Log, Solved->W.D, Solved->W.Outputs, Candidate);
        Best = Options.costOf(D, Changed);
        NewRoots = std::move(Changed);
      }
    }
    if (NewRoots) {
      ++NumImproved;
      History.Forks.push_back({std::move(Roots), C.Members});
      Roots = std::move(*NewRoots);
      return true;
    }
  }
  return false;
}

bool WindowSearch::run(SmallVector<NodeId> &Roots,
                       SmallVectorImpl<Equality> &Equalities, Kind Windows,
                       bool OnlyNew) {
  while (improveOnce(Roots, Equalities, Windows))
    if (!History.Seen.insert(Roots).second && OnlyNew)
      return false;
  return true;
}

bool WindowSearch::takeOther(const SearchHistory::Fork &F,
                             SmallVector<NodeId> &Roots,
                             SmallVectorImpl<Equality> &Equalities) {
  Roots = F.Roots;
  if (!improveOnce(Roots, Equalities, Kind::Independent, F.Members))
    return false;
  History.Seen.insert(Roots);
  return true;
}

void WindowSearch::printStatistics() const {
  *Options.Log << "  " << Solver.name() << ": " << Finished.size()
               << " windows, " << NumImproved << " improved, " << NumOptimal
               << " optimal, " << NumSmallest << " smallest, " << NumNotFound
               << " not found, " << NumOutOfBudget << " out of budget, "
               << NumWrong << " wrong answers\n";
}

} // namespace superopt
