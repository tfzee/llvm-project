#include "superopt/Equalities.h"
#include "superopt/Check.h"
#include "superopt/EGraph.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Process.h"
#include "llvm/Support/raw_ostream.h"
#include <map>

using namespace llvm;

namespace superopt {

/// Everything about \p N but its operands.
static Node operationOf(Node N) {
  const bool HasOne = N.Lhs == N.Rhs; // see normalizeShuffle()
  N.Lhs = 0;
  N.Rhs = N.Opcode == Op::Shuffle && !HasOne;
  N.Third = 0;
  return N;
}

namespace {

constexpr ClassId Unbound = ~ClassId(0);
using Binding = SmallVector<ClassId, 4>; // a class for every input

/// Finds the classes that have the inputs of a pattern.
class PatternMatcher {
public:
  PatternMatcher(const EGraph &G, const Dag &D) : G(G), D(D) {}

  void match(NodeId Pattern, ClassId C, const Binding &B,
             SmallVectorImpl<Binding> &Out) const {
    // Classes with many equal versions would give the same thing many times.
    constexpr size_t MaxMatches = 16;
    const Node &P = D[Pattern];
    if (P.Opcode == Op::Input) {
      if (G.width(C) != P.Width || (B[P.Lhs] != Unbound && B[P.Lhs] != C))
        return;
      Out.push_back(B);
      Out.back()[P.Lhs] = C;
      return;
    }
    const Node Operation = operationOf(P);
    for (const Node &N : G.nodes(C)) {
      if (Out.size() >= MaxMatches)
        return;
      if (P.Opcode == Op::Ternary && N.Opcode == Op::Ternary &&
          P.Width == N.Width) {
        matchTernary(P, N, B, Out);
        continue;
      }
      if (!NodeInfo::isEqual(Operation, operationOf(N)))
        continue;
      const auto Patterns = operands(P);
      auto Classes = operands(N);
      matchAll(Patterns, Classes, B, Out);
      if (isCommutative(P.Opcode) && Classes[0] != Classes[1]) {
        std::swap(Classes[0], Classes[1]);
        matchAll(Patterns, Classes, B, Out);
      }
    }
  }

private:
  /// The operands of both are sorted, but not in the same way.
  void matchTernary(const Node &P, const Node &N, const Binding &B,
                    SmallVectorImpl<Binding> &Out) const {
    SmallVector<unsigned, 3> Order = {0, 1, 2};
    const auto Patterns = operands(P), Classes = operands(N);
    do {
      uint8_t Columns[3];
      SmallVector<uint32_t, 3> Ordered;
      for (unsigned I = 0; I != 3; ++I) {
        Ordered.push_back(Classes[Order[I]]);
        Columns[Order[I]] = TernaryOperands[I];
      }
      if (uint8_t(evalTernary(N.Amount, Columns[0], Columns[1], Columns[2])) ==
          P.Amount)
        matchAll(Patterns, Ordered, B, Out);
    } while (std::next_permutation(Order.begin(), Order.end()));
  }

  void matchAll(ArrayRef<uint32_t> Patterns, ArrayRef<uint32_t> Classes,
                const Binding &B, SmallVectorImpl<Binding> &Out) const {
    if (Patterns.empty()) {
      Out.push_back(B);
      return;
    }
    SmallVector<Binding, 4> Partial;
    match(Patterns.front(), G.find(Classes.front()), B, Partial);
    for (const Binding &Next : Partial)
      matchAll(Patterns.drop_front(), Classes.drop_front(), Next, Out);
  }

  const EGraph &G;
  const Dag &D;
};

} // namespace

/// Adds an expression with inputs instead of classes.
static ClassId addExpression(EGraph &G, const Dag &D, NodeId Root) {
  DenseMap<NodeId, ClassId> Classes;
  for (NodeId Id : D.reachable(Root))
    Classes[Id] =
        G.add(mapOperands(D[Id], [&](NodeId O) { return Classes.lookup(O); }));
  return Classes.lookup(Root);
}

bool Equalities::isProved(Equality &E) {
  if (E.IsProved == State::Unchecked)
    E.IsProved = checkEquivalent(E.D, E.From, E.To) == Verdict::Equal
                     ? State::Proved
                     : State::Rejected;
  IsChanged |= E.IsProved == State::Rejected;
  return E.IsProved == State::Proved;
}

unsigned Equalities::apply(EGraph &G, unsigned MaxNodes) {
  return apply(G, MaxNodes, [](unsigned) { return true; });
}

unsigned Equalities::apply(EGraph &G, unsigned MaxNodes,
                           function_ref<bool(unsigned)> IsUsed) {
  if (All.empty())
    return 0;
  struct Match {
    unsigned Index;
    ClassId Class;
    Binding Inputs;
  };
  // Find all before applying any: that adds nodes to the classes.
  G.rebuild();
  std::vector<Match> Matches;
  SmallVector<Binding, 4> Found;
  for (ClassId C = 0; C != G.idBound(); ++C) {
    SmallVector<unsigned, 8> Candidates;
    for (const Node &N : G.nodes(C))
      if (auto It = ByOperation.find(operationOf(N)); It != ByOperation.end())
        append_range(Candidates, It->second);
    sort(Candidates);
    Candidates.erase(unique(Candidates), Candidates.end());
    for (unsigned Index : Candidates) {
      if (!IsUsed(Index))
        continue;
      Equality &E = All[Index];
      Found.clear();
      PatternMatcher(G, E.D).match(E.From, C, Binding(E.NumInputs, Unbound),
                                   Found);
      if (Found.empty() || !isProved(E))
        continue;
      for (Binding &B : Found)
        Matches.push_back({Index, C, std::move(B)});
    }
  }
  unsigned NumNew = 0;
  for (const Match &M : Matches) {
    if (G.numNodes() >= MaxNodes)
      break;
    const Equality &E = All[M.Index];
    DenseMap<NodeId, ClassId> Classes;
    for (NodeId Id : E.D.reachable(E.To)) {
      const Node &N = E.D[Id];
      Classes[Id] = N.Opcode == Op::Input ? G.find(M.Inputs[N.Lhs])
                                          : G.add(mapOperands(N, [&](NodeId O) {
                                              return Classes.lookup(O);
                                            }));
    }
    NumNew += G.merge(M.Class, Classes.lookup(E.To));
  }
  G.rebuild();
  return NumNew;
}

bool Equalities::follows(const Equality &E,
                         function_ref<bool(unsigned)> IsUsed) {
  constexpr unsigned MaxNodes = 1000, MaxRounds = 3;
  EGraph G;
  const ClassId Class = addExpression(G, E.D, E.From);
  for (unsigned Round = 0; Round != MaxRounds; ++Round)
    if (!apply(G, MaxNodes, IsUsed))
      break;
  return G.find(Class) == G.find(addExpression(G, E.D, E.To));
}

std::string Equalities::describe(const Equality &E) {
  std::string Result;
  raw_string_ostream OS(Result);
  // A test is narrower than its inputs.
  OS << E.D[0].Width << ": ";
  superopt::print(OS, E.D, E.From);
  OS << " = ";
  superopt::print(OS, E.D, E.To);
  return Result;
}

void Equalities::insert(Equality E) {
  if (!Known.insert(describe(E)).second)
    return;
  ByOperation[operationOf(E.D[E.From])].push_back(All.size());
  All.push_back(std::move(E));
}

void Equalities::add(const Dag &D, NodeId From, NodeId To) {
  if (From == To || !hasOperands(D[From].Opcode))
    return;
  Equality E;
  E.NumInputs = 0;
  E.IsProved = State::Proved;
  DenseMap<NodeId, NodeId> Copy;
  // Inputs first, so that they are the first nodes. See describe().
  for (NodeId Id : D.reachable(From))
    if (D[Id].Opcode == Op::Input)
      Copy[Id] = E.D.input(E.NumInputs++, D[Id].Width);
  if (E.NumInputs == 0)
    return; // the rules compute constants
  for (NodeId Root : {From, To})
    for (NodeId Id : D.reachable(Root)) {
      if (Copy.contains(Id))
        continue;
      // Any value is right for an input that From does not need, but the graph
      // has nothing to use for it.
      if (D[Id].Opcode == Op::Input)
        return;
      Copy[Id] =
          E.D.withOperands(D[Id], [&](NodeId O) { return Copy.lookup(O); });
    }
  E.From = Copy.lookup(From);
  E.To = Copy.lookup(To);
  if (E.From == E.To || follows(E, [](unsigned) { return true; }))
    return;
  insert(std::move(E));
  IsChanged = true;
}

namespace {

/// What it takes to compute one side of an equality.
struct Effort {
  unsigned Operations = 0, Constants = 0;
  DenseSet<Node, NodeInfo> Kinds;

  Effort(const Dag &D, NodeId Root) {
    for (NodeId Id : D.reachable(Root)) {
      const Node &N = D[Id];
      if (N.Opcode == Op::Input)
        continue;
      if (isConstant(N.Opcode)) {
        ++Constants;
        continue;
      }
      ++Operations;
      Kinds.insert(operationOf(N));
    }
  }
};

} // namespace

void Equalities::prune() {
  BitVector IsUsed(All.size(), true);
  for (auto [Index, E] : enumerate(All))
    if (E.IsProved == State::Rejected)
      IsUsed.reset(Index);

  // Several versions of the same code. A shorter one is only better everywhere
  // if it does not need other instructions than what it replaces.
  std::map<std::string, SmallVector<unsigned, 2>> BySource;
  for (unsigned Index : IsUsed.set_bits()) {
    const Equality &E = All[Index];
    std::string Source;
    raw_string_ostream OS(Source);
    OS << E.D[0].Width << ' ';
    superopt::print(OS, E.D, E.From);
    BySource[Source].push_back(Index);
  }
  for (const auto &[Source, Versions] : BySource) {
    if (Versions.size() < 2)
      continue;
    const Effort From(All[Versions[0]].D, All[Versions[0]].From);
    for (unsigned Better : Versions) {
      // It must not be only a claim.
      if (!IsUsed[Better] || !isProved(All[Better]))
        continue;
      const Effort New(All[Better].D, All[Better].To);
      for (unsigned Worse : Versions) {
        if (Worse == Better || !IsUsed[Worse])
          continue;
        const Effort Old(All[Worse].D, All[Worse].To);
        if (New.Operations <= Old.Operations &&
            New.Constants <= Old.Constants &&
            New.Operations + New.Constants < Old.Operations + Old.Constants &&
            all_of(
                New.Kinds,
                [&](const Node &N) {
                  return From.Kinds.contains(N) || Old.Kinds.contains(N);
                }))
          IsUsed.reset(Worse);
      }
    }
  }

  // Large ones first: small ones apply in more places.
  SmallVector<std::pair<unsigned, unsigned>> Order;
  for (unsigned Index : IsUsed.set_bits())
    Order.push_back({All[Index].D.reachable(All[Index].From).size(), Index});
  sort(Order, std::greater<>());
  for (auto [Size, Index] : Order) {
    IsUsed.reset(Index);
    if (!follows(All[Index], [&](unsigned I) { return IsUsed[I]; }))
      IsUsed.set(Index);
  }

  std::vector<Equality> Old = std::move(All);
  All.clear();
  Known.clear();
  ByOperation.clear();
  for (auto [Index, E] : enumerate(Old))
    if (IsUsed[Index] && E.IsProved != State::Rejected)
      insert(std::move(E));
}

// Files.

static constexpr StringLiteral Header = "superopt equalities, version 1";

/// Reads one line. Returns nothing if print() would not write it like that.
static std::optional<std::pair<NodeId, NodeId>> readLine(StringRef Line,
                                                         Dag &D) {
  auto [WidthText, Formulas] = Line.split(": ");
  auto [From, To] = Formulas.split(" = ");
  unsigned Width;
  if (WidthText.getAsInteger(10, Width) ||
      (Width != 128 && Width != 256 && Width != 512))
    return std::nullopt;
  // Inputs first, see add().
  constexpr unsigned MaxInputs = 26;
  unsigned NumInputs = 0;
  {
    Dag Names;
    const std::optional<NodeId> Root = parse(Names, From, Width);
    if (!Root)
      return std::nullopt;
    for (NodeId Id : Names.reachable(*Root))
      if (Names[Id].Opcode == Op::Input)
        NumInputs = std::max(NumInputs, Names[Id].Lhs + 1);
  }
  if (NumInputs == 0 || NumInputs > MaxInputs)
    return std::nullopt;
  for (unsigned I = 0; I != NumInputs; ++I)
    D.input(I, Width);
  const std::optional<NodeId> A = parse(D, From, Width),
                              B = parse(D, To, Width);
  if (!A || !B || *A == *B || !hasOperands(D[*A].Opcode) ||
      D[*A].Width != D[*B].Width)
    return std::nullopt;
  // Every input of both sides has to be one of the left side.
  SmallVector<bool, MaxInputs> IsNeeded(NumInputs, false);
  for (NodeId Id : D.reachable(*A))
    if (D[Id].Opcode == Op::Input)
      IsNeeded[D[Id].Lhs] = true;
  if (is_contained(IsNeeded, false) || any_of(D.reachable(*B), [&](NodeId Id) {
        return D[Id].Opcode == Op::Input && D[Id].Lhs >= NumInputs;
      }))
    return std::nullopt;
  return std::pair(*A, *B);
}

Error Equalities::read(StringRef Text) {
  auto [First, Rest] = Text.split('\n');
  if (First.trim() != Header)
    return createStringError("line 1: expected '" + Header + "'");
  for (unsigned Number = 2; !Rest.empty(); ++Number) {
    StringRef Line;
    std::tie(Line, Rest) = Rest.split('\n');
    Line = Line.trim();
    if (Line.empty() || Known.contains(Line))
      continue;
    Equality E;
    const auto Sides = readLine(Line, E.D);
    if (!Sides)
      return createStringError("line " + Twine(Number) + ": not an equality");
    std::tie(E.From, E.To) = *Sides;
    E.NumInputs = count_if(E.D.reachable(E.From), [&](NodeId Id) {
      return E.D[Id].Opcode == Op::Input;
    });
    E.IsProved = State::Unchecked;
    insert(std::move(E));
  }
  return Error::success();
}

void Equalities::print(raw_ostream &OS) const {
  std::vector<std::string> Lines;
  for (const Equality &E : All) {
    if (E.IsProved == State::Rejected)
      continue;
    std::string Line = describe(E);
    // The text does not say which register has which width.
    Dag D;
    const auto Sides = readLine(Line, D);
    if (Sides && all_of(E.D.reachable(E.From), [&](NodeId Id) {
          return E.D[Id].Width == E.D[0].Width || Id == E.From;
        }))
      Lines.push_back(std::move(Line));
  }
  sort(Lines);
  OS << Header << '\n';
  for (const std::string &Line : Lines)
    OS << Line << '\n';
}

Error Equalities::load(StringRef Path) {
  auto Buffer = MemoryBuffer::getFile(Path, /*IsText=*/true);
  if (std::error_code EC = Buffer.getError())
    return EC == std::errc::no_such_file_or_directory
               ? Error::success()
               : createFileError(Path, EC);
  if (Error E = read((*Buffer)->getBuffer()))
    return createFileError(Path, std::move(E));
  return Error::success();
}

Error Equalities::save(StringRef Path) {
  if (!IsChanged && sys::fs::exists(Path))
    return Error::success();
  // Not the file itself, because it is replaced.
  const std::string LockPath = (Path + ".lock").str();
  int Lock;
  if (std::error_code EC =
          sys::fs::openFileForWrite(LockPath, Lock, sys::fs::CD_OpenAlways))
    return createFileError(LockPath, EC);
  scope_exit Close([&] { sys::Process::SafelyCloseFileDescriptor(Lock); });
  if (std::error_code EC = sys::fs::lockFile(Lock))
    return createFileError(LockPath, EC);
  scope_exit Unlock([&] { sys::fs::unlockFile(Lock); });
  // Others may have added something since load().
  if (Error E = load(Path))
    return E;
  prune();
  return writeToOutput(Path, [&](raw_ostream &OS) {
    print(OS);
    return Error::success();
  });
}

} // namespace superopt
