// Finds short sequences of instructions that move bytes to fixed places.
//
// The search starts with the last instruction: if it computes an output, its
// operands have to contain certain bytes at certain places. Those are the next
// goals, until all operands are inputs of the window. Bytes of a goal that
// nothing needs are left open, so few instructions fit in each step.

#include "superopt/Check.h"
#include "superopt/Window.h"
#include "llvm/ADT/Hashing.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/Sequence.h"
#include "llvm/ADT/bit.h"
#include "llvm/Support/MathExtras.h"
#include <set>
#include <unordered_map>
#include <unordered_set>

using namespace llvm;

namespace superopt {

namespace {

constexpr unsigned MaxInstructions = 5;
constexpr unsigned MaxInputs = 5;
constexpr unsigned MaxOutputs = 4;
/// Up to this size also look for other versions with as many instructions.
constexpr unsigned MaxEqualCostInstructions = 3;
/// Each of them is faster than the others for some output.
constexpr unsigned MaxCandidates = 4;

/// What we know about a byte: a constant, a byte of an input, or nothing.
using Symbol = uint16_t;
constexpr Symbol Open = 0; // goals: any value will do
constexpr Symbol FirstConstant = 1;
constexpr Symbol ZeroSymbol = FirstConstant;
constexpr Symbol FirstInput = FirstConstant + 256;
/// How many words a set of instructions can have, see Table.
constexpr unsigned MaxWords = 128;

/// Where the bytes of the instructions come from, one instruction per bit.
class Table {
public:
  struct Entry {
    ByteMask Mask;
    uint16_t Width;
    unsigned Latency;
    bool NeedsWide[2]; // operands
    bool IsSwapped;    // the same as another entry with swapped operands
  };

  std::vector<Entry> Entries;
  unsigned NumWords = 0;

  void add(const Entry &E) { Entries.push_back(E); }

  /// Fills the index. The results have \p Bytes bytes that matter.
  void finish(unsigned Bytes) {
    // The first match is the fastest.
    stable_sort(Entries, [](const Entry &A, const Entry &B) {
      return A.Latency < B.Latency;
    });
    NumWords = divideCeil(Entries.size(), 64);
    assert(NumWords <= MaxWords && "too many instructions");
    Rows.assign(size_t(Bytes) * RowsPerByte * NumWords, 0);
    for (std::vector<uint64_t> *Set :
         {&All, &Unswapped, &NarrowOperand[0], &NarrowOperand[1]})
      Set->assign(NumWords, 0);
    for (auto [I, E] : enumerate(Entries)) {
      const uint64_t Bit = uint64_t(1) << I % 64;
      All[I / 64] |= Bit;
      if (!E.IsSwapped)
        Unswapped[I / 64] |= Bit;
      for (unsigned Operand : {0, 1})
        if (!E.NeedsWide[Operand])
          NarrowOperand[Operand][I / 64] |= Bit;
      for (unsigned Byte = 0; Byte != Bytes; ++Byte) {
        const unsigned Source = E.Mask[Byte];
        rowOf(Byte, Source)[I / 64] |= Bit;
        if (Source != ZeroByte)
          rowOf(Byte, AnyByte + Source / FromRhs)[I / 64] |= Bit;
      }
    }
  }

  /// Rows are sets of entries: those that take \p Byte from \p Source, which is
  /// an element of a ByteMask, or AnyByte plus the number of an operand.
  static constexpr unsigned AnyByte = ZeroByte + 1;
  const uint64_t *row(unsigned Byte, unsigned Source) const {
    return &Rows[(size_t(Byte) * RowsPerByte + Source) * NumWords];
  }

  std::vector<uint64_t> All, Unswapped, NarrowOperand[2];

private:
  static constexpr unsigned RowsPerByte = AnyByte + 2;
  uint64_t *rowOf(unsigned Byte, unsigned Source) {
    return const_cast<uint64_t *>(row(Byte, Source));
  }
  std::vector<uint64_t> Rows;
};

/// The solver for registers with \p WideBytes bytes and those of half the size.
/// More sizes at the same time would make the common ones slower.
template <unsigned WideBytes> struct Sized {

  static constexpr unsigned HalfBytes = WideBytes / 2;
  static constexpr unsigned WideBits = WideBytes * 8, HalfBits = HalfBytes * 8;
  static constexpr unsigned NumLanes = WideBytes / 16;

  static constexpr Symbol NumSymbols = FirstInput + MaxInputs * WideBytes;
  static constexpr Symbol Unknown =
      NumSymbols; // values: computed in another way

  using Symbols = std::array<Symbol, WideBytes>;
  /// One bit for each byte of a register.
  using ByteSet = std::conditional_t<(WideBytes > 32), uint64_t, uint32_t>;

  static bool isInput(Symbol S) { return S >= FirstInput && S < NumSymbols; }

  /// What an instruction needs one of its operands to be.
  struct Goal {
    Symbols Bytes = {};
    bool IsWide = false; // whether the upper half has to exist

    bool operator==(const Goal &O) const {
      return IsWide == O.IsWide && Bytes == O.Bytes;
    }
    bool isOpen() const {
      return all_of(Bytes, [](Symbol S) { return S == Open; });
    }
    /// Whether every value that reaches \p O also reaches this goal.
    bool isWeaker(const Goal &O) const {
      unsigned Conflicts = IsWide && !O.IsWide;
      for (unsigned I = 0; I != WideBytes; ++I)
        Conflicts |=
            unsigned(Bytes[I] != Open) & unsigned(Bytes[I] != O.Bytes[I]);
      return !Conflicts;
    }
    /// Adds the needs of \p O. Returns false if no value can meet both.
    bool merge(const Goal &O) {
      unsigned Conflicts = 0;
      for (unsigned I = 0; I != WideBytes; ++I)
        Conflicts |= unsigned(Bytes[I] != Open) & unsigned(O.Bytes[I] != Open) &
                     unsigned(Bytes[I] != O.Bytes[I]);
      if (Conflicts)
        return false;
      for (unsigned I = 0; I != WideBytes; ++I)
        Bytes[I] |= O.Bytes[I]; // equal or zero
      IsWide |= O.IsWide;
      return true;
    }
    /// The inputs that its bytes come from, as bits.
    unsigned sources() const {
      unsigned Result = 0;
      for (Symbol S : Bytes)
        if (isInput(S))
          Result |= 1u << (S - FirstInput) / WideBytes;
      return Result;
    }
  };

  /// Everything the target can do.
  struct Target {
    /// By whether the upper half of the result matters, and the number of
    /// operands minus one.
    Table Tables[2][2];
    /// Of ShuffleBytes, by whether it is for whole registers, and
    /// PermuteElements.
    std::optional<unsigned> LookupLatency[2], PermuteLatency;

    explicit Target(ArrayRef<ShuffleInstruction> Instructions) {
      // Whether an entry for the lower half is there, because instructions for
      // large registers often do the same as one for small ones.
      std::set<ByteMask> Lower;
      for (unsigned Width : {HalfBits, WideBits}) {
        for (const ShuffleInstruction &I : Instructions) {
          if (I.N.Width != Width || !staysWithin(I.N, WideBytes))
            continue;
          if (I.N.Opcode == Op::ShuffleBytes) {
            LookupLatency[Width == WideBits] = I.Latency;
            continue;
          }
          if (I.N.Opcode == Op::PermuteElements) {
            if (Width == WideBits)
              PermuteLatency = I.Latency;
            continue;
          }
          assert(I.N.Opcode == Op::Shuffle && "does not move bytes");
          for (bool IsWide : {false, true}) {
            if (IsWide && Width != WideBits)
              continue;
            if (!IsWide) {
              ByteMask Key = {};
              std::copy_n(I.N.Mask.begin(), HalfBytes, Key.begin());
              if (!Lower.insert(Key).second)
                continue;
            }
            addEntries(I, IsWide);
          }
        }
      }
      for (bool IsWide : {false, true})
        for (Table &T : Tables[IsWide])
          T.finish(IsWide ? WideBytes : HalfBytes);
    }

  private:
    void addEntries(const ShuffleInstruction &I, bool IsWide) {
      Table::Entry E{I.N.Mask, I.N.Width, I.Latency, {false, false}, false};
      bool Reads[2] = {false, false};
      bool ReadsInResult[2] = {false, false};
      for (unsigned Byte = 0; Byte != I.N.Width / 8u; ++Byte) {
        const unsigned Source = E.Mask[Byte];
        if (Source == ZeroByte)
          continue;
        Reads[Source / FromRhs] = true;
        ReadsInResult[Source / FromRhs] |= IsWide || Byte < HalfBytes;
        E.NeedsWide[Source / FromRhs] |= Source % FromRhs >= HalfBytes;
      }
      if (!ReadsInResult[0] || Reads[1] != ReadsInResult[1])
        return; // zero, or the same as an instruction with one operand
      Tables[IsWide][Reads[1]].add(E);
      if (!Reads[1])
        return;
      for (unsigned Byte = 0; Byte != I.N.Width / 8u; ++Byte)
        if (E.Mask[Byte] != ZeroByte)
          E.Mask[Byte] ^= FromRhs;
      std::swap(E.NeedsWide[0], E.NeedsWide[1]);
      E.IsSwapped = true;
      Tables[IsWide][1].add(E);
    }
  };

  /// A value that is there from the start.
  struct Source {
    NodeId Id;
    Symbols Bytes;
    bool IsWide;
    unsigned Ready;
  };

  /// An instruction. Operands are numbers of sources, or MaxSources plus the
  /// number of a goal.
  struct Step {
    const Table::Entry *Entry; // null for an operation with Positions
    ByteValue Positions;
    uint16_t Width;
    unsigned Latency;
    uint8_t Operands[2];
    bool IsPermute = false; // PermuteElements and not ShuffleBytes
  };
  static constexpr unsigned MaxSources = 16;

  /// The steps of a solution. The goals of the outputs come first.
  struct Solution {
    SmallVector<Step, MaxInstructions> Steps;    // by goal
    SmallVector<uint8_t, MaxInstructions> Order; // of the goals, last one first
    SmallVector<unsigned, MaxOutputs> Times;
  };

  static constexpr unsigned MaxKnown = MaxSources + MaxOutputs;

  class Search {
    /// A value of which we know all bytes: a source or an output.
    struct KnownValue {
      Symbols Bytes;
      bool IsWide;
      unsigned Inputs; // that it has bytes of, as bits
      unsigned Ready;  // at the earliest

      bool reaches(const Goal &G) const {
        return (IsWide || !G.IsWide) && G.isWeaker({Bytes, /*IsWide=*/true});
      }
    };

  public:
    /// \p Outputs are different goals that no source reaches.
    Search(const Target &T, ArrayRef<Source> Sources, ArrayRef<Goal> Outputs,
           ArrayRef<unsigned> Bounds, uint64_t MaxSteps)
        : T(T), Sources(Sources), Outputs(Outputs), Bounds(Bounds),
          StepsLeft(MaxSteps) {
      auto Add = [&](const Symbols &Bytes, bool IsWide, unsigned Ready) {
        ByteSet *Place = Places[Known.size()];
        std::fill_n(Place, NumSymbols, 0);
        for (unsigned Byte = 0; Byte != (IsWide ? WideBytes : HalfBytes);
             ++Byte)
          if (Bytes[Byte] != Unknown)
            Place[Bytes[Byte]] |= ByteSet(1) << Byte;
        const unsigned Inputs = Goal{Bytes}.sources();
        Known.push_back({Bytes, IsWide, Inputs, Ready});
        HasWide |= IsWide && Inputs;
      };
      for (const Source &S : Sources)
        Add(S.Bytes, S.IsWide, S.Ready);
      for (auto [G, Ready] : zip_equal(Outputs, Bounds))
        Add(G.Bytes, G.IsWide, Ready);
    }

    /// Finds sequences of \p Length instructions, of which up to \p MaxLookups
    /// are a ShuffleBytes. Returns false if the steps ran out. Assumes that
    /// shorter sequences are known.
    bool run(unsigned Length, unsigned MaxLookups) {
      if (Outputs.size() > Length)
        return true;
      NumGoals = Outputs.size();
      copy(Outputs, Goals);
      Pending = maskTrailingOnes<unsigned>(NumGoals);
      LookupsLeft = MaxLookups;
      Order.clear();
      Failed.clear();
      if (UsesLookups != (MaxLookups != 0))
        Direct.clear();
      UsesLookups = MaxLookups != 0;
      search(Length, /*Last=*/None, /*Used=*/0);
      return !OutOfSteps;
    }

    uint64_t stepsLeft() const { return StepsLeft; }

    std::vector<Solution> Found;
    bool FoundFastest = false;

  private:
    static constexpr unsigned None = ~0u;

    /// Meets all pending goals with \p Left instructions.
    ///
    /// Goals that do not use each other could be met in any order. A goal that
    /// the previous step did not use, one of \p Used, was there before, so only
    /// the order with the smaller number first is tried.
    void search(unsigned Left, unsigned Last, unsigned Used) {
      if (!Pending)
        return record();
      countSteps();
      const unsigned NumPending = popcount(Pending);
      if (NumPending > Left)
        return;
      // Every instruction has two operands, and every goal but the last ones is
      // an operand. The rest has to be enough for all inputs.
      unsigned Needed = 0;
      for (unsigned G : pending())
        Needed |= Goals[G].sources();
      if (unsigned(popcount(Needed)) > Left + NumPending)
        return;

      if (NumPending == Left && !canFinish())
        return;

      if (NumPending == 1) {
        const unsigned G = countr_zero(Pending);
        if (isSkipped(G, Last, Used))
          return;
        if (Left == 1)
          return meet(G, Left);
        const FailedGoal Key{Goals[G], Left, LookupsLeft};
        if (Failed.count(Key))
          return;
        const unsigned FoundBefore = NumRecorded;
        meet(G, Left);
        if (NumRecorded == FoundBefore && !isDone() &&
            Failed.size() < MaxFailed)
          Failed.insert(Key);
        return;
      }
      for (unsigned G : pending()) {
        if (!isSkipped(G, Last, Used))
          meet(G, Left);
        if (isDone())
          return;
      }
    }

    static bool isSkipped(unsigned G, unsigned Last, unsigned Used) {
      return Last != None && G < Last && !(Used >> G & 1);
    }

    /// Tries every instruction that can compute goal \p G.
    void meet(unsigned G, unsigned Left) {
      const Goal Wanted = Goals[G];
      Pending &= ~(1u << G);
      Order.push_back(G);
      meetWith(G, Wanted, Left);
      Order.pop_back();
      Pending |= 1u << G;
    }

    void meetWith(unsigned G, const Goal &Wanted, unsigned Left) {
      const unsigned Others = Pending;
      const unsigned NumFree = Left - 1 - popcount(Others);
      const unsigned Needed = Wanted.sources();
      const Table &Single = T.Tables[Wanted.IsWide][0];
      const Table &Double = T.Tables[Wanted.IsWide][1];
      uint64_t Set[MaxWords];

      auto UseKnown = [&](const Table &Tab, unsigned A, unsigned B) {
        if (!filter(Tab, Wanted, A, B, Set))
          return false;
        Steps[G] = stepFor(first(Tab, Set), operandOf(A), operandOf(B));
        search(Left - 1, G, usedGoal(A) | usedGoal(B));
        return true;
      };
      // With instructions to spare, this is a shorter sequence.
      if (NumFree == 0 || Others) {
        for (unsigned A = 0; A != Known.size(); ++A) {
          if (!isAvailable(A) || Needed & ~Known[A].Inputs)
            continue;
          if (!UseKnown(Single, A, A) && LookupsLeft)
            if (std::optional<Step> S = lookupOrPermute(Wanted, A)) {
              Steps[G] = *S;
              --LookupsLeft;
              search(Left - 1, G, usedGoal(A));
              ++LookupsLeft;
            }
          if (isDone())
            return;
        }
        forEachPair(Needed, [&](unsigned A, unsigned B) {
          if (isAvailable(A) && isAvailable(B))
            UseKnown(Double, A, B);
          return !isDone();
        });
        if (isDone())
          return;
      }
      if (NumFree && LookupsLeft) {
        lookupAfter(G, Wanted, Left);
        if (isDone())
          return;
      }
      if (NumFree && LookupsLeft >= 2) {
        permuteAfterLookup(G, Wanted, Left);
        if (isDone())
          return;
      }
      if (!NumFree && !Others)
        return;

      // One operand is another goal.
      struct Candidate {
        Goal Operand;
        Step S;
        unsigned Position;
        unsigned Start; // when the other operand is ready
        unsigned Used;  // the goal that is the other operand, as a bit
      };
      std::vector<Candidate> Candidates;
      auto Collect = [&](const Table &Tab, unsigned A, unsigned B) {
        if (!filter(Tab, Wanted, A, B, Set))
          return;
        forEach(Tab, Set, [&](const Table::Entry &E) {
          const unsigned Position = A == None ? 0 : 1;
          Goal Operand;
          if (!addNeeds(Wanted, E, Position, Operand) || Operand.isOpen() ||
              !isUseful(Operand, Left - 1))
            return;
          if (&Tab == &Single && Operand == Wanted)
            return;
          // We do not know yet when outputs are ready, but later than inputs.
          const unsigned Start =
              A == None ? 0
                        : Known[A].Ready + (A < Sources.size() ? 0 : 1000 + A);
          Candidates.push_back({Operand,
                                stepFor(E, A == None ? 0 : operandOf(A), 0),
                                Position, Start, A == None ? 0 : usedGoal(A)});
        });
      };
      Collect(Single, None, None);
      for (unsigned A = 0; A != Known.size() && !isDone(); ++A)
        if (isAvailable(A))
          Collect(Double, A, None);
      dropWorse(Candidates, /*All=*/Left > 2);
      for (Candidate &C : Candidates) {
        place(C.Operand, Others, NumFree, [&](unsigned Operand) {
          Steps[G] = C.S;
          Steps[G].Operands[C.Position] = MaxSources + Operand;
          if (C.S.Entry && isSingle(*C.S.Entry))
            Steps[G].Operands[1] = MaxSources + Operand;
          search(Left - 1, G, 1u << Operand | C.Used);
        });
        if (isDone())
          return;
      }

      // Both are.
      if (NumFree + popcount(Others) < 2 ||
          !filter(Double, Wanted, None, None, Set))
        return;
      forEach(Double, Set, [&](const Table::Entry &E) {
        if (E.IsSwapped || isDone())
          return;
        Goal L, R;
        if (!addNeeds(Wanted, E, 0, L) || !addNeeds(Wanted, E, 1, R) ||
            L.isOpen() || R.isOpen() || !isUseful(L, Left - 1) ||
            !isUseful(R, Left - 1))
          return;
        place(L, Others, NumFree, [&](unsigned A) {
          const bool IsNew = !(Others >> A & 1);
          place(R, Others & ~(1u << A), NumFree - IsNew, [&](unsigned B) {
            Steps[G] = stepFor(E, 0, 0);
            Steps[G].Operands[0] = MaxSources + A;
            Steps[G].Operands[1] = MaxSources + B;
            search(Left - 1, G, 1u << A | 1u << B);
          });
        });
      });
    }

    /// Calls \p Visit for every goal that can become \p Needs: one of \p
    /// Others, or a new one if any are left. No known value reaches it.
    void place(const Goal &Needs, unsigned Others, unsigned NumFree,
               function_ref<void(unsigned)> Visit) {
      for (unsigned Rest = Others; Rest; Rest &= Rest - 1) {
        const unsigned Other = countr_zero(Rest);
        if (Needs.isWeaker(Goals[Other]))
          return Visit(Other); // costs nothing
      }
      for (unsigned Rest = Others; Rest && !isDone(); Rest &= Rest - 1) {
        const unsigned Other = countr_zero(Rest);
        if (!canGrow(Other))
          continue;
        const Goal Old = Goals[Other];
        if (Goals[Other].merge(Needs)) {
          Visit(Other);
          Goals[Other] = Old;
        }
      }
      if (!NumFree || isDone())
        return;
      const unsigned New = NumGoals++;
      Goals[New] = Needs;
      Pending |= 1u << New;
      Visit(New);
      Pending &= ~(1u << New);
      --NumGoals;
    }

    /// Whether \p Operand is worth computing in \p Left instructions. Not if it
    /// is there already: that is tried on its own.
    bool isUseful(const Goal &Operand, unsigned Left) const {
      if (unsigned(popcount(Operand.sources())) > Left + 1)
        return false;
      for (unsigned K = 0; K != Known.size(); ++K)
        if (isAvailable(K) && Known[K].reaches(Operand))
          return false;
      return true;
    }

    /// Whether the pending goals can be met with one instruction each. This
    /// only rules out some cases where they cannot.
    bool canFinish() {
      unsigned Partial = 0;
      for (unsigned G : pending())
        if (canGrow(G))
          Partial |= 1u << G;
      if (!Partial)
        return all_of(pending(), [&](unsigned G) { return isDirect(G); });
      // The first of them in the program has only known operands.
      for (unsigned Rest = Partial; Rest; Rest &= Rest - 1)
        if (isDirect(countr_zero(Rest)))
          return true;
      return false;
    }

    /// Whether one instruction computes goal \p G from inputs and outputs.
    bool isDirect(unsigned G) {
      const Goal &Wanted = Goals[G];
      const unsigned Itself =
          G < Outputs.size() ? Sources.size() + G : unsigned(Known.size());
      auto [It, IsNew] = Direct.try_emplace({Wanted, 1, Itself}, false);
      if (!IsNew)
        return It->second;
      const unsigned Needed = Wanted.sources();
      uint64_t Set[MaxWords];
      bool Result = false;
      for (unsigned A = 0; A != Known.size() && !Result; ++A)
        if (A != Itself && !(Needed & ~Known[A].Inputs))
          Result = filter(T.Tables[Wanted.IsWide][0], Wanted, A, A, Set) ||
                   (UsesLookups && lookupOrPermute(Wanted, A));
      if (!Result)
        forEachPair(Needed, [&](unsigned A, unsigned B) {
          if (A != Itself && B != Itself)
            Result = filter(T.Tables[Wanted.IsWide][1], Wanted, A, B, Set);
          return !Result;
        });
      It->second = Result;
      return Result;
    }

    /// Whether other instructions can add needs to goal \p G. An output is
    /// known completely, but not what is above it if it is narrow.
    bool canGrow(unsigned G) const {
      return G >= Outputs.size() || (HasWide && !Outputs[G].IsWide);
    }

    /// Whether instructions before the current one can use a known value. An
    /// output has to be computed even earlier.
    bool isAvailable(unsigned K) const {
      return K < Sources.size() || Pending >> (K - Sources.size()) & 1;
    }
    unsigned operandOf(unsigned K) const {
      return K < Sources.size() ? K : MaxSources + K - Sources.size();
    }
    /// The goal that a known value is, as a bit, or 0.
    unsigned usedGoal(unsigned K) const {
      return K < Sources.size() ? 0 : 1u << (K - Sources.size());
    }

    /// Drops candidates if another one is at least as fast and leaves an easier
    /// goal, or only equal goals if not \p All.
    template <typename Candidate>
    void dropWorse(std::vector<Candidate> &Candidates, bool All) {
      auto NumFixed = [](const Goal &G) {
        return count_if(G.Bytes, [](Symbol S) { return S != Open; });
      };
      auto Key = [&](const Candidate &C) {
        return std::tuple(popcount(C.Operand.sources()), NumFixed(C.Operand),
                          C.Start, C.S.Latency);
      };
      std::vector<std::pair<decltype(Key(Candidates[0])), unsigned>> Sorted;
      for (auto [I, C] : enumerate(Candidates))
        Sorted.push_back({Key(C), I});
      sort(Sorted);
      std::vector<Candidate> Kept;
      std::unordered_set<Goal, GoalHash> Seen;
      for (const auto &Entry : Sorted) {
        const Candidate &C = Candidates[Entry.second];
        if (!All) {
          if (Seen.insert(C.Operand).second)
            Kept.push_back(C);
          continue;
        }
        countSteps(1 + Kept.size() / 32);
        if (none_of(Kept, [&](const Candidate &K) {
              return K.Start <= C.Start && K.S.Latency <= C.S.Latency &&
                     K.Operand.isWeaker(C.Operand);
            }))
          Kept.push_back(C);
      }
      Candidates = std::move(Kept);
    }

    /// Adds to \p Needs what \p E needs its operand \p Position to be. Returns
    /// false if that is impossible.
    static bool addNeeds(const Goal &Wanted, const Table::Entry &E,
                         unsigned Position, Goal &Needs) {
      Needs.IsWide |= E.NeedsWide[Position];
      for (unsigned Byte = 0; Byte != E.Width / 8u; ++Byte) {
        const unsigned From = E.Mask[Byte];
        const Symbol S = Wanted.Bytes[Byte];
        if (S == Open || From == ZeroByte || From / FromRhs != Position)
          continue;
        Symbol &Need = Needs.Bytes[From % FromRhs];
        if (Need != Open && Need != S)
          return false;
        Need = S;
      }
      return true;
    }

    /// The entries of \p Tab that compute \p Wanted from known values \p A and
    /// \p B. They can be None, for an operand that we do not know yet. Returns
    /// false if there are none.
    bool filter(const Table &Tab, const Goal &Wanted, unsigned A, unsigned B,
                uint64_t *Set) {
      countSteps();
      const unsigned NumWords = Tab.NumWords;
      if (!NumWords)
        return false;
      std::copy_n(Tab.All.begin(), NumWords, Set);
      const unsigned NumOperands = &Tab == &T.Tables[Wanted.IsWide][0] ? 1 : 2;
      const unsigned Values[] = {A, B};
      for (unsigned Operand = 0; Operand != NumOperands; ++Operand)
        if (Values[Operand] != None && !Known[Values[Operand]].IsWide)
          for (unsigned W = 0; W != NumWords; ++W)
            Set[W] &= Tab.NarrowOperand[Operand][W];
      for (unsigned Byte = 0; Byte != (Wanted.IsWide ? WideBytes : HalfBytes);
           ++Byte) {
        const Symbol S = Wanted.Bytes[Byte];
        if (S == Open)
          continue;
        uint64_t Fits[MaxWords] = {};
        auto Add = [&](unsigned From) {
          const uint64_t *Row = Tab.row(Byte, From);
          for (unsigned W = 0; W != NumWords; ++W)
            Fits[W] |= Row[W];
        };
        if (S == ZeroSymbol)
          Add(ZeroByte);
        for (unsigned Operand = 0; Operand != NumOperands; ++Operand) {
          if (Values[Operand] == None) {
            Add(Table::AnyByte + Operand);
            continue;
          }
          for (ByteSet P = Places[Values[Operand]][S]; P; P &= P - 1)
            Add(Operand * FromRhs + countr_zero(P));
        }
        uint64_t Rest = 0;
        for (unsigned W = 0; W != NumWords; ++W)
          Rest |= Set[W] &= Fits[W];
        if (!Rest)
          return false;
      }
      return any_of(ArrayRef(Set, NumWords), [](uint64_t W) { return W != 0; });
    }

    static const Table::Entry &first(const Table &Tab, const uint64_t *Set) {
      unsigned W = 0;
      while (!Set[W])
        ++W;
      return Tab.Entries[W * 64 + countr_zero(Set[W])];
    }

    template <typename Function>
    void forEach(const Table &Tab, const uint64_t *Set, Function Visit) {
      // By value: the caller can use the memory again.
      const SmallVector<uint64_t, 32> Words(Set, Set + Tab.NumWords);
      unsigned Number = 0;
      for (uint64_t Word : Words)
        Number += popcount(Word);
      countSteps(Number / 4);
      for (auto [W, Word] : enumerate(Words))
        for (uint64_t Rest = Word; Rest; Rest &= Rest - 1)
          Visit(Tab.Entries[W * 64 + countr_zero(Rest)]);
    }

    static bool isSingle(const Table::Entry &E) {
      return none_of(E.Mask,
                     [](uint8_t S) { return S != ZeroByte && S >= FromRhs; });
    }

    static Step stepFor(const Table::Entry &E, unsigned A, unsigned B) {
      return {&E,
              {},
              E.Width,
              E.Latency,
              {static_cast<uint8_t>(A), static_cast<uint8_t>(B)}};
    }

    /// A ShuffleBytes of known value \p A that computes \p Wanted.
    std::optional<Step> lookup(const Goal &Wanted, unsigned A) const {
      return lookup(Wanted, Known[A].Bytes, Known[A].IsWide, operandOf(A));
    }
    std::optional<Step> lookup(const Goal &Wanted, const Symbols &From,
                               bool IsWide, unsigned Operand) const {
      const auto Latency = T.LookupLatency[Wanted.IsWide];
      if (!Latency || (Wanted.IsWide && !IsWide))
        return std::nullopt;
      Step S{nullptr,
             {},
             static_cast<uint16_t>(Wanted.IsWide ? WideBits : HalfBits),
             *Latency,
             {static_cast<uint8_t>(Operand), static_cast<uint8_t>(Operand)}};
      for (unsigned Byte = 0; Byte != S.Width / 8u; ++Byte) {
        const Symbol Needed = Wanted.Bytes[Byte];
        S.Positions[Byte] = 0x80;
        if (Needed == Open || Needed == ZeroSymbol)
          continue;
        const auto Lane = ArrayRef(From).slice(Byte / 16 * 16, 16);
        const auto *It = find(Lane, Needed);
        if (It == Lane.end())
          return std::nullopt;
        S.Positions[Byte] = It - Lane.begin();
      }
      return S;
    }

    /// The same with a PermuteElements if that does not work.
    std::optional<Step> lookupOrPermute(const Goal &Wanted, unsigned A) const {
      if (std::optional<Step> S = lookup(Wanted, A))
        return S;
      if (!T.PermuteLatency || !Wanted.IsWide || !Known[A].IsWide)
        return std::nullopt;
      Step S = permuteStep(operandOf(A));
      for (unsigned To = 0; To != WideBytes; To += 4) {
        unsigned From = 0;
        while (From != WideBytes && !all_of(seq(4u), [&](unsigned I) {
                 const Symbol Needed = Wanted.Bytes[To + I];
                 return Needed == Open || Needed == Known[A].Bytes[From + I];
               }))
          From += 4;
        if (From == WideBytes)
          return std::nullopt;
        S.Positions[To] = From / 4;
      }
      return S;
    }

    Step permuteStep(unsigned Operand) const {
      return {nullptr,
              {},
              WideBits,
              *T.PermuteLatency,
              {static_cast<uint8_t>(Operand), static_cast<uint8_t>(Operand)},
              /*IsPermute=*/true};
    }

    /// Computes \p Wanted with a PermuteElements of a ShuffleBytes. Every
    /// element has to come from the same 16 bytes of a known value, and each 16
    /// bytes of the ShuffleBytes have room for four of them.
    void permuteAfterLookup(unsigned G, const Goal &Wanted, unsigned Left) {
      if (!T.PermuteLatency || !Wanted.IsWide)
        return;
      const unsigned Needed = Wanted.sources();
      for (unsigned A = 0; A != Known.size() && !isDone(); ++A) {
        if (!isAvailable(A) || !Known[A].IsWide || Needed & ~Known[A].Inputs)
          continue;
        countSteps();
        Goal Inner;
        Inner.IsWide = true;
        const unsigned New = NumGoals;
        Step Permute = permuteStep(MaxSources + New);
        unsigned NumUsed[NumLanes] = {}; // elements in each 16 bytes of Inner
        auto Place = [&](unsigned To) {
          const auto Element = ArrayRef(Wanted.Bytes).slice(To, 4);
          for (unsigned Lane = 0; Lane != NumLanes; ++Lane) {
            const unsigned First = Lane * 16;
            for (unsigned I = 0; I != NumUsed[Lane]; ++I)
              if (Element == ArrayRef(Inner.Bytes).slice(First + I * 4, 4)) {
                Permute.Positions[To] = First / 4 + I;
                return true;
              }
          }
          for (unsigned Lane = 0; Lane != NumLanes; ++Lane) {
            const unsigned First = Lane * 16;
            const auto From = ArrayRef(Known[A].Bytes).slice(First, 16);
            if (NumUsed[Lane] == 4 || !all_of(Element, [&](Symbol S) {
                  return S == Open || S == ZeroSymbol || is_contained(From, S);
                }))
              continue;
            const unsigned Position = First + NumUsed[Lane]++ * 4;
            copy(Element, &Inner.Bytes[Position]);
            Permute.Positions[To] = Position / 4;
            return true;
          }
          return false;
        };
        // Zeros fit anywhere, so they come last.
        auto IsFree = [&](unsigned To) {
          return all_of(ArrayRef(Wanted.Bytes).slice(To, 4),
                        [](Symbol S) { return S == Open || S == ZeroSymbol; });
        };
        bool Fits = true;
        for (bool Free : {false, true})
          for (unsigned To = 0; To != WideBytes; To += 4)
            if (IsFree(To) == Free)
              Fits = Fits && Place(To);
        const std::optional<Step> Lookup =
            Fits ? lookup(Inner, A) : std::nullopt;
        if (!Lookup)
          continue;
        ++NumGoals;
        LookupsLeft -= 2;
        Steps[G] = Permute;
        Steps[New] = *Lookup;
        Order.push_back(New);
        search(Left - 2, None, 0);
        Order.pop_back();
        LookupsLeft += 2;
        --NumGoals;
      }
    }

    /// Computes \p Wanted with a ShuffleBytes of an instruction that brings all
    /// bytes to the right 16 bytes, wherever they are in there.
    void lookupAfter(unsigned G, const Goal &Wanted, unsigned Left) {
      if (!T.LookupLatency[Wanted.IsWide])
        return;
      const unsigned Needed = Wanted.sources();
      auto Try = [&](const Table &Tab, unsigned A, unsigned B) {
        const Table::Entry *E = gather(Tab, Wanted, A, B);
        if (!E)
          return;
        // What the first instruction computes, as far as it matters.
        Goal Inner;
        Inner.IsWide = Wanted.IsWide;
        for (unsigned Byte = 0; Byte != E->Width / 8u; ++Byte) {
          const unsigned From = E->Mask[Byte];
          Inner.Bytes[Byte] =
              From == ZeroByte
                  ? ZeroSymbol
                  : Known[From < FromRhs ? A : B].Bytes[From % FromRhs];
        }
        const unsigned New = NumGoals;
        const std::optional<Step> S =
            lookup(Wanted, Inner.Bytes, E->Width == WideBits, MaxSources + New);
        if (!S)
          return;
        ++NumGoals;
        --LookupsLeft;
        Steps[G] = *S;
        Steps[New] = stepFor(*E, operandOf(A), operandOf(B));
        Order.push_back(New);
        search(Left - 2, None, 0);
        Order.pop_back();
        ++LookupsLeft;
        --NumGoals;
      };
      const Table &Single = T.Tables[Wanted.IsWide][0];
      const Table &Double = T.Tables[Wanted.IsWide][1];
      for (unsigned A = 0; A != Known.size() && !isDone(); ++A)
        if (isAvailable(A) && !(Needed & ~Known[A].Inputs))
          Try(Single, A, A);
      forEachPair(Needed, [&](unsigned A, unsigned B) {
        if (isAvailable(A) && isAvailable(B))
          Try(Double, A, B);
        return !isDone();
      });
    }

    /// An instruction that moves everything \p Wanted needs into the same 16
    /// bytes, or null.
    const Table::Entry *gather(const Table &Tab, const Goal &Wanted, unsigned A,
                               unsigned B) {
      countSteps();
      const unsigned NumWords = Tab.NumWords;
      if (!NumWords)
        return nullptr;
      uint64_t Set[MaxWords];
      std::copy_n(Tab.All.begin(), NumWords, Set);
      const unsigned Operands[] = {A, B};
      const unsigned NumOperands = A == B ? 1 : 2;
      for (unsigned I = 0; I != NumOperands; ++I)
        if (!Known[Operands[I]].IsWide)
          for (unsigned W = 0; W != NumWords; ++W)
            Set[W] &= Tab.NarrowOperand[I][W];
      for (unsigned Byte = 0; Byte != (Wanted.IsWide ? WideBytes : HalfBytes);
           ++Byte) {
        const Symbol S = Wanted.Bytes[Byte];
        const auto Before =
            ArrayRef(Wanted.Bytes).slice(Byte / 16 * 16, Byte % 16);
        if (S == Open || S == ZeroSymbol || is_contained(Before, S))
          continue;
        uint64_t Fits[MaxWords] = {};
        for (unsigned I = 0; I != NumOperands; ++I)
          for (ByteSet P = Places[Operands[I]][S]; P; P &= P - 1)
            for (unsigned To = Byte / 16 * 16, End = To + 16; To != End; ++To) {
              const uint64_t *Row = Tab.row(To, I * FromRhs + countr_zero(P));
              for (unsigned W = 0; W != NumWords; ++W)
                Fits[W] |= Row[W];
            }
        uint64_t Rest = 0;
        for (unsigned W = 0; W != NumWords; ++W)
          Rest |= Set[W] &= Fits[W];
        if (!Rest)
          return nullptr;
      }
      return &first(Tab, Set);
    }

    /// Calls \p Visit for pairs of known values that have bytes of all inputs
    /// in
    /// \p Needed, until it returns false.
    void forEachPair(unsigned Needed,
                     function_ref<bool(unsigned, unsigned)> Visit) const {
      for (unsigned A = 0; A != Known.size(); ++A)
        for (unsigned B = A + 1; B != Known.size(); ++B)
          if (!(Needed & ~(Known[A].Inputs | Known[B].Inputs)) && !Visit(A, B))
            return;
    }

    /// Keeps the current sequence if it is among the fastest.
    void record() {
      ++NumRecorded;
      Solution S;
      unsigned Ready[MaxInstructions + 1];
      for (unsigned G : reverse(Order)) {
        unsigned Start = 0;
        for (unsigned Operand : Steps[G].Operands)
          Start = std::max(Start, Operand < MaxSources
                                      ? Sources[Operand].Ready
                                      : Ready[Operand - MaxSources]);
        Ready[G] = Start + Steps[G].Latency;
      }
      S.Times.assign(Ready, Ready + Outputs.size());
      const bool IsFaster = none_of(Found, [&](const Solution &O) {
        return noneLater(O.Times, S.Times);
      });
      if (!IsFaster || Found.size() == MaxCandidates)
        return;
      FoundFastest |= noneLater(S.Times, Bounds);
      S.Steps.assign(Steps, Steps + NumGoals);
      S.Order = Order;
      Found.push_back(std::move(S));
    }

    bool isDone() const {
      return OutOfSteps || FoundFastest || Found.size() == MaxCandidates;
    }

    /// A step is about as much work as filter(), which goes through a table
    /// once.
    void countSteps(uint64_t Number = 1) {
      if (StepsLeft < Number) {
        StepsLeft = 0;
        OutOfSteps = true;
        return;
      }
      StepsLeft -= Number;
    }

    SmallVector<unsigned, MaxInstructions> pending() const {
      SmallVector<unsigned, MaxInstructions> Result;
      for (unsigned Rest = Pending; Rest; Rest &= Rest - 1)
        Result.push_back(countr_zero(Rest));
      return Result;
    }

    struct GoalHash {
      size_t operator()(const Goal &G) const {
        return hash_combine(hash_combine_range(G.Bytes), G.IsWide);
      }
    };
    struct FailedGoal {
      Goal G;
      unsigned Left, Lookups;
      bool operator==(const FailedGoal &O) const {
        return Left == O.Left && Lookups == O.Lookups && G == O.G;
      }
    };
    struct FailedHash {
      size_t operator()(const FailedGoal &F) const {
        return hash_combine(GoalHash()(F.G), F.Left, F.Lookups);
      }
    };

    static constexpr size_t MaxFailed = 1 << 18;

    const Target &T;
    ArrayRef<Source> Sources;
    ArrayRef<Goal> Outputs;
    ArrayRef<unsigned> Bounds; // no sequence is faster, for each output
    uint64_t StepsLeft;
    bool OutOfSteps = false;
    SmallVector<KnownValue, MaxKnown> Known; // sources, then outputs
    bool HasWide = false;                    // any of them, except constants
    ByteSet Places[MaxKnown][NumSymbols];    // bytes of known values, as bits

    Goal Goals[MaxInstructions + 1];
    Step Steps[MaxInstructions + 1]; // for every goal that is not pending
    unsigned NumGoals = 0;
    unsigned Pending = 0; // goals, as bits
    unsigned LookupsLeft = 0;
    SmallVector<uint8_t, MaxInstructions> Order;
    unsigned NumRecorded = 0;
    /// Single goals that need more than Left instructions.
    std::unordered_set<FailedGoal, FailedHash> Failed;
    /// Results of isDirect().
    std::unordered_map<FailedGoal, bool, FailedHash> Direct;
    bool UsesLookups = false;
  };

  /// What every byte of the values in \p W is.
  static DenseMap<NodeId, Symbols> traceBytes(const Window &W) {
    DenseMap<NodeId, Symbols> Result;
    auto IsConstant = [](Symbol S) {
      return S >= FirstConstant && S < FirstInput;
    };
    constexpr Symbol OnesSymbol = FirstConstant + 0xff;
    for (NodeId Output : W.Outputs) {
      for (NodeId Id : W.D.reachable(Output)) {
        if (Result.contains(Id))
          continue;
        const Node &N = W.D[Id];
        Symbols Bytes;
        Bytes.fill(Unknown);
        const auto Fill = [&](function_ref<Symbol(unsigned)> Get) {
          for (unsigned Byte = 0; Byte != N.Width / 8u; ++Byte)
            Bytes[Byte] = Get(Byte);
        };
        if (N.Opcode == Op::Input) {
          Fill([&](unsigned I) { return FirstInput + N.Lhs * WideBytes + I; });
        } else if (isConstant(N.Opcode)) {
          const ByteValue Value = constantValue(N);
          Fill([&](unsigned I) { return FirstConstant + Value[I]; });
        } else {
          const Symbols L = Result.lookup(N.Lhs), R = Result.lookup(N.Rhs);
          if (movesBytes(N.Opcode)) {
            const ByteMask Mask = byteSources(N);
            Fill([&](unsigned I) {
              const unsigned From = Mask[I];
              return From == ZeroByte
                         ? ZeroSymbol
                         : (From < FromRhs ? L : R)[From % FromRhs];
            });
          } else if (N.Opcode == Op::ShuffleBytes) {
            Fill([&](unsigned I) -> Symbol {
              if (!IsConstant(R[I]))
                return Unknown;
              const unsigned Position = R[I] - FirstConstant;
              return Position & 0x80 ? ZeroSymbol
                                     : L[I / 16 * 16 + Position % 16];
            });
          } else if (hasPositions(N.Opcode) && isConstant(W.D[N.Rhs].Opcode)) {
            const ByteMask Mask = positionSources(N, constantValue(W.D[N.Rhs]));
            const Symbols Third = Result.lookup(N.Third);
            Fill([&](unsigned I) {
              return (Mask[I] < FromRhs ? L : Third)[Mask[I] % FromRhs];
            });
          } else if (N.Opcode == Op::Blend) {
            const Symbols Selector = Result.lookup(N.Third);
            Fill([&](unsigned I) -> Symbol {
              const unsigned Size = N.ElementBytes;
              const Symbol Sign = Selector[I / Size * Size + Size - 1];
              if (!IsConstant(Sign))
                return L[I] == R[I] ? L[I] : Unknown;
              return (Sign - FirstConstant) & 0x80 ? R[I] : L[I];
            });
          } else if (hasOperands(N.Opcode) && isBitwise(N.Opcode)) {
            Fill([&](unsigned I) -> Symbol {
              const Symbol A = L[I], B = R[I];
              if (IsConstant(A) && IsConstant(B))
                return FirstConstant + (evalWord(N.Opcode, A - FirstConstant,
                                                 B - FirstConstant) &
                                        0xff);
              switch (N.Opcode) {
              case Op::And:
                if (A == ZeroSymbol || B == OnesSymbol)
                  return A;
                return B == ZeroSymbol || A == OnesSymbol || A == B ? B
                                                                    : Unknown;
              case Op::AndN:
                if (A == ZeroSymbol || B == ZeroSymbol)
                  return B;
                return A == OnesSymbol || (A == B && A != Unknown) ? ZeroSymbol
                                                                   : Unknown;
              case Op::Or:
                if (A == ZeroSymbol || B == OnesSymbol)
                  return B;
                return B == ZeroSymbol || A == OnesSymbol || A == B ? A
                                                                    : Unknown;
              case Op::Xor:
                if (A == ZeroSymbol)
                  return B;
                if (B == ZeroSymbol)
                  return A;
                return A == B && A != Unknown ? ZeroSymbol : Unknown;
              default:
                llvm_unreachable("not a bitwise operation");
              }
            });
          }
        }
        Result[Id] = Bytes;
      }
    }
    return Result;
  }

  class ShuffleSolver : public WindowSolver {
  public:
    explicit ShuffleSolver(ArrayRef<ShuffleInstruction> Instructions)
        : T(Instructions) {}

    StringRef name() const override {
      return WideBytes > 32 ? "large shuffles" : "shuffles";
    }
    bool wantsConstants() const override { return true; }

    bool supports(const Dag &D, NodeId Id) const override {
      const Node &N = D[Id];
      auto Fits = [&](NodeId Value) {
        // Narrow inputs of the small ones only need the bytes that exist.
        return D[Value].Width <= WideBits &&
               D[Value].Width >= (WideBytes > 32 ? HalfBits : 0);
      };
      if (N.Width < 128 || !Fits(Id) || !all_of(operands(N), Fits))
        return false;
      switch (N.Opcode) {
      case Op::Shuffle:
      case Op::InsertVector:
        return true;
      case Op::ShuffleBytes:
      case Op::PermuteElements:
      case Op::PermuteTwo:
        return isConstant(D[N.Rhs].Opcode);
      case Op::Blend:
        return isConstant(D[N.Third].Opcode);
      case Op::And:
      case Op::AndN:
        return selectsBytes(D[N.Lhs]) || selectsBytes(D[N.Rhs]);
      case Op::Or:
      case Op::Xor:
        // Any others mix bits of two values.
        return mayHaveZeros(D[N.Lhs]) && mayHaveZeros(D[N.Rhs]);
      default:
        return false;
      }
    }

    SmallVector<Rejection> check(const Window &W) const override {
      SmallVector<Rejection> Result;
      auto Limit = [&](RejectReason Reason, unsigned Actual, unsigned Limit) {
        if (Actual > Limit)
          Result.push_back({Reason, Actual, Limit});
      };
      // Those without large registers are for the other solver.
      if (WideBytes > 32 && none_of(W.Outputs, [&](NodeId Output) {
            return any_of(W.D.reachable(Output),
                          [&](NodeId Id) { return W.D[Id].Width == WideBits; });
          }))
        Result.push_back({RejectReason::UnsupportedInstruction});
      Limit(RejectReason::TooManyInstructions, W.Current.Ops - numLoads(W),
            MaxInstructions);
      Limit(RejectReason::TooManyInputs, W.NumInputs, MaxInputs);
      Limit(RejectReason::TooManyOutputs, W.Outputs.size(), MaxOutputs);
      if (!Result.empty())
        return Result;
      const DenseMap<NodeId, Symbols> Bytes = traceBytes(W);
      if (any_of(W.Outputs, [&](NodeId Output) {
            const Symbols Wanted = Bytes.lookup(Output);
            const auto Used =
                ArrayRef(Wanted).take_front(W.D[Output].Width / 8);
            // Constants are left to the rules.
            return is_contained(Used, Unknown) || none_of(Used, isInput);
          }))
        Result.push_back({RejectReason::UnsupportedInstruction});
      return Result;
    }

    SolveResult solve(Window &W, uint64_t MaxSteps) const override {
      const DenseMap<NodeId, Symbols> Bytes = traceBytes(W);
      SmallVector<Source, MaxSources> Sources;
      unsigned NumConstants = 0;
      bool HasZero = false;
      const DenseMap<NodeId, unsigned> Ready =
          readyTimes(W.D, W.Outputs, W.Costs);
      SmallVector<NodeId> Leaves;
      for (const auto &Entry : Bytes)
        if (!hasOperands(W.D[Entry.first].Opcode))
          Leaves.push_back(Entry.first);
      sort(Leaves);
      for (NodeId Id : Leaves) {
        const Node &N = W.D[Id];
        NumConstants += N.Opcode == Op::Const;
        HasZero |= N.Opcode == Op::Zero;
        // One more is added below.
        if (Sources.size() + 1 < MaxSources)
          Sources.push_back(
              {Id, Bytes.lookup(Id), N.Width == WideBits, Ready.lookup(Id)});
      }

      // The outputs that need an instruction. A narrow one can be a part of
      // another one.
      SmallVector<Goal, MaxOutputs> Goals;
      SmallVector<unsigned, MaxOutputs> Bounds;
      SmallVector<Goal, MaxOutputs> Wanted;
      for (NodeId Output : W.Outputs) {
        Goal G;
        G.IsWide = W.D[Output].Width == WideBits;
        std::copy_n(Bytes.lookup(Output).begin(), W.D[Output].Width / 8,
                    G.Bytes.begin());
        Wanted.push_back(G);
      }
      for (bool IsWide : {true, false})
        for (const Goal &G : Wanted)
          if (G.IsWide == IsWide && !findSource(Sources, G) &&
              none_of(Goals, [&](const Goal &O) { return G.isWeaker(O); }))
            Goals.push_back(G);
      for (const Goal &G : Goals)
        Bounds.push_back(earliest(G, Sources));

      // Constants that something outside of the window needs count as free.
      // Without the loads of the others, these are all instructions.
      const unsigned NumLoads = numLoads(W);
      const unsigned Ops = W.Current.Ops - NumLoads;
      const unsigned NumOwn = W.Current.Constants;
      const bool IsFastest =
          all_of(zip_equal(Wanted, W.Current.Ready), [&](const auto &Pair) {
            const Goal &G = std::get<0>(Pair);
            const unsigned Time = std::get<1>(Pair);
            if (const Source *S = findSource(Sources, G))
              return Time <= S->Ready;
            return Time <= earliest(G, Sources);
          });
      unsigned MinLength = std::max<unsigned>(
          W.MinOps - std::min(W.MinOps, NumLoads), Goals.size());
      if (Goals.size() == 1)
        MinLength = std::max(MinLength, popcount(Goals[0].sources()) - 1u);
      if (IsFastest && MinLength >= Ops && !NumOwn)
        return {SolveStatus::Optimal, {}};

      // Zero is always there, but may take an instruction.
      const unsigned ZeroCost = W.Costs.ConstantsBeforeLoop ? 0 : 1;
      struct Searches {
        std::optional<Search> WithoutZero, WithZero;
      };
      SmallVector<Source, MaxSources> MoreSources = Sources;
      if (!HasZero) {
        const NodeId Zero = W.D.constant(Op::Zero, WideBits);
        Symbols Zeros;
        Zeros.fill(ZeroSymbol);
        const unsigned Time =
            W.Costs.ConstantsBeforeLoop ? 0 : W.Costs.Latency(W.D[Zero]);
        MoreSources.push_back({Zero, Zeros, true, Time});
      }
      auto Start = [&](Searches &S) {
        S.WithoutZero.emplace(T, Sources, Goals, Bounds, MaxSteps);
        if (!HasZero)
          S.WithZero.emplace(T, MoreSources, Goals, Bounds, MaxSteps);
      };

      SolveResult Result{SolveStatus::Improved, {}};
      // Returns false if it did not try everything.
      auto Run = [&](Searches &S, unsigned Length, unsigned MaxLookups,
                     bool &Improved) {
        bool Complete = true;
        auto RunOne = [&](std::optional<Search> &One, unsigned Cost) {
          if (!One || Length < Cost || Length - Cost > MaxInstructions)
            return;
          const size_t First = One->Found.size();
          const uint64_t StepsBefore = One->stepsLeft();
          Complete &= One->run(Length - Cost, MaxLookups);
          Result.Steps += StepsBefore - One->stepsLeft();
          for (const Solution &New : ArrayRef(One->Found).drop_front(First)) {
            SmallVector<NodeId> Candidate =
                build(W, New, MoreSources, Goals, Wanted);
            const bool IsCheaper = cost(W.D, Candidate, W.Costs) < W.Current;
            Improved |= IsCheaper;
            // A shorter one can be worth a delay. The others would only fill
            // the e-graph, which combines them all with each other.
            if ((IsCheaper || Length < Ops) &&
                !is_contained(Result.Candidates, Candidate))
              Result.Candidates.push_back(std::move(Candidate));
          }
        };
        RunOne(S.WithoutZero, 0);
        RunOne(S.WithZero, ZeroCost);
        return Complete;
      };
      Searches All;
      Start(All);
      for (unsigned Length = MinLength; Length < Ops; ++Length) {
        bool Improved = false;
        // One more constant has to save an instruction.
        const unsigned MaxLookups =
            NumConstants + (W.Costs.ConstantsBeforeLoop ? Ops - Length : 0);
        const bool Complete = Run(All, Length, MaxLookups, Improved);
        if (Improved)
          return Result;
        if (!Complete) {
          Result.Status = SolveStatus::OutOfBudget;
          Result.IsTimeless = Result.Candidates.empty();
          return Result;
        }
      }
      Result.IsTimeless = Result.Candidates.empty();
      bool Improved = false;
      const bool Complete = !IsFastest && Ops <= MaxEqualCostInstructions &&
                            Run(All, Ops, NumConstants, Improved);
      if (Improved) {
        Result.IsTimeless = false;
        return Result;
      }
      Result.Status =
          Complete || IsFastest ? SolveStatus::Optimal : SolveStatus::Smallest;
      if (!NumOwn)
        return Result;

      // As many instructions, but fewer constants. The searches from above have
      // stopped at versions with all of them. We do not try to replace a load
      // by another instruction: it is often a part of the one that uses it.
      const SolveStatus Status = Result.Status;
      Result.Status = SolveStatus::Smallest;
      if (Ops > MaxEqualCostInstructions)
        return Result;
      for (unsigned MaxLookups = NumConstants; MaxLookups-- > 0;) {
        Searches Fewer;
        Start(Fewer);
        const bool Complete = Run(Fewer, Ops, MaxLookups, Improved);
        if (Improved) {
          Result.Status = SolveStatus::Improved;
          Result.IsTimeless = false;
          return Result;
        }
        if (!Complete)
          return Result;
      }
      Result.Status = Status;
      return Result;
    }

  private:
    /// How many instructions of a window only load a constant.
    static unsigned numLoads(const Window &W) {
      return W.Costs.ConstantsBeforeLoop ? 0 : W.Current.Constants;
    }

    /// Whether \p N is a constant that keeps or clears whole bytes.
    static bool selectsBytes(const Node &N) {
      return isConstant(N.Opcode) &&
             all_of(ArrayRef(constantValue(N)).take_front(N.Width / 8),
                    [](uint8_t Byte) { return Byte == 0 || Byte == 0xff; });
    }

    static bool mayHaveZeros(const Node &N) {
      if (N.Opcode == Op::Shuffle)
        return is_contained(ArrayRef(N.Mask).take_front(N.Width / 8), ZeroByte);
      return hasPositions(N.Opcode) || N.Opcode == Op::And ||
             N.Opcode == Op::AndN || N.Opcode == Op::Or;
    }

    static const Source *findSource(ArrayRef<Source> Sources, const Goal &G) {
      const Source *It = find_if(Sources, [&](const Source &S) {
        Goal Is;
        Is.Bytes = S.Bytes;
        Is.IsWide = S.IsWide;
        return G.isWeaker(Is);
      });
      return It == Sources.end() ? nullptr : It;
    }

    /// No instructions compute \p G before this cycle.
    unsigned earliest(const Goal &G, ArrayRef<Source> Sources) const {
      unsigned MinLatency = ~0u;
      for (const auto &Tables : T.Tables)
        for (const Table &Tab : Tables)
          if (!Tab.Entries.empty())
            MinLatency = std::min(MinLatency, Tab.Entries.front().Latency);
      for (const std::optional<unsigned> &Latency :
           {T.LookupLatency[0], T.LookupLatency[1], T.PermuteLatency})
        if (Latency)
          MinLatency = std::min(MinLatency, *Latency);
      if (MinLatency == ~0u)
        return 0;
      // All inputs that matter have to be joined by instructions with two
      // operands. Joining the two earliest values first is the fastest way.
      SmallVector<unsigned, MaxSources> Times;
      const unsigned Needed = G.sources();
      for (const Source &S : Sources)
        if (isInput(S.Bytes[0]) &&
            Needed >> (S.Bytes[0] - FirstInput) / WideBytes & 1)
          Times.push_back(S.Ready);
      if (Times.empty())
        return 0;
      if (Times.size() == 1)
        return Times[0] + MinLatency;
      while (Times.size() > 1) {
        sort(Times, std::greater<>());
        Times.pop_back();
        Times.back() += MinLatency;
      }
      return Times[0];
    }

    /// Adds the instructions of \p S to the window. Returns the outputs.
    static SmallVector<NodeId> build(Window &W, const Solution &S,
                                     ArrayRef<Source> Sources,
                                     ArrayRef<Goal> Goals,
                                     ArrayRef<Goal> Wanted) {
      NodeId Ids[MaxInstructions + 1];
      for (unsigned G : reverse(S.Order)) {
        const Step &I = S.Steps[G];
        NodeId Operands[2];
        for (unsigned Position : {0, 1}) {
          const unsigned Operand = I.Operands[Position];
          Operands[Position] = Operand < MaxSources ? Sources[Operand].Id
                                                    : Ids[Operand - MaxSources];
        }
        if (I.Entry)
          Ids[G] =
              W.D.shuffle(I.Width, I.Entry->Mask, Operands[0], Operands[1]);
        else if (I.IsPermute)
          Ids[G] = W.D.permuteElements(Operands[0],
                                       W.D.constant(I.Width, I.Positions));
        else
          Ids[G] = W.D.shuffleBytes(narrow(W, Operands[0], I.Width),
                                    W.D.constant(I.Width, I.Positions));
      }
      SmallVector<NodeId> Outputs;
      for (auto [G, Output] : zip_equal(Wanted, W.Outputs)) {
        NodeId Id;
        if (const Source *Known = findSource(Sources, G))
          Id = Known->Id;
        else
          Id = Ids[find_if(Goals,
                           [&G = G](const Goal &O) { return G.isWeaker(O); }) -
                   Goals.begin()];
        Outputs.push_back(narrow(W, Id, W.D[Output].Width));
      }
      return Outputs;
    }

    /// The lower part of a value, or all of it.
    static NodeId narrow(Window &W, NodeId Id, unsigned Width) {
      if (W.D[Id].Width == Width)
        return Id;
      ByteMask Mask = {};
      for (unsigned Byte = 0; Byte != Width / 8; ++Byte)
        Mask[Byte] = Byte;
      return W.D.shuffle(Width, Mask, Id, Id);
    }

    const Target T;
  };

}; // Sized

} // namespace

std::unique_ptr<WindowSolver>
createShuffleSolver(ArrayRef<ShuffleInstruction> Instructions, unsigned Width) {
  if (Width == 512)
    return std::make_unique<Sized<64>::ShuffleSolver>(Instructions);
  assert(Width == 256 && "no solver for this size");
  return std::make_unique<Sized<32>::ShuffleSolver>(Instructions);
}

} // namespace superopt
