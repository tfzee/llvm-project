// Reads SSA machine IR, looks for cheaper versions of the supported
// instructions in every block, proves them equivalent and prints the result.

#include "superopt/Check.h"
#include "superopt/FinalCode.h"
#include "superopt/Findings.h"
#include "superopt/Optimize.h"
#include "superopt/Window.h"
#include "superopt/X86Block.h"
#include "superopt/X86Evex.h"
#include "superopt/X86WriteIR.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/PostOrderIterator.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/Sequence.h"
#include "llvm/ADT/SmallVectorExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/CodeGen/MIRParser/MIRParser.h"
#include "llvm/CodeGen/MIRPrinter.h"
#include "llvm/CodeGen/MachineBlockFrequencyInfo.h"
#include "llvm/CodeGen/MachineBranchProbabilityInfo.h"
#include "llvm/CodeGen/MachineCycleAnalysis.h"
#include "llvm/CodeGen/MachineDominators.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineModuleInfo.h"
#include "llvm/CodeGen/MachinePostDominators.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/CodeGen/TargetInstrInfo.h"
#include "llvm/CodeGen/TargetSubtargetInfo.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/InitLLVM.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/LibraryOptionsContext.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/ThreadPool.h"
#include "llvm/Support/ToolOutputFile.h"
#include "llvm/Support/WithColor.h"
#include "llvm/Support/xxhash.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/Target/TargetOptions.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/SubtargetFeature.h"

using namespace llvm;
using namespace superopt;

static cl::OptionCategory Category("superopt options");

static cl::opt<std::string>
    InputFilename(cl::Positional,
                  cl::desc("<input .mir> (default: standard input)"),
                  cl::init("-"), cl::cat(Category));
static cl::opt<std::string>
    OutputFilename("o", cl::desc("Output filename (default: standard output)"),
                   cl::value_desc("filename"), cl::init("-"),
                   cl::cat(Category));
static cl::opt<std::string>
    CPU("mcpu",
        cl::desc("CPU to optimize for; only its instructions are generated "
                 "(default: native)"),
        cl::init("native"), cl::cat(Category));
static cl::opt<bool>
    RoundTrip("round-trip",
              cl::desc("Rewrite every block without optimizing it, to test "
                       "reading and writing machine code"),
              cl::cat(Category));
static cl::opt<bool> NoWindows("no-windows",
                               cl::desc("Only use the built-in rewrite rules"),
                               cl::cat(Category));
static const std::string WindowStepsHelp =
    "How long to work on one window, in solver steps (default: " +
    std::to_string(OptimizeOptions().WindowSteps) + ")";
static cl::opt<uint64_t> WindowSteps("window-steps", cl::desc(WindowStepsHelp),
                                     cl::init(OptimizeOptions().WindowSteps),
                                     cl::cat(Category));
static const std::string WindowsHelp =
    "How many windows to try for each operation that they can start with and "
    "each size. More of them cover large blocks better, but share the same "
    "steps (default: " +
    std::to_string(OptimizeOptions().Windows) + ")";
static cl::opt<unsigned> Windows("windows", cl::desc(WindowsHelp),
                                 cl::init(OptimizeOptions().Windows),
                                 cl::cat(Category));
static const std::string VersionsHelp =
    "How many versions of a block to search, each with other replacements "
    "than those before (default: " +
    std::to_string(OptimizeOptions().Versions) + ")";
static cl::opt<unsigned> Versions("versions", cl::desc(VersionsHelp),
                                  cl::init(OptimizeOptions().Versions),
                                  cl::cat(Category));
static cl::opt<unsigned>
    Threads("threads",
            cl::desc("How many windows to search at the same time. Does not "
                     "change the result (default: 0, one for each CPU core)"),
            cl::init(0), cl::cat(Category));
static cl::opt<bool> NoReuse(
    "no-reuse",
    cl::desc("Do not use what was found in other blocks, so that the result "
             "for a block does not depend on them. For tests and comparisons"),
    cl::cat(Category));
static cl::opt<std::string> EqualitiesFilename(
    "equalities",
    cl::desc(
        "Start with the equalities in this file if it exists, and add "
        "what was found in the end. Can be shared by several runs, also at "
        "the same time and for different CPUs"),
    cl::value_desc("filename"), cl::cat(Category));
static cl::opt<std::string> MissedFilename(
    "missed",
    cl::desc("Write what superopt does not support yet and where it gave up, "
             "one JSON object per block. benchmarks/run.py --missed shows a "
             "summary"),
    cl::value_desc("filename"), cl::cat(Category));
static cl::opt<std::string> FindingsFilename(
    "findings",
    cl::desc("Write every improvement as small changes that are true on their "
             "own, one JSON object for each. benchmarks/findings.py shows a "
             "summary"),
    cl::value_desc("filename"), cl::cat(Category));
static cl::opt<bool> PrintSettings(
    "settings", cl::desc("Print the options that change the result, and stop"),
    cl::cat(Category));
static cl::opt<bool>
    PrintCosts("costs",
               cl::desc("Print the latency and throughput of all supported "
                        "instructions, as used for --mcpu. See "
                        "benchmarks/costs.py"),
               cl::cat(Category));
static cl::opt<bool> Verbose("verbose", cl::desc("Report what was processed"),
                             cl::cat(Category));

[[noreturn]] static void fail(const Twine &Message) {
  WithColor::error(errs(), "superopt") << Message << '\n';
  exit(1);
}

/// What happened to one block, for --missed.
struct BlockReport {
  Coverage Code;
  SearchReport Search;
  unsigned Ops = 0;       // in the end
  unsigned OnlyRules = 0; // of these, not covered by the window search
  /// Of an improvement with no proof.
  unsigned Unproved = SearchReport::None;
  std::vector<std::string> Findings; // for --findings
};

/// All functions are for the same CPU, so these are created only once.
static SmallVector<WindowSolver *> windowSolvers(const MachineFunction &MF,
                                                 const Dag &D,
                                                 ArrayRef<NodeId> Values) {
  const std::vector<ShuffleInstruction> Shuffles = shuffleInstructions(MF);
  // Those with variable positions are not fixed shuffles.
  std::vector<Node> Elements = elementInstructions(MF), Fixed;
  for (const ShuffleInstruction &I : Shuffles)
    (I.N.Opcode == Op::Shuffle ? Fixed : Elements).push_back(I.N);
  static const std::unique_ptr<WindowSolver> Owned[] = {
      createTernarySolver(), createBruteForceSolver(),
      createShuffleSolver(Shuffles), createShuffleSolver(Shuffles, 512),
      createGeneralSolver(Elements, Fixed)};
  const auto &[Ternary, Logic, Small, Large, General] = Owned;
  SmallVector<WindowSolver *> Result;
  // CPUs with AVX-512 need fewer operations for logic.
  if (canEmit({Op::Ternary, 128, 0, 0}, MF))
    Result.push_back(Ternary.get());
  append_range(Result, ArrayRef({Logic.get(), Small.get()}));
  if (any_of(Values, [&](NodeId Value) {
        return any_of(D.reachable(Value),
                      [&](NodeId Id) { return D[Id].Width == 512; });
      }))
    Result.push_back(Large.get());
  Result.push_back(General.get());
  return Result;
}

/// What all blocks know from each other.
static WindowCache &sharedCache() {
  static WindowCache Cache;
  return Cache;
}

/// Null if one thread is enough.
static ThreadPoolInterface *threadPool() {
  if (Threads == 1)
    return nullptr;
  static DefaultThreadPool Pool(heavyweight_hardware_concurrency(Threads));
  return &Pool;
}

/// Compares \p A and \p B with what \p D says about inputs that other blocks
/// compute, if it does not work without that. \p EqualTo is as for
/// checkBlocks().
static SmallVector<Verdict>
checkWithDefinitions(Dag &D, ArrayRef<NodeId> A, ArrayRef<NodeId> B,
                     DenseMap<NodeId, unsigned> *EqualTo = nullptr) {
  SmallVector<Verdict> Result = checkBlocks(D, A, B, EqualTo);
  if (D.hasDefinitions() &&
      any_of(Result, [](Verdict V) { return V != Verdict::Equal; })) {
    const SmallVector<Verdict> Expanded =
        checkBlocks(D, D.expandInputs(A), D.expandInputs(B));
    for (auto [V, New] : zip_equal(Result, Expanded))
      if (V != Verdict::Equal)
        V = New;
  }
  return Result;
}

/// \p F as a JSON object, with what it costs according to \p Costs.
static std::string describe(const Finding &F, CostModel Costs,
                            const MachineBasicBlock &MBB) {
  // On its own, without the code around it.
  Costs.InputReady.clear();
  Costs.Available.clear();
  Costs.FoldableInputs.clear();
  Costs.ConstantsBeforeLoop = false;
  Costs.Masks.Inputs.clear();
  Costs.Masks.Roots.clear();
  llvm::fill(Costs.OtherUsage, 0);
  Costs.InLoop = std::nullopt;
  const MachineFunction &MF = *MBB.getParent();
  std::string Result;
  raw_string_ostream OS(Result);
  json::OStream J(OS);
  J.object([&] {
    J.attribute("function", MF.getName());
    J.attribute("block", MBB.getNumber());
    J.attribute("width", F.D[F.Old].Width);
    J.attribute("needs_facts", F.NeedsFacts);
    LLVMContext Context;
    Module M("finding", Context);
    M.setTargetTriple(MF.getTarget().getTargetTriple());
    M.setDataLayout(MF.getDataLayout());
    bool HasIR = true;
    for (auto [Name, Root] : {std::pair("old", F.Old), {"new", F.New}}) {
      std::string Formula;
      raw_string_ostream FormulaOS(Formula);
      print(FormulaOS, F.D, Root);
      const Cost C = cost(F.D, Root, Costs);
      J.attributeObject(Name, [&] {
        J.attribute("formula", Formula);
        J.attribute("operations", C.Ops);
        J.attribute("constants", C.Constants);
        J.attribute("cycles", C.Ready.front());
      });
      HasIR &= writeFunction(M, Name, MF.getSubtarget().getCPU(), F.D, Root,
                             F.NumInputs);
    }
    if (!HasIR || F.NeedsFacts)
      return;
    std::string IR;
    raw_string_ostream(IR) << M;
    J.attribute("ir", IR);
    // What the code has to return according to our model, to check all of it.
    constexpr unsigned Words = MaxBytes / 8;
    J.attributeArray("samples", [&] {
      for (unsigned Sample = 0; Sample != 4; ++Sample) {
        auto Input = [&](uint32_t Key, unsigned Word) -> uint64_t {
          const support::ulittle32_t Seed[] = {support::ulittle32_t(Sample),
                                               support::ulittle32_t(Key),
                                               support::ulittle32_t(Word)};
          const uint64_t Random = xxh3_64bits(
              ArrayRef(reinterpret_cast<const uint8_t *>(Seed), sizeof(Seed)));
          // Small numbers as well, for shifts and positions.
          return Sample % 2 ? Random & 0x0f0f0f0f0f0f0f0f : Random;
        };
        auto Hex = [](ArrayRef<uint64_t> Value, unsigned Bytes) {
          SmallVector<uint8_t, MaxBytes> Data;
          for (unsigned I = 0; I != Bytes; ++I)
            Data.push_back(Value[I / 8] >> I % 8 * 8);
          return toHex(Data, /*LowerCase=*/true);
        };
        J.object([&] {
          J.attributeArray("inputs", [&] {
            for (unsigned Key = 0; Key != F.NumInputs; ++Key)
              J.value(
                  Hex(map_to_vector(seq(Words),
                                    [&](unsigned I) { return Input(Key, I); }),
                      MaxBytes));
          });
          J.attribute("result", Hex(evaluate(F.D, F.Old, Words, Input),
                                    F.D[F.Old].Width / 8));
        });
      }
    });
  });
  return Result;
}

/// Replaces the root values of \p Block by cheaper ones. Returns false if none
/// were found or the equivalence proof was too large.
///
/// With \p IgnoreRegisters, they are found as if there were always enough.
static bool optimizeBlock(X86Block &Block, Dag &D, const MachineBasicBlock &MBB,
                          const CostModel &Costs, ArrayRef<bool> CanWait,
                          bool IgnoreRegisters, BlockReport &Report) {
  const MachineFunction &MF = *MBB.getParent();
  SmallVector<NodeId> Old = map_to_vector(
      Block.Roots, [](const X86Block::Root &Root) { return Root.Value; });

  OptimizeOptions Options;
  Options.IsSupported = [&](const Node &N) { return canEmit(N, MF); };
  Options.IsValid = [&](ArrayRef<NodeId> Values) {
    return canExport(MBB, Block, D, Values);
  };
  Options.Costs = Costs;
  if (!IgnoreRegisters)
    Options.CountSpills = [&](ArrayRef<NodeId> Values) {
      return countSpills(MBB, Block, D, Values, Costs.ConstantsBeforeLoop);
    };
  Options.CanWait.assign(CanWait.begin(), CanWait.end());
  if (!NoWindows)
    Options.Solvers = windowSolvers(MF, D, Old);
  Options.WindowSteps = WindowSteps;
  Options.Windows = Windows;
  Options.Versions = Versions;
  if (!NoReuse)
    Options.Cache = &sharedCache();
  Options.Threads = threadPool();
  Options.Report = &Report.Search;
  if (Verbose)
    Options.Log = &errs();
  std::optional<SmallVector<NodeId>> New = optimize(D, Old, Options);
  if (!New)
    return false;
  // The rules are proved, so this only guards against bugs in the e-graph.
  const Cost Better = cost(D, *New, Costs);
  bool AllProved = true;
  DenseMap<NodeId, unsigned> EqualTo;
  for (auto [Value, NewValue, V] :
       zip_equal(Old, *New, checkWithDefinitions(D, Old, *New, &EqualTo))) {
    if (V == Verdict::Different)
      fail(MF.getName() + ": optimizer produced a wrong result");
    if (V == Verdict::Unknown) {
      NewValue = Value;
      AllProved = false;
    }
  }
  if (!AllProved) {
    // What is left may share less with the old values than it did with the new
    // ones.
    Report.Unproved = Better.Ops;
    const bool IsBetter =
        Options.accepts(*New, cost(D, *New, Costs), Options.costOf(D, Old));
    if (Verbose)
      errs() << "  dropped " << (IsBetter ? "a part of " : "")
             << "an improvement: no proof\n";
    if (!IsBetter)
      return false;
  }
  for (auto [Root, Value] : zip_equal(Block.Roots, *New))
    Root.Value = Value;
  if (!FindingsFilename.empty())
    for (const Finding &F : findDifferences(D, Old, *New, EqualTo))
      Report.Findings.push_back(describe(F, Costs, MBB));

  DenseMap<unsigned, NodeId> Originals;
  for (NodeId Root : Old)
    for (NodeId Id : D.reachable(Root))
      Originals.try_emplace(EqualTo.lookup(Id), Id);
  for (auto [Id, Number] : EqualTo)
    if (auto It = Originals.find(Number);
        It != Originals.end() && It->second != Id)
      Block.Originals[Id] = It->second;
  return true;
}

/// Writes \p Report as one line. \p Frequency is how often the block runs for
/// each call of the function, as LLVM estimates it.
static void writeReport(raw_ostream &OS, const MachineBasicBlock &MBB,
                        const BlockReport &Report, double Frequency) {
  const TargetInstrInfo &TII = *MBB.getParent()->getSubtarget().getInstrInfo();
  const Coverage &Code = Report.Code;
  const SearchReport &Search = Report.Search;
  json::OStream J(OS);
  J.object([&] {
    J.attribute("function", MBB.getParent()->getName());
    J.attribute("block", MBB.getNumber());
    J.attribute("frequency", Frequency);
    J.attribute("scalar", Code.Scalar);
    J.attribute("moves", Code.Moves);
    J.attribute("modelled", Code.Modelled);
    J.attributeArray("missed", [&] {
      for (const MissedInstruction &M : Code.Missed)
        J.object([&] {
          J.attribute("opcode", TII.getName(M.Opcode));
          J.attribute("reason", M.Reason);
          J.attribute("neighbour", M.IsNeighbour);
        });
    });
    // Only what applies. Numbers are how many instructions, windows or values.
    J.attributeObject("limits", [&] {
      auto Count = [&](StringRef Name, unsigned Number) {
        if (Number)
          J.attribute(Name, Number);
      };
      Count("operations only covered by rules, not by windows",
            Report.OnlyRules);
      Count("block only searched in parts", Search.OnlyParts);
      Count("more windows than we try", Search.WindowsLeftOut);
      Count("windows out of budget", Search.OutOfBudget);
      Count("windows without a search for a faster order", Search.MaybeSlow);
      Count("e-graph is full", Search.GraphFull);
      Count("improvement dropped, no proof",
            Report.Unproved != SearchReport::None);
      Count("CPU lacks an instruction for the block",
            Search.UnsupportedByTarget);
      Count("values from supported code in other blocks", Code.FromOtherBlocks);
    });
    // How many more operations we could save without these constraints.
    J.attributeObject("rejected", [&] {
      auto Saved = [&](StringRef Name, unsigned Ops) {
        if (Ops < Report.Ops)
          J.attribute(Name, Report.Ops - Ops);
      };
      Saved("a value would be ready later", Search.TooLate);
      Saved("would take longer", Search.TooSlow);
      Saved("needs more constants", Search.TooManyConstants);
      Saved("needs more registers", Search.TooManySpills);
      Saved("needs an input too early", Search.Invalid);
      Saved("no proof", Report.Unproved);
    });
  });
  OS << '\n';
}

namespace {

/// What we need to know about a function to process its blocks.
struct FunctionInfo {
  MachineCycleInfo Loops;
  MachineBranchProbabilityInfo Probabilities;
  std::optional<MachineBlockFrequencyInfo> Frequencies;
  MachineDominatorTree Dominators;
  MachinePostDominatorTree PostDominators;
  SmallVector<const MachineBasicBlock *> Order; // operands first
  FunctionFacts Facts;

  explicit FunctionInfo(MachineFunction &MF)
      : Dominators(MF), PostDominators(MF), Facts(MF) {
    Loops.compute(MF);
    Frequencies.emplace(MF, Probabilities, Loops);
    append_range(Order, ReversePostOrderTraversal<MachineFunction *>(&MF));
  }
  double frequency(const MachineBasicBlock &MBB) const {
    return Frequencies->getBlockFreqRelativeToEntryBlock(&MBB);
  }
};

struct BlockResult {
  bool IsChanged = false;
  bool IsUnsupported = false; // the CPU lacks an instruction
  unsigned Modelled = 0;      // instructions, if the block changed
  Cost Old, New;              // the same
  /// Whether the block may not have enough registers, before or after.
  bool Spills = false;
  /// Whether there is a version with fewer operations that needs more
  /// registers.
  bool HasOtherVersion = false;
  std::vector<std::string> Findings; // see BlockReport
};

} // namespace

/// How many instructions of \p MBB take time.
static unsigned countInstructions(const MachineBasicBlock &MBB) {
  return count_if(MBB, [](const MachineInstr &MI) {
    return !MI.isDebugInstr() && !MI.isTransient();
  });
}

/// Improves one block. Writes a report to \p Missed if it is not null.
static BlockResult processBlock(MachineBasicBlock &MBB,
                                const FunctionInfo &Info, bool IgnoreRegisters,
                                raw_ostream *Missed) {
  MachineFunction &MF = *MBB.getParent();
  const MachineCycleInfo &Loops = Info.Loops;
  BlockResult Result;
  Dag D;
  const unsigned NumInstructions = countInstructions(MBB);
  const SavedBlock Original(MBB);
  const SmallVector<UnfoldedLoad> Loads = unfoldLoads(MBB);
  X86Block Block = importBlock(MBB, D);
  Info.Facts.addTo(D, MBB);
  BlockReport Report;
  // Now, because the block will change.
  if (Missed)
    Report.Code = coverage(MBB, Block, Loads);
  auto Values = [&] {
    return map_to_vector(Block.Roots,
                         [](const X86Block::Root &Root) { return Root.Value; });
  };
  scope_exit Write([&] {
    if (!Missed)
      return;
    DenseSet<NodeId> Counted;
    const SmallVector<NodeId> Needed = Values();
    const auto Solvers = windowSolvers(MF, D, Needed);
    for (NodeId Value : Needed)
      for (NodeId Id : D.reachable(Value))
        if (isInstruction(D[Id]) && Counted.insert(Id).second)
          Report.OnlyRules += hasOperands(D[Id].Opcode) &&
                              none_of(Solvers, [&](const WindowSolver *Solver) {
                                return Solver->supports(D, Id);
                              });
    writeReport(*Missed, MBB, Report, Info.frequency(MBB));
  });
  if (Block.Modelled.empty()) {
    restoreLoads(MBB, Loads);
    return Result;
  }
  const auto Loop = Loops.getCycle(&MBB);
  const bool IsInLoop = Loop.isValid() && Loops.isReducible(Loop);
  LoopAround Around;
  SmallVector<const MachineBasicBlock *> Others; // that run whenever MBB does
  if (IsInLoop) {
    Around.Header = Loops.getHeader(Loop);
    copy_if(
        Info.Order, std::back_inserter(Around.Blocks),
        [&](const MachineBasicBlock *B) { return Loops.contains(Loop, B); });
    copy_if(Around.Blocks, std::back_inserter(Others),
            [&](const MachineBasicBlock *B) {
              return B != &MBB && Loops.getCycle(B) == Loop &&
                     (Info.Dominators.dominates(B, &MBB) ||
                      Info.PostDominators.dominates(B, &MBB));
            });
  }
  CostModel Costs =
      costModel(MBB, Block, D, Others, IsInLoop ? &Around : nullptr);
  for (const UnfoldedLoad &L : Loads)
    if (!L.IsConstant)
      Costs.FoldableInputs.insert(
          {L.Load->getOperand(0).getReg().id(), L.Bytes});
  SmallVector<bool> CanWait;
  if (IsInLoop) {
    // MachineLICM moves constants to where the loop is entered. That does not
    // help blocks that run less often than that.
    const MachineBasicBlock *Before = Loops.getCyclePredecessor(Loop);
    Costs.ConstantsBeforeLoop =
        Before && Info.frequency(MBB) > Info.frequency(*Before);
    CanWait = rootsThatCanWait(Block, MF.getRegInfo(),
                               [&](const MachineBasicBlock &Other) {
                                 return Loops.contains(Loop, &Other);
                               });
  }
  auto Spills = [&] {
    return countSpills(MBB, Block, D, Values(), Costs.ConstantsBeforeLoop) != 0;
  };
  Result.Old = cost(D, Values(), Costs);
  Result.Spills = !RoundTrip && Spills();
  const bool Improved =
      !RoundTrip &&
      optimizeBlock(Block, D, MBB, Costs, CanWait, IgnoreRegisters, Report);
  Result.HasOtherVersion = Report.Search.TooManySpills != SearchReport::None;
  Result.Findings = std::move(Report.Findings);
  Result.New = cost(D, Values(), Costs);
  Report.Ops = Result.New.Ops;
  // Costs are those of the code that exportBlock writes. That can use masks
  // better than the original code, even for the same values.
  const bool OnlyMasks = !RoundTrip && !Improved && !Block.Masks.empty() &&
                         !hasSlowShuffles(MF, Block, D);
  if (!RoundTrip && !Improved && !OnlyMasks && !hasSlowShuffles(MF, Block, D)) {
    restoreLoads(MBB, Loads);
    return Result;
  }
  Result.Spills |= !RoundTrip && Spills();
  if (!exportBlock(MBB, Block, D)) {
    Result.IsUnsupported = true;
    restoreLoads(MBB, Loads);
    return Result;
  }
  Result.IsChanged = true;
  Result.Modelled = Block.Modelled.size();

  X86Block After = importBlock(MBB, D);
  Info.Facts.addTo(D, MBB);
  SmallVector<NodeId> Wanted, Found;
  SmallVector<NodeId> Flags;
  for (const X86Block::Root &Root : After.Roots)
    if (Root.isFlag())
      Flags.push_back(Root.Value);
  unsigned NumFlags = 0;
  for (const X86Block::Root &Root : Block.Roots) {
    std::optional<NodeId> Value;
    if (Root.isFlag()) {
      if (NumFlags != Flags.size())
        Value = Flags[NumFlags++];
    } else if (Root.MaskBytes) {
      Value = findMask(After, Root.Reg, {Root.Value, Root.MaskBytes}, D);
    } else {
      // A value that left the general purpose registers and came back.
      const MachineInstr *Def = MF.getRegInfo().getVRegDef(Root.Reg);
      const Node &N = D[Root.Value];
      if (N.Opcode == Op::Input && Def && Def->isFullCopy() &&
          Def->getOperand(1).getReg() == Register(N.Lhs))
        Value = Root.Value;
      else
        Value = findValue(After, Root.Reg, MF.getRegInfo(), D);
    }
    if (!Value || D[*Value].Width != D[Root.Value].Width)
      fail(MF.getName() + ": lost a value of block " + Twine(MBB.getNumber()));
    Wanted.push_back(Root.Value);
    Found.push_back(*Value);
  }
  defineReadInputs(D, After, MF.getRegInfo(), Wanted, Found);
  // The new code can use the lower half of a wide register where the old one
  // used all of it, or the other way around.
  if (any_of(checkWithDefinitions(D, expandWidened(After, D, Wanted),
                                  expandWidened(After, D, Found)),
             [](Verdict V) { return V != Verdict::Equal; }))
    fail(MF.getName() + ": could not prove block " + Twine(MBB.getNumber()) +
         " equivalent");
  // Only now, because the model does not cover other operands in memory.
  foldLoads(MBB, Loads);
  if (OnlyMasks && countInstructions(MBB) >= NumInstructions) {
    Original.restore();
    Result.IsChanged = false;
  }
  return Result;
}

namespace {

/// A block with new code, and what it was before.
struct ChangedBlock {
  MachineBasicBlock *MBB;
  std::unique_ptr<SavedBlock> Old;
  BlockResult Result;
};

} // namespace

/// Whether the function still fits together after \p MBB went back from code
/// that defined \p Before to older code. Other blocks may use constants that
/// only the new code loads, or no longer have a value that the old code needs.
static bool isComplete(const MachineBasicBlock &MBB,
                       ArrayRef<Register> Before) {
  const MachineRegisterInfo &MRI = MBB.getParent()->getRegInfo();
  auto IsDefined = [&](Register Reg) { return !MRI.def_empty(Reg); };
  return all_of(Before,
                [&](Register Reg) {
                  return IsDefined(Reg) || MRI.use_nodbg_empty(Reg);
                }) &&
         all_of(MBB, [&](const MachineInstr &MI) {
           return MI.isDebugInstr() ||
                  all_of(MI.all_uses(), [&](const MachineOperand &MO) {
                    return !MO.getReg().isVirtual() || MO.isUndef() ||
                           IsDefined(MO.getReg());
                  });
         });
}

/// Only the final code shows what later passes make of a change. Goes back to
/// the old code in blocks where that is faster, last one first, and removes
/// them from \p Changed. \p NewCost is that of the function now, if known.
static void dropSlowBlocks(
    SmallVectorImpl<ChangedBlock> &Changed, std::optional<double> NewCost,
    function_ref<std::optional<double>(const MachineFunction &)> GetFinalCost) {
  if (Changed.empty())
    return;
  const MachineFunction &MF = *Changed.front().MBB->getParent();
  SmallVector<std::unique_ptr<SavedBlock>> New =
      map_to_vector(Changed, [](const ChangedBlock &C) {
        return std::make_unique<SavedBlock>(*C.MBB);
      });
  if (!NewCost)
    NewCost = GetFinalCost(MF);
  for (const ChangedBlock &C : Changed)
    C.Old->restore();
  const std::optional<double> OldCost = GetFinalCost(MF);
  for (const auto &Code : New)
    Code->restore();
  if (Verbose && NewCost && OldCost)
    errs() << "  final cost: " << format("%.2f -> %.2f\n", *OldCost, *NewCost);
  if (!NewCost || !OldCost || *NewCost <= *OldCost)
    return;

  for (unsigned I = Changed.size(); I-- > 0;) {
    const ChangedBlock &C = Changed[I];
    SmallVector<Register> Defined;
    for (const MachineInstr &MI : *C.MBB)
      for (const MachineOperand &Def : MI.all_defs())
        if (Def.getReg().isVirtual())
          Defined.push_back(Def.getReg());
    C.Old->restore();
    if (isComplete(*C.MBB, Defined)) {
      const std::optional<double> Cost = GetFinalCost(MF);
      if (Cost && *Cost < *NewCost) {
        if (Verbose)
          errs() << "  dropped the changes in block " << C.MBB->getNumber()
                 << format(", final cost %.2f\n", *Cost);
        NewCost = Cost;
        Changed.erase(Changed.begin() + I);
        continue;
      }
    }
    New[I]->restore();
  }
}

/// Removes instructions of \p MF without a use that are not in \p Before, which
/// had none from the start. New code can use something else than what it needed
/// from other blocks.
static void removeUnused(MachineFunction &MF,
                         const DenseSet<Register> &Before) {
  MachineRegisterInfo &MRI = MF.getRegInfo();
  bool Changed = true;
  while (Changed) {
    Changed = false;
    for (MachineBasicBlock &MBB : reverse(MF))
      for (MachineInstr &MI : make_early_inc_range(reverse(MBB))) {
        if (MI.isDebugInstr() || MI.getNumExplicitDefs() == 0 ||
            (MI.isCopy() && MI.getOperand(1).getReg().isPhysical()) ||
            !MI.isDead(MRI) ||
            any_of(MI.all_defs(), [&](const MachineOperand &Def) {
              return Before.contains(Def.getReg());
            }))
          continue;
        for (const MachineOperand &Def : MI.all_defs())
          if (Def.getReg().isVirtual())
            MRI.markUsesInDebugValueAsUndef(Def.getReg());
        MI.eraseFromParent();
        Changed = true;
      }
  }
}

/// Writes reports to \p Missed and \p Findings if they are not null. \p Compile
/// compiles a function to the end, and returns its finalCost().
static void processFunction(
    MachineFunction &MF, raw_ostream *Missed, raw_ostream *Findings,
    function_ref<std::optional<double>(const MachineFunction &)> Compile) {
  if (!MF.getRegInfo().isSSA())
    fail(MF.getName() + ": machine code is not in SSA form");

  const EvexForms Forms(MF);
  auto GetFinalCost = [&](const MachineFunction &) {
    std::optional<double> Result;
    Forms.whileRestored([&] { Result = Compile(MF); });
    return Result;
  };
  const FunctionInfo Info(MF);
  DenseSet<Register> UnusedBefore;
  for (const MachineBasicBlock &MBB : MF)
    for (const MachineInstr &MI : MBB)
      for (const MachineOperand &Def : MI.all_defs())
        if (Def.getReg().isVirtual() &&
            MF.getRegInfo().use_nodbg_empty(Def.getReg()))
          UnusedBefore.insert(Def.getReg());
  unsigned Modelled = 0, Unsupported = 0;
  // Cycles are when the last root of each changed block is ready.
  struct {
    unsigned Ops = 0, Cycles = 0;
  } Old, New;
  auto Add = [](auto &Total, const Cost &C) {
    Total.Ops += C.Ops;
    if (!C.Ready.empty())
      Total.Cycles += *max_element(C.Ready);
  };

  std::optional<double> CurrentCost; // of the function up to now, if known
  SmallVector<ChangedBlock> Changed;
  for (MachineBasicBlock &MBB : MF) {
    struct Version {
      BlockResult Result;
      std::unique_ptr<SavedBlock> Code;
      std::optional<double> FinalCost = std::nullopt;
    };
    auto Save = [&] { return std::make_unique<SavedBlock>(MBB); };
    std::unique_ptr<SavedBlock> Original = Save();
    const bool HasOtherLoads = !RoundTrip && canMergeLoads(MBB);
    BlockResult Result =
        processBlock(MBB, Info, /*IgnoreRegisters=*/false, Missed);

    // The estimate of what spills is too rough to rely on it for small
    // changes. So if there are not enough registers, compile all versions.
    SmallVector<Version, 3> Versions;
    if (Result.IsChanged && Result.Spills)
      Versions.push_back({Result, Save()});
    if (Result.HasOtherVersion) {
      if (Versions.empty() && Result.IsChanged)
        Versions.push_back({Result, Save()});
      Original->restore();
      const BlockResult Other =
          processBlock(MBB, Info, /*IgnoreRegisters=*/true, nullptr);
      if (Other.IsChanged)
        Versions.push_back({Other, Save()});
    }
    // Merged loads only pay off if the large numbers they are made into go
    // away. The model thinks that the original code has them, too, so its costs
    // say nothing.
    if (HasOtherLoads) {
      // Nor do those of LLVM: for some CPUs, they are too high for loads that
      // extend. So the block must not get longer either.
      const unsigned Before = countInstructions(MBB);
      std::unique_ptr<SavedBlock> Now = Save();
      Original->restore();
      mergeLoads(MBB);
      const BlockResult Other =
          processBlock(MBB, Info, /*IgnoreRegisters=*/false, nullptr);
      if (Other.IsChanged && countInstructions(MBB) <= Before) {
        if (Versions.empty() && Result.IsChanged)
          Versions.push_back({Result, std::move(Now)});
        Versions.push_back({Other, Save()});
      } else if (Versions.empty()) {
        Now->restore();
      }
    }
    if (!Versions.empty()) {
      Original->restore();
      Versions.push_back({{}, Save(), CurrentCost});
      for (Version &V : Versions) {
        if (V.FinalCost)
          continue;
        V.Code->restore();
        V.FinalCost = GetFinalCost(MF);
      }
      if (Verbose) {
        errs() << "  final cost of all versions:";
        for (const Version &V : Versions)
          errs() << ' ' << format("%.1f", V.FinalCost.value_or(0));
        errs() << '\n';
      }
      // The first one unless another one is better. The last one is the
      // original code, also if we rely on the estimate and it found nothing.
      const Version *Best =
          Result.IsChanged ? Versions.begin() : &Versions.back();
      if (all_of(Versions, [](const Version &V) { return V.FinalCost; }))
        Best = min_element(Versions, [](const Version &A, const Version &B) {
          return *A.FinalCost < *B.FinalCost;
        });
      Best->Code->restore();
      Result = Best->Result;
      CurrentCost = Best->FinalCost;
    } else if (Result.IsChanged) {
      CurrentCost = std::nullopt;
    }

    Unsupported += Result.IsUnsupported;
    if (Result.IsChanged)
      Changed.push_back({&MBB, std::move(Original), Result});
  }
  if (!RoundTrip)
    dropSlowBlocks(Changed, CurrentCost, GetFinalCost);
  if (!Changed.empty() && !RoundTrip)
    removeUnused(MF, UnusedBefore);
  Forms.restore();
  for (const ChangedBlock &C : Changed) {
    if (Findings)
      for (const std::string &F : C.Result.Findings)
        *Findings << F << '\n';
    Modelled += C.Result.Modelled;
    Add(Old, C.Result.Old);
    Add(New, C.Result.New);
  }

  if (!MF.verify(nullptr, "superopt output", &errs(), /*AbortOnError=*/false))
    fail(MF.getName() + ": generated invalid code");
  if (!Verbose)
    return;
  errs() << MF.getName() << ": ";
  if (RoundTrip)
    errs() << Modelled << " instructions modelled, " << Unsupported
           << " blocks unsupported by the CPU\n";
  else if (Old.Ops)
    errs() << Old.Ops << " -> " << New.Ops << " operations, ready after "
           << Old.Cycles << " -> " << New.Cycles << " cycles\n";
  else
    errs() << "nothing to improve\n";
}

int main(int Argc, char **Argv) {
  InitLLVM X(Argc, Argv);
  InitializeAllTargetInfos();
  InitializeAllTargets();
  InitializeAllTargetMCs();

  cl::LibraryOptionsContext Options;
  cl::HideUnrelatedOptions(Category);
  cl::parseCommandLineOptions(Options, ArrayRef(Argv, Argc),
                              "Superoptimizer for X86 machine IR\n");

  if (PrintSettings) {
    outs() << "window-steps " << WindowSteps << ", windows " << Windows
           << ", versions " << Versions;
    for (const cl::opt<bool> *Flag : {&NoWindows, &NoReuse, &RoundTrip})
      if (*Flag)
        outs() << ", " << Flag->ArgStr;
    if (!EqualitiesFilename.empty())
      outs() << ", equalities " << EqualitiesFilename;
    outs() << '\n';
    return 0;
  }

  std::string CPUName = CPU;
  SubtargetFeatures Features;
  if (CPU == "native") {
    CPUName = sys::getHostCPUName().str();
    for (const auto &[Feature, Enabled] : sys::getHostCPUFeatures())
      Features.AddFeature(Feature, Enabled);
  }

  auto Buffer = PrintCosts ? MemoryBuffer::getMemBuffer("--- |\n"
                                                        "  define void @f() {\n"
                                                        "    ret void\n"
                                                        "  }\n"
                                                        "...\n"
                                                        "---\n"
                                                        "name: f\n"
                                                        "...\n")
                           : MemoryBuffer::getFileOrSTDIN(InputFilename,
                                                          /*IsText=*/true);
  if (std::error_code EC = Buffer.getError())
    fail(InputFilename + ": " + EC.message());

  LLVMContext Context(&Options);
  std::unique_ptr<MIRParser> Parser =
      createMIRParser(std::move(*Buffer), Context);
  if (!Parser)
    fail("could not read " + InputFilename);

  std::unique_ptr<TargetMachine> TM;
  auto SetTarget = [&](StringRef TripleName,
                       StringRef) -> std::optional<std::string> {
    Triple TT(TripleName.empty() ? sys::getDefaultTargetTriple()
                                 : TripleName.str());
    if (!TT.isX86())
      fail("unsupported target " + TT.str());
    std::string Error;
    const Target *T = TargetRegistry::lookupTarget(TT, Error);
    if (!T)
      fail(Error);
    TM.reset(T->createTargetMachine(TT, CPUName, Features.getString(),
                                    TargetOptions(), std::nullopt, std::nullopt,
                                    CodeGenOptLevel::Aggressive));
    if (!TM->getMCSubtargetInfo().isCPUStringValid(CPUName))
      fail("unknown CPU '" + CPUName + "'");
    return TM->createDataLayout().getStringRepresentation();
  };
  std::unique_ptr<Module> M = Parser->parseIRModule(SetTarget);
  if (!M)
    return 1;
  M->setTargetTriple(TM->getTargetTriple());

  // The selected CPU wins over whatever the input was compiled for. Functions
  // that it cannot run stay as they are. Libraries have some for newer CPUs.
  SmallPtrSet<const Function *, 8> ForOtherCPUs;
  for (Function &F : *M) {
    SmallVector<StringRef> Needed;
    F.getFnAttribute("target-features").getValueAsString().split(Needed, ',');
    if (any_of(Needed, [&](StringRef Feature) {
          return Feature.starts_with("+") &&
                 !TM->getMCSubtargetInfo().checkFeatures(Feature);
        })) {
      ForOtherCPUs.insert(&F);
      continue;
    }
    F.removeFnAttr("tune-cpu");
    F.addFnAttr("target-cpu", CPUName);
    F.addFnAttr("target-features", Features.getString());
  }

  MachineModuleInfo MMI(TM.get());
  if (Parser->parseMachineFunctions(*M, MMI))
    return 1;
  if (PrintCosts) {
    printCosts(*MMI.getMachineFunction(*M->begin()), outs());
    return 0;
  }

  std::error_code EC;
  std::optional<ToolOutputFile> Missed, Findings;
  auto Open = [&](std::optional<ToolOutputFile> &File, StringRef Path) {
    if (Path.empty())
      return;
    File.emplace(Path, EC, sys::fs::OF_Text);
    if (EC)
      fail(Path + ": " + EC.message());
  };
  Open(Missed, MissedFilename);
  Open(Findings, FindingsFilename);
  if (!EqualitiesFilename.empty()) {
    if (NoReuse)
      fail("--equalities has no effect with --no-reuse");
    if (Error E = sharedCache().Proved.load(EqualitiesFilename))
      fail(toString(std::move(E)));
  }
  std::string IR; // as text, only if something needs it
  auto GetFinalCost = [&](const MachineFunction &MF) {
    if (IR.empty()) {
      raw_string_ostream OS(IR);
      printMIR(OS, *M);
    }
    return finalCost(MF, MMI, *TM, IR, Context);
  };
  for (Function &F : *M)
    if (MachineFunction *MF = MMI.getMachineFunction(F);
        MF && !ForOtherCPUs.contains(&F))
      processFunction(*MF, Missed ? &Missed->os() : nullptr,
                      Findings ? &Findings->os() : nullptr, GetFinalCost);
  for (std::optional<ToolOutputFile> *File : {&Missed, &Findings})
    if (*File)
      (*File)->keep();

  ToolOutputFile Out(OutputFilename, EC, sys::fs::OF_Text);
  if (EC)
    fail(OutputFilename + ": " + EC.message());
  printMIR(Out.os(), *M);
  for (Function &F : *M)
    if (MachineFunction *MF = MMI.getMachineFunction(F))
      printMIR(Out.os(), MMI, *MF);
  Out.keep();
  if (!EqualitiesFilename.empty())
    if (Error E = sharedCache().Proved.save(EqualitiesFilename))
      fail(toString(std::move(E)));
  return 0;
}
