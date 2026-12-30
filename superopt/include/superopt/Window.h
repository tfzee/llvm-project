#ifndef SUPEROPT_WINDOW_H
#define SUPEROPT_WINDOW_H

#include "superopt/Dag.h"
#include "superopt/Equalities.h"
#include "superopt/Optimize.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/StringRef.h"
#include <map>
#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>

namespace superopt {

/// A small, self-contained piece of a block. Everything computed outside the
/// window is an input.
struct Window {
  Dag D; // inputs have the keys 0 .. NumInputs-1
  unsigned NumInputs = 0;
  unsigned Width = 0; // of all values, or 0 if they differ
  /// The values to compute, together and possibly sharing work.
  llvm::SmallVector<NodeId> Outputs;
  llvm::SmallVector<Op> AllowedOps; // bitwise ones that the target has
  CostModel Costs; // with the ready times of the window's inputs
  Cost Current;    // the cost to beat
  /// No cheaper version has fewer instructions than this, if the caller knows.
  unsigned MinOps = 0;
};

enum class RejectReason {
  TooManyInstructions,
  TooManyInputs,
  TooManyOutputs,
  UnsupportedInstruction,
};

struct Rejection {
  RejectReason Reason;
  unsigned Actual = 0; // these two only apply to the TooMany reasons
  unsigned Limit = 0;
};

enum class SolveStatus {
  Improved,    // some candidates are cheaper
  Optimal,     // no version is cheaper; candidates may be equally good
  Smallest,    // no cheaper version has fewer instructions, not counting loads,
               // but one with as many may be faster or need fewer constants
  NotFound,    // tried everything it can, but that is not all there is
  OutOfBudget, // gave up, another solver may do better
};

struct SolveResult {
  SolveStatus Status;
  /// Each candidate has one node of Window::D per output.
  llvm::SmallVector<llvm::SmallVector<NodeId>> Candidates;
  uint64_t Steps = 0; // that it took
  /// Whether the search did not find any shorter version, not even one that is
  /// too slow. Then it does not find one either if the inputs are ready at
  /// other times, but the order of as many instructions can matter.
  bool IsTimeless = false;
};

/// Finds cheaper versions of a window. Solvers do not have to be trusted: the
/// caller proves every candidate and computes its cost.
class WindowSolver {
public:
  virtual ~WindowSolver() = default;

  virtual llvm::StringRef name() const = 0;

  /// Whether a value of a block can be a part of a window. Everything else is
  /// an input.
  virtual bool supports(const Dag &D, NodeId Id) const = 0;

  /// Whether constants from outside of a window are shown as constants, and not
  /// as inputs. They count as available, unless only the window needs them:
  /// then a version without them saves a load.
  virtual bool wantsConstants() const { return false; }

  /// Whether the costs of a window say what is in mask registers. All others
  /// count one instruction for every value, and may use that to stop early.
  virtual bool knowsMasks() const { return false; }

  /// Cheaply decides whether solve() can handle \p W. Returns every reason
  /// against it, so that the caller knows how small to cut the next window.
  virtual llvm::SmallVector<Rejection> check(const Window &W) const = 0;

  /// Only called if check() found no objection. May add nodes to W.D. The
  /// unit of \p MaxSteps is up to the solver, but must not depend on time. May
  /// run on several windows at the same time.
  virtual SolveResult solve(Window &W, uint64_t MaxSteps) const = 0;
};

/// Tries all sequences of bitwise operations, shortest first.
std::unique_ptr<WindowSolver> createBruteForceSolver();

/// Searches for up to 3 Ternary operations that compute one output. The
/// operands of the last ones follow from what it has to be.
std::unique_ptr<WindowSolver> createTernarySolver();

/// An instruction that moves bytes to fixed places.
struct ShuffleInstruction {
  /// A normalized Shuffle whose operands do not matter, or a ShuffleBytes or
  /// PermuteElements for all positions that a constant can select.
  Node N;
  unsigned Latency;
};

/// Searches backwards from the bytes of the outputs, shortest sequences first,
/// and only uses \p Instructions. Constants can only be positions, zero, or
/// what the window has already. A PermuteElements is only tried on an input, or
/// behind a ShuffleBytes of one. An instruction with two
/// operands that can also use the same value for both is two instructions here.
/// \p Width is that of the largest registers, 256 or 512 bits. The one for 512
/// bits does not know those of 128.
std::unique_ptr<WindowSolver>
createShuffleSolver(llvm::ArrayRef<ShuffleInstruction> Instructions,
                    unsigned Width = 256);

/// Searches for up to 4 operations of any kind, forwards from the inputs and
/// backwards from a single output. Finds constants that make them fit. Shuffles
/// other than those of the window and a few common ones can only come last.
/// Constants and other values of the window can be used again.
///
/// \p Elements are all operations with variable operands, and \p Shuffles
/// fixed ones. The operands do not matter, except that shuffles are normalized.
std::unique_ptr<WindowSolver>
createGeneralSolver(llvm::ArrayRef<Node> Elements,
                    llvm::ArrayRef<Node> Shuffles);

/// What is known from all windows so far. Only valid for one target. Blocks
/// that share it can get better results than alone, and other ones after a
/// change to an unrelated block.
struct WindowCache {
  struct Entry {
    bool IsRejected = false;
    SolveStatus Status = SolveStatus::OutOfBudget;
    uint64_t MaxSteps = 0; // with more, the solver may find something else
    Window W;
    llvm::SmallVector<llvm::SmallVector<NodeId>> Proved; // candidates
  };
  using EntryMap =
      std::unordered_map<std::string, std::shared_ptr<const Entry>>;
  /// By what the windows compute and when their inputs are ready.
  EntryMap Entries;
  /// A result with SolveResult::IsTimeless.
  struct Timeless {
    SolveStatus Status;
    uint64_t MaxSteps;
  };
  /// By what the windows compute, for any inputs and times.
  std::unordered_map<std::string, Timeless> TimelessEntries;
  /// Cheaper versions that also fit where a window is not exactly the same.
  Equalities Proved;
  /// For narrowElements().
  llvm::DenseSet<uint64_t> NotNarrower;
};

/// The versions of a block that were searched, to continue in another way.
struct SearchHistory {
  /// Where a window was replaced.
  struct Fork {
    llvm::SmallVector<NodeId> Roots;   // before that
    llvm::SmallVector<NodeId> Members; // of the window, sorted
  };
  std::vector<Fork> Forks;
  std::set<llvm::SmallVector<NodeId>> Seen; // roots of all versions
};

/// Applies one solver to all windows of a block.
class WindowSearch {
public:
  /// How many windows of a block can use all their steps. After that, all get
  /// less and less, which is still enough for small ones.
  static constexpr unsigned FullWindows = 128;
  /// For so many windows, the steps stay the same. So they can be solved at the
  /// same time, and it does not matter for the result how many threads do that.
  static constexpr unsigned BatchSize = 32;

  /// Takes its steps from \p StepsLeft.
  WindowSearch(Dag &D, WindowSolver &Solver, const OptimizeOptions &Options,
               WindowCache &Cache, SearchHistory &History, uint64_t &StepsLeft)
      : D(D), Solver(Solver), Options(Options), Cache(Cache), History(History),
        StepsLeft(StepsLeft) {}

  using Equality = std::pair<NodeId, NodeId>;

  enum class Kind {
    Independent, // no input depends on an output
    Dependent,   // all others
  };

  /// Makes \p Roots cheaper as long as that is possible with these windows. All
  /// proved equalities found on the way are appended to \p Equalities. With
  /// \p OnlyNew, stops and returns false at a version that is in the history.
  bool run(llvm::SmallVector<NodeId> &Roots,
           llvm::SmallVectorImpl<Equality> &Equalities, Kind Windows,
           bool OnlyNew = false);

  /// Replaces a window that overlaps the one of \p F, so that the result is not
  /// in the history. Returns false if there is none.
  bool takeOther(const SearchHistory::Fork &F, llvm::SmallVector<NodeId> &Roots,
                 llvm::SmallVectorImpl<Equality> &Equalities);

  void printStatistics() const;

private:
  struct Cut;
  struct Limits;
  class Program;

  /// If \p Overlapping is not empty, only tries windows with some of these
  /// instructions, and only takes versions that are not in the history.
  bool improveOnce(llvm::SmallVector<NodeId> &Roots,
                   llvm::SmallVectorImpl<Equality> &Equalities, Kind Windows,
                   llvm::ArrayRef<NodeId> Overlapping = {});
  /// \p Instructions are those of the block. Null if the solver does not know
  /// masks, or the target has none.
  Window makeWindow(const Cut &C, const llvm::DenseMap<NodeId, unsigned> &Ready,
                    const Selection *Instructions) const;
  /// What a solver says about a window.
  struct Solution {
    SolveResult Result;
    llvm::SmallVector<bool> IsProved; // by candidate
    Window W;
  };
  /// Returns the windows that come next, one after the other.
  using NextWindow = llvm::function_ref<std::optional<Window>()>;

  std::shared_ptr<const WindowCache::Entry> solve(Window W, NextWindow Next);
  bool isKnown(WindowCache::EntryMap::const_iterator It,
               uint64_t MaxSteps) const;
  std::optional<SolveResult> lookUp(Window &W, uint64_t MaxSteps) const;
  Solution solveNow(Window W, uint64_t MaxSteps) const;
  Solution solveAhead(Window W, uint64_t MaxSteps, NextWindow Next);
  bool isProved(const Window &W, llvm::ArrayRef<NodeId> Outputs,
                llvm::ArrayRef<NodeId> Candidate) const;

  Dag &D;
  WindowSolver &Solver;
  const OptimizeOptions &Options;
  WindowCache &Cache;
  SearchHistory &History;

  /// The result for every window so far, by instructions, outputs, constants
  /// that only the window needs, and ready times of the inputs.
  using CutKey =
      std::tuple<llvm::SmallVector<NodeId>, llvm::SmallVector<NodeId>,
                 llvm::SmallVector<NodeId>, llvm::SmallVector<unsigned>>;
  std::map<CutKey, SolveStatus> Finished;
  uint64_t &StepsLeft;
  unsigned BatchLeft = 0; // windows that still get BatchSteps
  uint64_t BatchSteps = 0;
  /// Solutions that were not needed yet, for BatchSteps.
  std::map<std::string, Solution> Ahead;
  unsigned NumImproved = 0, NumOptimal = 0, NumSmallest = 0, NumNotFound = 0,
           NumOutOfBudget = 0, NumWrong = 0;
};

} // namespace superopt

#endif
