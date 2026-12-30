#include "superopt/Check.h"
#include "Sat.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/Hashing.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/Sequence.h"
#include "llvm/ADT/SmallVectorExtras.h"
#include "llvm/Support/MathExtras.h"
#include <map>
#include <random>
#include <set>

using namespace llvm;

namespace superopt {

uint64_t truthTableWord(unsigned Input, unsigned Word) {
  static constexpr uint64_t Low[] = {0xaaaaaaaaaaaaaaaa, 0xcccccccccccccccc,
                                     0xf0f0f0f0f0f0f0f0, 0xff00ff00ff00ff00,
                                     0xffff0000ffff0000, 0xffffffff00000000};
  if (Input < 6)
    return Low[Input];
  return Word >> (Input - 6) & 1 ? ~uint64_t(0) : 0;
}

namespace {

/// Boolean functions as binary decision diagrams: each one tests a variable and
/// continues with one of two others. Variables are tested in ascending order
/// and equal functions are shared, so two functions are the same if and only if
/// they have the same number.
class Functions {
public:
  using Id = uint32_t;
  static constexpr Id False = 0, True = 1;
  /// Whether products of two variables have a reasonable size.
  static constexpr bool HasProducts = false;

  explicit Functions(unsigned MaxNodes) : MaxNodes(MaxNodes) {
    Nodes = {{NoVariable, 0, 0}, {NoVariable, 1, 1}};
  }

  Id variable(unsigned V) { return get(V, False, True); }

  /// If ? Then : Else
  Id select(Id If, Id Then, Id Else) {
    if (If == True || Then == Else)
      return Then;
    if (If == False)
      return Else;
    if (Then == True && Else == False)
      return If;
    const Key K(If, Then, Else);
    if (auto It = Selected.find(K); It != Selected.end())
      return It->second;
    if (isTooLarge())
      return False;
    const unsigned V = std::min(
        {Nodes[If].Variable, Nodes[Then].Variable, Nodes[Else].Variable});
    auto Part = [&](Id F, bool Value) {
      return Nodes[F].Variable != V ? F : Value ? Nodes[F].Set : Nodes[F].Clear;
    };
    const Id Clear =
        select(Part(If, false), Part(Then, false), Part(Else, false));
    const Id Set = select(Part(If, true), Part(Then, true), Part(Else, true));
    const Id Result = Clear == Set ? Clear : get(V, Clear, Set);
    Selected[K] = Result;
    return Result;
  }
  Id invert(Id F) { return select(F, False, True); }
  Id exclusiveOr(Id A, Id B) { return select(A, invert(B), B); }

  /// The variables with their values on one way to make \p F true. All others
  /// can be anything.
  SmallVector<std::pair<unsigned, bool>> solution(Id F) const {
    assert(F != False && "has no solution");
    SmallVector<std::pair<unsigned, bool>> Result;
    while (F != True) {
      const Node &N = Nodes[F];
      const bool IsSet = N.Clear == False;
      Result.push_back({N.Variable, IsSet});
      F = IsSet ? N.Set : N.Clear;
    }
    return Result;
  }

  /// Then all results are meaningless.
  bool isTooLarge() const { return Nodes.size() >= MaxNodes; }

private:
  using Key = std::tuple<Id, Id, Id>;
  static constexpr unsigned NoVariable = ~0u;
  struct Node {
    unsigned Variable;
    Id Clear, Set;
  };

  Id get(unsigned V, Id Clear, Id Set) {
    auto [It, Inserted] = Ids.try_emplace(Key(V, Clear, Set), Nodes.size());
    if (Inserted)
      Nodes.push_back({V, Clear, Set});
    return It->second;
  }

  const unsigned MaxNodes;
  SmallVector<Node, 0> Nodes;
  DenseMap<Key, Id> Ids;
  DenseMap<Key, Id> Selected;
};

/// Boolean functions as gates, for a SAT solver. In contrast to the class
/// above, two functions with different numbers can be the same, and only the
/// solver can tell. But everything has a reasonable size.
class Circuit {
public:
  /// Twice the number of a variable of the solver, plus one if negated.
  using Id = SatSolver::Literal;
  static constexpr Id False = 0, True = 1;
  static constexpr bool HasProducts = true;

  explicit Circuit(unsigned MaxNodes) : MaxNodes(MaxNodes) {
    Solver.addVariable(); // always false
    Solver.addClause({True});
  }

  Id variable(unsigned V) {
    auto [It, Inserted] = Variables.try_emplace(V, 0);
    if (Inserted)
      It->second = newGate();
    return It->second;
  }
  Id invert(Id F) { return F ^ 1; }

  Id select(Id If, Id Then, Id Else) {
    if (If & 1) {
      If ^= 1;
      std::swap(Then, Else);
    }
    if (If == False || Then == Else)
      return Else;
    if (Then == If)
      Then = True;
    else if (Then == invert(If))
      Then = False;
    if (Else == If)
      Else = False;
    else if (Else == invert(If))
      Else = True;
    if (Then == Else)
      return Then;
    if (Then == invert(Else))
      return exclusiveOr(If, Else);
    if (Then == False)
      return both(invert(If), Else);
    if (Then == True)
      return invert(both(invert(If), invert(Else)));
    if (Else == False)
      return both(If, Then);
    if (Else == True)
      return invert(both(If, invert(Then)));
    auto [It, Inserted] = Gates.try_emplace({If, Then, Else}, 0);
    if (Inserted) {
      const Id G = It->second = newGate();
      Solver.addClause({If ^ 1, Then ^ 1, G});
      Solver.addClause({If ^ 1, Then, G ^ 1});
      Solver.addClause({If, Else ^ 1, G});
      Solver.addClause({If, Else, G ^ 1});
      Solver.addClause({Then ^ 1, Else ^ 1, G});
      Solver.addClause({Then, Else, G ^ 1});
    }
    return It->second;
  }

  Id exclusiveOr(Id A, Id B) {
    const Id Negated = (A ^ B) & 1;
    A &= ~1u;
    B &= ~1u;
    if (A > B)
      std::swap(A, B);
    if (A == False)
      return B ^ Negated;
    if (A == B)
      return Negated;
    auto [It, Inserted] = Gates.try_emplace({A, B, IsXor}, 0);
    if (Inserted) {
      const Id G = It->second = newGate();
      Solver.addClause({A, B, G ^ 1});
      Solver.addClause({A ^ 1, B ^ 1, G ^ 1});
      Solver.addClause({A, B ^ 1, G});
      Solver.addClause({A ^ 1, B, G});
    }
    return It->second ^ Negated;
  }

  bool isTooLarge() const { return NumGates >= MaxNodes; }

  /// Whether \p A and \p B are the same function. If they are, later calls know
  /// that.
  SatSolver::Answer areEqual(Id A, Id B, uint64_t MaxConflicts) {
    switch (Solver.solve(exclusiveOr(A, B), MaxConflicts)) {
    case SatSolver::Answer::Yes:
      return SatSolver::Answer::No;
    case SatSolver::Answer::Unknown:
      return SatSolver::Answer::Unknown;
    case SatSolver::Answer::No:
      break;
    }
    Solver.addClause({A, B ^ 1});
    Solver.addClause({A ^ 1, B});
    return SatSolver::Answer::Yes;
  }
  uint64_t numConflicts() const { return Solver.numConflicts(); }

  /// After areEqual() said no: the values of all variables that show it.
  SmallVector<std::pair<unsigned, bool>> solution() const {
    SmallVector<std::pair<unsigned, bool>> Result;
    for (auto [V, Gate] : Variables)
      Result.push_back({V, Solver.value(Gate / 2)});
    return Result;
  }

private:
  static constexpr Id IsAnd = ~0u, IsXor = ~0u - 1; // never the last operand

  Id newGate() {
    ++NumGates;
    return 2 * Solver.addVariable();
  }

  Id both(Id A, Id B) {
    if (A > B)
      std::swap(A, B);
    if (A == False || A == invert(B))
      return False;
    if (A == True || A == B)
      return B;
    auto [It, Inserted] = Gates.try_emplace({A, B, IsAnd}, 0);
    if (Inserted) {
      const Id G = It->second = newGate();
      Solver.addClause({A, G ^ 1});
      Solver.addClause({B, G ^ 1});
      Solver.addClause({A ^ 1, B ^ 1, G});
    }
    return It->second;
  }

  const unsigned MaxNodes;
  unsigned NumGates = 0;
  SatSolver Solver;
  std::map<unsigned, Id> Variables;
  std::map<std::tuple<Id, Id, Id>, Id> Gates;
};

/// The order of the variables in a decision diagram. Which one is small depends
/// on the operations, and the wrong one can be too large for any limit.
enum class VariableOrder {
  FirstUse, // new variables are tested first
  /// The same bits of all inputs next to each other, and what decides how far
  /// others are moved before those.
  Interleaved,
};

/// Every bit of a value as a function of the bits of the inputs. \p Functions
/// is one of the classes above.
template <typename Functions> class BitFunctions {
public:
  using Function = typename Functions::Id;

  BitFunctions(const Dag &D, unsigned MaxNodes) : D(D), F(MaxNodes) {}

  /// Call this for low bits first. New variables are tested before all others.
  /// So the sum in each bit starts with that bit of the operands and goes on
  /// with the carry, which it shares with all higher bits.
  Function bit(NodeId Id, unsigned I) {
    // Follow operations that only select a bit of an operand.
    while (true) {
      const Node &N = D[Id];
      const unsigned Byte = I / 8;
      const ByteMask *Known =
          hasPositions(N.Opcode) ? knownPositions(Id) : nullptr;
      if (movesBytes(N.Opcode) || Known) {
        const unsigned Source = Known ? (*Known)[Byte] : byteSources(N)[Byte];
        if (Source == ZeroByte)
          return Functions::False;
        Id = Source < FromRhs ? N.Lhs : Known ? N.Third : N.Rhs;
        I = Source % FromRhs * 8 + I % 8;
        continue;
      }
      if (N.Opcode == Op::MoveMask) {
        const unsigned Size = N.ElementBytes * 8;
        if (I >= N.SourceBytes * 8u / Size)
          return Functions::False;
        I = I * Size + Size - 1;
        Id = N.Lhs;
        continue;
      }
      if (N.Opcode == Op::SignExtend) {
        I = signExtendSource(N, I);
        Id = N.Lhs;
        continue;
      }
      if (!isShift(N.Opcode))
        break;
      const unsigned Size = N.ElementBytes * 8;
      const unsigned InElement = I % Size;
      if (N.Opcode == Op::RotateLeft) {
        I = rotateSource(N, I);
      } else if (N.Opcode == Op::ShiftLeft) {
        if (InElement < N.Amount)
          return Functions::False;
        I -= N.Amount;
      } else if (InElement + N.Amount < Size) {
        I += N.Amount;
      } else if (N.Opcode == Op::ShiftRight) {
        return Functions::False;
      } else {
        I += Size - 1 - InElement;
      }
      Id = N.Lhs;
    }

    const Node &N = D[Id];
    if (isConstant(N.Opcode))
      return constantValue(N)[I / 8] >> I % 8 & 1 ? Functions::True
                                                  : Functions::False;
    if (isTest(N.Opcode) && I != 0)
      return Functions::False;
    if (isCompare(N.Opcode)) // all bits of an element are the same
      I -= I % (N.ElementBytes * 8);
    if (N.Opcode == Op::Input)
      if (const BitFacts *Facts = D.facts(N.Lhs)) {
        const unsigned Same = Facts->Same[I];
        if (Same >= BitFacts::Zero)
          return Same == BitFacts::One ? Functions::True : Functions::False;
        I = Same;
      }
    if (auto It = Bits.find({Id, I}); It != Bits.end())
      return It->second;
    if (isMultiply(N.Opcode) || N.Opcode == Op::SumOfDifferences) {
      const unsigned Size = N.ElementBytes * 8, First = I - I % Size;
      for (auto [Bit, Value] :
           enumerate(isMultiply(N.Opcode) ? multiply(N, First)
                                          : sumOfDifferences(N, First)))
        Bits[{Id, First + Bit}] = Value;
      return Bits.lookup({Id, I});
    }
    Function Result;
    if (N.Opcode == Op::Input) {
      Inputs[NextVariable] = {N.Lhs, I};
      Result = F.variable(NextVariable--);
    } else if (isCompare(N.Opcode)) {
      Result = compare(N, I);
    } else if (isTest(N.Opcode)) {
      Result = test(N);
    } else if (isMinMax(N.Opcode)) {
      const Function IsLess = isLess(Id, I - I % (N.ElementBytes * 8));
      const Function L = bit(N.Lhs, I), R = bit(N.Rhs, I);
      const bool IsMin =
          N.Opcode == Op::MinUnsigned || N.Opcode == Op::MinSigned;
      Result = IsMin ? F.select(IsLess, L, R) : F.select(IsLess, R, L);
    } else if (isVariableShift(N.Opcode)) {
      Result = shift(N, I);
    } else if (isPack(N.Opcode)) {
      Result = pack(N, I);
    } else if (hasPositions(N.Opcode)) {
      Result = lookUp(N, I);
    } else if (N.Opcode == Op::Ternary) {
      const Function L = bit(N.Lhs, I), R = bit(N.Rhs, I), T = bit(N.Third, I);
      auto Pair = [&](unsigned Rows) {
        return F.select(T, Rows & 2 ? Functions::True : Functions::False,
                        Rows & 1 ? Functions::True : Functions::False);
      };
      Result =
          F.select(L, F.select(R, Pair(N.Amount >> 6), Pair(N.Amount >> 4)),
                   F.select(R, Pair(N.Amount >> 2), Pair(N.Amount)));
    } else if (N.Opcode == Op::Blend) {
      const Function L = bit(N.Lhs, I), R = bit(N.Rhs, I);
      const unsigned Size = N.ElementBytes * 8;
      Result = F.select(bit(N.Third, I / Size * Size + Size - 1), R, L);
    } else {
      const Function L = bit(N.Lhs, I), R = bit(N.Rhs, I);
      switch (N.Opcode) {
      case Op::And:
        Result = F.select(L, R, Functions::False);
        break;
      case Op::Or:
        Result = F.select(L, Functions::True, R);
        break;
      case Op::Xor:
        Result = F.exclusiveOr(L, R);
        break;
      case Op::AndN:
        Result = F.select(L, Functions::False, R);
        break;
      case Op::Add:
      case Op::Subtract:
      case Op::AddSaturated:
      case Op::SubtractSaturated:
      case Op::AddSaturatedSigned:
      case Op::SubtractSaturatedSigned: {
        // Lhs - Rhs is Lhs + ~Rhs + 1.
        const bool IsSubtract = subtracts(N.Opcode);
        const unsigned Size = N.ElementBytes * 8;
        const Function Carry = I % Size ? carryFrom(Id, I - 1) : IsSubtract;
        Result = F.exclusiveOr(F.exclusiveOr(L, IsSubtract ? F.invert(R) : R),
                               Carry);
        if (isSaturated(N.Opcode)) {
          // Without a carry, the difference is negative.
          const Function Last = carryFrom(Id, I - I % Size + Size - 1);
          Result = IsSubtract ? F.select(Last, Result, Functions::False)
                              : F.select(Last, Functions::True, Result);
        }
        if (isSignedSaturated(N.Opcode)) {
          // It is out of range if both numbers have the same sign, but the sum
          // has the other one.
          const unsigned Sign = I - I % Size + Size - 1;
          const Function A = bit(N.Lhs, Sign);
          const Function B =
              IsSubtract ? F.invert(bit(N.Rhs, Sign)) : bit(N.Rhs, Sign);
          const Function Limit = I == Sign ? A : F.invert(A);
          // A carry into the sign makes the sum of two negative numbers fit.
          Result = F.select(F.exclusiveOr(A, B), Result,
                            F.select(F.exclusiveOr(A, carryFrom(Id, Sign - 1)),
                                     Limit, Result));
        }
        break;
      }
      case Op::Average: {
        // The sum without its lowest bit, but with the last carry.
        Result = carryFrom(Id, I);
        if ((I + 1) % (N.ElementBytes * 8))
          Result = F.exclusiveOr(
              F.exclusiveOr(bit(N.Lhs, I + 1), bit(N.Rhs, I + 1)), Result);
        break;
      }
      case Op::Absolute: {
        // ~x + 1 if x is negative, and x + 0 otherwise.
        const unsigned Size = N.ElementBytes * 8;
        const Function Sign = bit(N.Lhs, I - I % Size + Size - 1);
        Result = F.exclusiveOr(F.exclusiveOr(L, Sign),
                               I % Size ? negationCarry(Id, I - 1) : Sign);
        break;
      }
      default:
        llvm_unreachable("only moves bits");
      }
    }
    Bits[{Id, I}] = Result;
    return Result;
  }

  bool isTooLarge() const { return F.isTooLarge(); }
  /// Whether functions that differ are different values. Products of two
  /// variables are too large to compute, so they are only equal if their
  /// factors are.
  bool isExact() const { return IsExact; }

  /// The bit of an input, by key and number, that a variable stands for.
  std::pair<uint32_t, unsigned> input(unsigned Variable) const {
    return Inputs.lookup(Variable);
  }
  /// Whether a variable is an input, and not a part of a product.
  bool isInput(unsigned Variable) const { return Inputs.contains(Variable); }

  Functions &functions() { return F; }

  /// Makes variables for the values that variable shifts and lookups move
  /// before those for how far, or for positions. The other way around, their
  /// functions are far too large.
  void orderVariables(ArrayRef<NodeId> Order) {
    for (NodeId Id : Order)
      if (isVariableShift(D[Id].Opcode) ||
          (hasPositions(D[Id].Opcode) && !knownPositions(Id)))
        for (unsigned I = 0; I != D[Id].Width; ++I) {
          bit(D[Id].Lhs, I);
          if (hasThird(D[Id].Opcode))
            bit(D[Id].Third, I);
        }
  }

  /// See VariableOrder::Interleaved.
  void interleaveVariables(ArrayRef<NodeId> Order) {
    DenseSet<NodeId> Deciding; // inputs
    unsigned Size = 8, Width = 0;
    for (NodeId Id : Order) {
      const Node &N = D[Id];
      Size = std::max<unsigned>(Size, N.ElementBytes * 8);
      Width = std::max<unsigned>(Width, N.Width);
      if (isVariableShift(N.Opcode) ||
          (hasPositions(N.Opcode) && !knownPositions(Id)))
        for (NodeId Source : D.reachable(N.Rhs))
          if (D[Source].Opcode == Op::Input)
            Deciding.insert(Source);
    }
    for (bool Decides : {false, true})
      for (unsigned I = 0; I != Width; ++I)
        for (NodeId Id : Order)
          if (D[Id].Opcode == Op::Input && I < D[Id].Width &&
              Deciding.contains(Id) == Decides)
            bit(Id, I);
  }

private:
  static bool subtracts(Op O) {
    return O == Op::Subtract || O == Op::SubtractSaturated ||
           O == Op::SubtractSaturatedSigned;
  }

  /// Whether Lhs is less than Rhs in the element of \p Id that starts at bit \p
  /// First.
  Function isLess(NodeId Id, unsigned First) {
    if (auto It = Less.find({Id, First}); It != Less.end())
      return It->second;
    const Node &N = D[Id];
    Function Result = Functions::False;
    const unsigned Size = N.ElementBytes * 8;
    for (unsigned I = First; I != First + Size; ++I) {
      Function L = bit(N.Lhs, I), R = bit(N.Rhs, I);
      // A set sign bit makes a number smaller.
      if (isSignedMinMax(N.Opcode) && I == First + Size - 1)
        std::swap(L, R);
      Result = F.select(L, F.select(R, Result, Functions::False),
                        F.select(R, Functions::True, Result));
    }
    Less[{Id, First}] = Result;
    return Result;
  }

  /// Bit \p I of a shift by a variable distance.
  Function shift(const Node &N, unsigned I) {
    const unsigned Size = N.ElementBytes * 8, InElement = I % Size;
    const unsigned First = I - InElement, Steps = Log2_32(Size);
    const bool IsLeft = N.Opcode == Op::ShiftLeftVariable;
    // What the result is for every distance.
    SmallVector<Function, 64> Results(Size, Functions::False);
    for (unsigned Distance = 0; Distance != Size; ++Distance) {
      if (IsLeft ? Distance <= InElement : InElement + Distance < Size)
        Results[Distance] = bit(N.Lhs, IsLeft ? I - Distance : I + Distance);
    }
    Function Result =
        choose(std::move(Results), N.Rhs, to_vector(seq(First, First + Steps)));
    for (unsigned Bit = Steps; Bit != Size; ++Bit)
      Result = F.select(bit(N.Rhs, First + Bit), Functions::False, Result);
    return Result;
  }

  /// The element of \p Values with the number that is in \p Bits of \p Index.
  Function choose(SmallVector<Function, 64> Values, NodeId Index,
                  ArrayRef<unsigned> Bits) {
    assert(Values.size() == size_t(1) << Bits.size() && "wrong number of bits");
    for (unsigned Bit : Bits) {
      const Function IsSet = bit(Index, Bit);
      const unsigned Half = Values.size() / 2;
      for (unsigned J = 0; J != Half; ++J)
        Values[J] = F.select(IsSet, Values[2 * J + 1], Values[2 * J]);
      Values.truncate(Half);
    }
    return Values.front();
  }

  /// Bit \p I of an operation that takes parts of Lhs from variable positions.
  Function lookUp(const Node &N, unsigned I) {
    const PositionedBit P = positionedBit(N, I);
    SmallVector<Function, 64> Values;
    for (unsigned Source : P.Sources)
      Values.push_back(Source < N.Width ? bit(N.Lhs, Source)
                                        : bit(N.Third, Source - N.Width));
    const Function Result = choose(std::move(Values), N.Rhs, P.Position);
    return P.IsZero ? F.select(bit(N.Rhs, *P.IsZero), Functions::False, Result)
                    : Result;
  }

  /// Bit \p I of a pack.
  Function pack(const Node &N, unsigned I) {
    const unsigned Size = N.ElementBytes * 8, Half = Size / 2;
    const PackedElement From = packedElement(N, I / Half);
    const NodeId Operand = From.IsRhs ? N.Rhs : N.Lhs;
    const unsigned First = From.Number * Size, InElement = I % Half;
    const bool IsSigned = N.Opcode == Op::PackSigned;
    const Function Sign = bit(Operand, First + Size - 1);
    if (IsSigned && InElement == Half - 1)
      return Sign;
    // The number fits if these are copies of the sign, or zero.
    auto &Known = IsSigned ? OutsideSigned : OutsideUnsigned;
    auto [It, Inserted] = Known.try_emplace({Operand, First}, Functions::False);
    Function IsOutside = It->second;
    if (Inserted) {
      for (unsigned J = Half - IsSigned; J != Size - 1; ++J) {
        const Function Bit = bit(Operand, First + J);
        IsOutside = F.select(IsSigned ? F.exclusiveOr(Bit, Sign) : Bit,
                             Functions::True, IsOutside);
      }
      Known[{Operand, First}] = IsOutside; // the map may have changed
    }
    const Function Bit = bit(Operand, First + InElement);
    if (IsSigned)
      return F.select(IsOutside, F.invert(Sign), Bit);
    return F.select(Sign, Functions::False,
                    F.select(IsOutside, Functions::True, Bit));
  }

  Function compare(const Node &N, unsigned First) {
    const unsigned Size = N.ElementBytes * 8;
    const bool IsEqual = N.Opcode == Op::CompareEqual;
    // For the bits so far, seen as unsigned numbers.
    Function Result = IsEqual ? Functions::True : Functions::False;
    for (unsigned I = 0; I != Size; ++I) {
      Function L = bit(N.Lhs, First + I), R = bit(N.Rhs, First + I);
      if (IsEqual) {
        Result = F.select(F.exclusiveOr(L, R), Functions::False, Result);
        continue;
      }
      if (I == Size - 1 &&
          N.Opcode ==
              Op::CompareGreater) // a set sign bit makes a number smaller
        std::swap(L, R);
      Result = F.select(L, F.select(R, Result, Functions::True),
                        F.select(R, Functions::False, Result));
    }
    return Result;
  }

  Function test(const Node &N) {
    const unsigned Step = N.ElementBytes ? N.ElementBytes * 8 : 1;
    Function Result = Functions::True;
    for (unsigned I = Step - 1; I < N.SourceBytes * 8u; I += Step) {
      const Function L = bit(N.Lhs, I), R = bit(N.Rhs, I);
      const Function IsSet = N.Opcode == Op::TestZero
                                 ? F.select(L, R, Functions::False)
                                 : F.select(L, Functions::False, R);
      Result = F.select(IsSet, Functions::False, Result);
    }
    return Result;
  }

  /// The carry out of bit \p I of an addition or subtraction.
  Function carryFrom(NodeId Id, unsigned I) {
    if (auto It = Carries.find({Id, I}); It != Carries.end())
      return It->second;
    const Node &N = D[Id];
    const bool IsSubtract = subtracts(N.Opcode);
    // An average rounds up.
    const Function Carry = I % (N.ElementBytes * 8)
                               ? carryFrom(Id, I - 1)
                               : IsSubtract || N.Opcode == Op::Average;
    const Function L = bit(N.Lhs, I);
    Function R = bit(N.Rhs, I);
    if (IsSubtract)
      R = F.invert(R);
    // Two of the three are set.
    const Function Result = F.select(L, F.select(R, Functions::True, Carry),
                                     F.select(R, Carry, Functions::False));
    Carries[{Id, I}] = Result;
    return Result;
  }

  /// The carry out of bit \p I of an absolute value.
  Function negationCarry(NodeId Id, unsigned I) {
    if (auto It = Carries.find({Id, I}); It != Carries.end())
      return It->second;
    const unsigned Size = D[Id].ElementBytes * 8;
    const Function Sign = bit(D[Id].Lhs, I - I % Size + Size - 1);
    const Function Carry = I % Size ? negationCarry(Id, I - 1) : Sign;
    const Function Result = F.select(F.exclusiveOr(bit(D[Id].Lhs, I), Sign),
                                     Carry, Functions::False);
    Carries[{Id, I}] = Result;
    return Result;
  }

  using Number = SmallVector<Function, 32>; // lowest bit first

  /// \p Size bits of \p Id as a number with \p Bits.
  Number number(NodeId Id, unsigned First, unsigned Size, bool IsSigned,
                unsigned Bits) {
    Number Result;
    for (unsigned I = 0; I != Size; ++I)
      Result.push_back(bit(Id, First + I));
    const Function Sign = IsSigned ? Result.back() : Functions::False;
    Result.resize(Bits, Sign);
    return Result;
  }

  static bool isKnown(ArrayRef<Function> Number) {
    return all_of(Number, [](Function Bit) {
      return Bit == Functions::False || Bit == Functions::True;
    });
  }

  /// Adds \p L * \p R to \p Sum. All have the same size and wrap around. One of
  /// the factors has to be known, unless Functions::HasProducts.
  void addProduct(Number &Sum, Number L, Number R) {
    if (!isKnown(R) && (isKnown(L) || R < L))
      std::swap(L, R);
    assert((Functions::HasProducts || isKnown(R)) && "too large");
    if (!isKnown(R)) {
      for (unsigned Shift = 0; Shift != R.size(); ++Shift) {
        Number Part;
        for (unsigned I = 0; I + Shift != Sum.size(); ++I)
          Part.push_back(F.select(R[Shift], L[I], Functions::False));
        addShifted(Sum, Part, Shift, /*Subtracts=*/false);
      }
      return;
    }
    // As a sum of the fewest powers of two, some of them negative. Then -1 is
    // one subtraction and not an addition for every bit.
    uint64_t Factor = 0;
    for (auto [I, Bit] : enumerate(R))
      Factor |= uint64_t(Bit == Functions::True) << I;
    for (unsigned Shift = 0; Shift != R.size(); ++Shift, Factor >>= 1) {
      if (!(Factor & 1))
        continue;
      const bool Subtracts = Factor & 2;
      Factor += Subtracts ? 1 : -1;
      addShifted(Sum, L, Shift, Subtracts);
    }
  }

  /// Adds or subtracts \p Value, shifted to the left.
  void addShifted(Number &Sum, ArrayRef<Function> Value, unsigned Shift,
                  bool Subtracts) {
    Function Carry = Subtracts ? Functions::True : Functions::False;
    for (unsigned I = Shift; I != Sum.size(); ++I) {
      const Function A = Sum[I];
      const Function B =
          Subtracts ? F.invert(Value[I - Shift]) : Value[I - Shift];
      Sum[I] = F.exclusiveOr(F.exclusiveOr(A, B), Carry);
      Carry = F.select(A, F.select(B, Functions::True, Carry),
                       F.select(B, Carry, Functions::False));
    }
  }

  /// The element that starts at bit \p First.
  Number multiply(const Node &N, unsigned First) {
    const unsigned Size = N.ElementBytes * 8;
    const bool AddsTwo =
        N.Opcode == Op::MultiplyAddWords || N.Opcode == Op::MultiplyAddBytes;
    const bool OfHalves = N.Opcode == Op::MultiplyHalves;
    const unsigned FactorSize = AddsTwo || OfHalves ? Size / 2 : Size;
    const unsigned End = AddsTwo ? Size : FactorSize; // of the factors
    // New variables for all factors in turn, which keeps their sum small.
    for (unsigned Bit = 0; Bit != FactorSize; ++Bit)
      for (unsigned Factor = 0; Factor != End; Factor += FactorSize) {
        bit(N.Lhs, First + Factor + Bit);
        bit(N.Rhs, First + Factor + Bit);
      }

    // One bit more than the result, for sums that are out of its range.
    const unsigned Bits = N.Opcode == Op::MultiplyAddBytes ? 17
                          : N.Opcode == Op::MultiplyLow    ? Size
                          : OfHalves                       ? 64
                                                           : 32;
    const bool SignedL =
        N.Opcode == Op::MultiplyAddWords || N.Opcode == Op::MultiplyHighSigned;
    const bool SignedR = SignedL || N.Opcode == Op::MultiplyAddBytes;
    SmallVector<std::pair<Number, Number>, 2> Factors;
    for (unsigned Factor = 0; Factor != End; Factor += FactorSize)
      Factors.push_back(
          {number(N.Lhs, First + Factor, FactorSize, SignedL, Bits),
           number(N.Rhs, First + Factor, FactorSize, SignedR, Bits)});
    if (!Functions::HasProducts && any_of(Factors, [](const auto &Pair) {
          return !isKnown(Pair.first) && !isKnown(Pair.second);
        }))
      return unknownProduct(N, Factors);

    Number Sum(Bits, Functions::False);
    for (const auto &[L, R] : Factors)
      addProduct(Sum, L, R);
    if (N.Opcode == Op::MultiplyHigh || N.Opcode == Op::MultiplyHighSigned)
      Sum.erase(Sum.begin(), Sum.begin() + 16);
    if (N.Opcode == Op::MultiplyAddBytes) {
      const Function Sign = Sum.pop_back_val();
      const Function IsOutside = F.exclusiveOr(Sign, Sum.back());
      for (unsigned I = 0; I != 15; ++I)
        Sum[I] = F.select(IsOutside, F.invert(Sign), Sum[I]);
      Sum[15] = Sign;
    }
    return Sum;
  }

  /// The same variables whenever the factors are the same.
  Number unknownProduct(const Node &N,
                        ArrayRef<std::pair<Number, Number>> Factors) {
    IsExact = false;
    Number L, R;
    for (const auto &Pair : Factors) {
      append_range(L, Pair.first);
      append_range(R, Pair.second);
    }
    if (isCommutative(N.Opcode) && R < L)
      std::swap(L, R);
    auto [It, Inserted] = Products.try_emplace({N.Opcode, L, R});
    if (Inserted)
      for (unsigned I = 0; I != N.ElementBytes * 8u; ++I)
        It->second.push_back(F.variable(NextVariable--));
    return It->second;
  }

  /// The element of a SumOfDifferences that starts at bit \p First.
  Number sumOfDifferences(const Node &N, unsigned First) {
    constexpr unsigned SumBits = 11; // at most 8 * 255
    SmallVector<Number, 8> Parts;
    for (unsigned Byte = First; Byte != First + 64; Byte += 8) {
      Function IsLess = Functions::False;
      for (unsigned I = Byte; I != Byte + 8; ++I) {
        const Function L = bit(N.Lhs, I), R = bit(N.Rhs, I);
        IsLess = F.select(L, F.select(R, IsLess, Functions::False),
                          F.select(R, Functions::True, IsLess));
      }
      Number Large, Small;
      for (unsigned I = Byte; I != Byte + 8; ++I) {
        const Function L = bit(N.Lhs, I), R = bit(N.Rhs, I);
        Large.push_back(F.select(IsLess, R, L));
        Small.push_back(F.select(IsLess, L, R));
      }
      addShifted(Large, Small, 0, /*Subtracts=*/true);
      if (any_of(Large, [](Function Bit) { return Bit != Functions::False; })) {
        Large.resize(SumBits, Functions::False);
        Parts.push_back(std::move(Large));
      }
    }
    // Diagrams of longer sums are too large. Then the same sum is one of the
    // same numbers.
    constexpr unsigned MaxParts = 2;
    Number Sum(SumBits, Functions::False);
    if (Functions::HasProducts || Parts.size() <= MaxParts ||
        all_of(Parts, [](const Number &Part) { return isKnown(Part); })) {
      for (const Number &Part : Parts)
        addShifted(Sum, Part, 0, /*Subtracts=*/false);
    } else {
      IsExact = false;
      sort(Parts);
      Number Key;
      for (const Number &Part : Parts)
        append_range(Key, Part);
      auto [It, Inserted] =
          Products.try_emplace({N.Opcode, std::move(Key), Number()});
      if (Inserted)
        for (unsigned I = 0; I != SumBits; ++I)
          It->second.push_back(F.variable(NextVariable--));
      Sum = It->second;
    }
    Sum.resize(64, Functions::False);
    return Sum;
  }

  /// Where the operation \p Id, which has positions, takes its bytes from, or
  /// null if that depends on an input.
  const ByteMask *knownPositions(NodeId Id) {
    auto [It, Inserted] = Positions.try_emplace(Id);
    if (Inserted)
      if (std::optional<ByteValue> Value = evaluateConstant(D, D[Id].Rhs))
        It->second = positionSources(D[Id], *Value);
    return It->second ? &*It->second : nullptr;
  }

  const Dag &D;
  Functions F;
  unsigned NextVariable = ~0u - 2; // counts down, see bit()
  DenseMap<std::pair<NodeId, unsigned>, Function> Bits, Carries, Less;
  /// Whether the element of a value that starts at a bit does not fit into half
  /// the size.
  DenseMap<std::pair<NodeId, unsigned>, Function> OutsideSigned,
      OutsideUnsigned;
  DenseMap<unsigned, std::pair<uint32_t, unsigned>> Inputs; // by variable
  DenseMap<NodeId, std::optional<ByteMask>> Positions;      // by operation
  std::map<std::tuple<Op, Number, Number>, Number> Products;
  bool IsExact = true;
};

} // namespace

namespace {

/// Elements as sums of products of bytes or bits, with numbers as factors. That
/// wraps around like the elements do, so equal sums are equal elements. It
/// knows sums, products, left shifts, everything that moves bytes and
/// multiply-adds with constants, in any order. With bits, also everything that
/// moves those.
class ElementSums {
public:
  ElementSums(const Dag &D, bool UsesBits)
      : D(D), PartSize(UsesBits ? 1 : 8), MaxTerms(UsesBits ? 4096 : 256) {}

  /// Whether \p A and \p B are the same sums in elements of \p Bytes bytes. No
  /// other answer means anything.
  bool areSame(NodeId A, NodeId B, unsigned Bytes) {
    const uint64_t Mask = maskTrailingOnes<uint64_t>(Bytes * 8);
    for (unsigned First = 0; First != D[A].Width / 8u; First += Bytes) {
      Sum Difference = element(A, First, Bytes);
      add(Difference, element(B, First, Bytes), ~uint64_t(0));
      if (IsTooLarge || any_of(Difference, [&](const auto &Term) {
            return Term.second & Mask;
          }))
        return false;
    }
    return true;
  }

private:
  using Part = std::pair<NodeId, unsigned>; // of a value: which byte or bit
  using Term = SmallVector<Part, 2>;        // factors, sorted
  using Sum = std::map<Term, uint64_t>;     // with a number for each

  void add(Sum &To, const Sum &S, uint64_t Times) {
    for (const auto &[T, Count] : S)
      addTerm(To, T, Count * Times);
  }
  void addTerm(Sum &To, const Term &T, uint64_t Count) {
    if (Count == 0)
      return;
    if ((To[T] += Count) == 0)
      To.erase(T);
    IsTooLarge |= To.size() > MaxTerms;
  }
  void addProduct(Sum &To, const Sum &L, const Sum &R) {
    for (const auto &[TermL, CountL] : L)
      for (const auto &[TermR, CountR] : R) {
        if (IsTooLarge)
          return;
        Term T(TermL);
        append_range(T, TermR);
        sort(T);
        if (PartSize == 1) // the square of a bit is the bit
          T.erase(unique(T), T.end());
        addTerm(To, T, CountL * CountR);
      }
  }

  /// Follows operations that only move parts. Returns nothing for zero. Parts
  /// of constants have a value, see addPart().
  std::optional<Part> source(NodeId Id, unsigned I) {
    while (true) {
      const Node &N = D[Id];
      const unsigned Byte = I * PartSize / 8, InByte = I % (8 / PartSize);
      if (movesBytes(N.Opcode) ||
          (hasPositions(N.Opcode) && isConstant(D[N.Rhs].Opcode))) {
        const unsigned From =
            movesBytes(N.Opcode)
                ? byteSources(N)[Byte]
                : positionSources(N, constantValue(D[N.Rhs]))[Byte];
        if (From == ZeroByte)
          return std::nullopt;
        Id = From < FromRhs ? N.Lhs : movesBytes(N.Opcode) ? N.Rhs : N.Third;
        I = From % FromRhs * (8 / PartSize) + InByte;
        continue;
      }
      if (N.Opcode == Op::And || N.Opcode == Op::AndN) {
        std::optional<NodeId> Next;
        for (NodeId Mask : {N.Lhs, N.Rhs}) {
          if (!isConstant(D[Mask].Opcode))
            continue;
          const bool IsNegated = N.Opcode == Op::AndN && Mask == N.Lhs;
          const unsigned Value =
              partOfConstant(Mask, I) ^ (IsNegated ? largestPart() : 0);
          if (Value == 0)
            return std::nullopt;
          if (Value == largestPart() && (N.Opcode == Op::And || IsNegated))
            Next = Mask == N.Lhs ? N.Rhs : N.Lhs;
        }
        if (Next) {
          Id = *Next;
          continue;
        }
      }
      if (PartSize == 1 && isShift(N.Opcode)) {
        const unsigned Size = N.ElementBytes * 8, InElement = I % Size;
        if (N.Opcode == Op::RotateLeft) {
          I = rotateSource(N, I);
        } else if (N.Opcode == Op::ShiftLeft) {
          if (InElement < N.Amount)
            return std::nullopt;
          I -= N.Amount;
        } else if (InElement + N.Amount < Size) {
          I += N.Amount;
        } else if (N.Opcode == Op::ShiftRight) {
          return std::nullopt;
        } else {
          I += Size - 1 - InElement;
        }
        Id = N.Lhs;
        continue;
      }
      if (isConstant(N.Opcode) && partOfConstant(Id, I) == 0)
        return std::nullopt;
      return Part(Id, I);
    }
  }
  unsigned largestPart() const { return (1u << PartSize) - 1; }
  unsigned partOfConstant(NodeId Id, unsigned I) const {
    return constantValue(D[Id])[I * PartSize / 8] >>
               I % (8 / PartSize) * PartSize &
           largestPart();
  }

  /// Adds the value of byte \p I of \p Id.
  void addByte(Sum &To, NodeId Id, unsigned I, uint64_t Times) {
    const unsigned PerByte = 8 / PartSize;
    for (unsigned J = 0; J != PerByte; ++J) {
      const std::optional<Part> P = source(Id, I * PerByte + J);
      const uint64_t Value = Times << J * PartSize;
      if (P && isConstant(D[P->first].Opcode))
        addTerm(To, {}, Value * partOfConstant(P->first, P->second));
      else if (P)
        addTerm(To, {*P}, Value);
    }
  }

  /// Adds a 16-bit element of PMADDUBSW, if that is the exact sum of two bytes
  /// times numbers. Without \p Wraps, it must not be negative.
  bool addProducts(Sum &To, NodeId Id, unsigned First, uint64_t Times,
                   bool Wraps) {
    const Node &N = D[Id];
    if (N.Opcode != Op::MultiplyAddBytes || First % 2 ||
        !isConstant(D[N.Rhs].Opcode))
      return false;
    const ByteValue Factors = constantValue(D[N.Rhs]);
    const int Factor0 = int8_t(Factors[First]),
              Factor1 = int8_t(Factors[First + 1]);
    const int Largest = 255 * (std::max(Factor0, 0) + std::max(Factor1, 0));
    const int Smallest = 255 * (std::min(Factor0, 0) + std::min(Factor1, 0));
    if (Largest > INT16_MAX || Smallest < (Wraps ? INT16_MIN : 0))
      return false;
    addByte(To, N.Lhs, First, Times * uint64_t(int64_t(Factor0)));
    addByte(To, N.Lhs, First + 1, Times * uint64_t(int64_t(Factor1)));
    return true;
  }

  const Sum &element(NodeId Id, unsigned First, unsigned Bytes) {
    const std::tuple Key(Id, First, Bytes);
    if (auto It = Elements.find(Key); It != Elements.end())
      return It->second;
    Sum Result = compute(Id, First, Bytes);
    return Elements[Key] = std::move(Result);
  }

  /// Where whole byte \p I of \p Id comes from. Nothing for zero.
  std::optional<Part> sourceOfByte(NodeId Id, unsigned I) {
    const unsigned PerByte = 8 / PartSize;
    std::optional<Part> First = source(Id, I * PerByte);
    for (unsigned J = 1; J != PerByte; ++J) {
      const std::optional<Part> P = source(Id, I * PerByte + J);
      if (P != (First ? std::optional(Part(First->first, First->second + J))
                      : std::nullopt))
        return Part(Id, I); // from several places
    }
    if (First && First->second % PerByte)
      return Part(Id, I);
    if (First)
      First->second /= PerByte;
    return First;
  }

  Sum compute(NodeId Id, unsigned First, unsigned Bytes) {
    Sum Result;
    if (IsTooLarge)
      return Result;
    const Node &N = D[Id];
    if (N.ElementBytes == Bytes) {
      switch (N.Opcode) {
      case Op::Add:
      case Op::Subtract:
        add(Result, element(N.Lhs, First, Bytes), 1);
        add(Result, element(N.Rhs, First, Bytes),
            N.Opcode == Op::Add ? 1 : ~uint64_t(0));
        return Result;
      case Op::ShiftLeft:
        add(Result, element(N.Lhs, First, Bytes), uint64_t(1) << N.Amount);
        return Result;
      case Op::MultiplyLow:
        addProduct(Result, element(N.Lhs, First, Bytes),
                   element(N.Rhs, First, Bytes));
        return Result;
      case Op::MultiplyHalves: {
        // As sums that do not wrap around.
        Sum L, R;
        for (unsigned I = 0; I != Bytes / 2; ++I) {
          addByte(L, N.Lhs, First + I, uint64_t(1) << I * 8);
          addByte(R, N.Rhs, First + I, uint64_t(1) << I * 8);
        }
        addProduct(Result, L, R);
        return Result;
      }
      default:
        break;
      }
    }
    SmallVector<std::optional<Part>, 8> Sources; // bytes
    for (unsigned I = 0; I != Bytes; ++I)
      Sources.push_back(sourceOfByte(Id, First + I));
    // Where bytes I to I + Size of the sources start, if they are in one piece
    // at the start of an element.
    auto WholeAt = [&](unsigned I, unsigned Size,
                       unsigned Alignment) -> std::optional<Part> {
      const std::optional<Part> Start = Sources[I];
      if (!Start || Start->second % Alignment)
        return std::nullopt;
      for (unsigned J = 1; J != Size; ++J)
        if (Sources[I + J] != Part(Start->first, Start->second + J))
          return std::nullopt;
      return Start;
    };
    // An element that moved, or one shifted to the left by whole bytes. What
    // that shifts out would wrap around.
    unsigned Zeros = 0;
    while (Zeros != Bytes && !Sources[Zeros])
      ++Zeros;
    if (Zeros == Bytes)
      return Result;
    if (const std::optional<Part> Moved = WholeAt(Zeros, Bytes - Zeros, Bytes);
        Moved && Moved->first != Id) {
      add(Result, element(Moved->first, Moved->second, Bytes),
          uint64_t(1) << Zeros * 8);
      return Result;
    }
    for (unsigned I = 0; I != Bytes; ++I) {
      if (I % 2 == 0 && Bytes > 1)
        if (const std::optional<Part> Word = WholeAt(I, 2, 2);
            Word && addProducts(Result, Word->first, Word->second,
                                uint64_t(1) << I * 8, /*Wraps=*/Bytes == 2)) {
          ++I;
          continue;
        }
      addByte(Result, Id, First + I, uint64_t(1) << I * 8);
    }
    return Result;
  }

  const Dag &D;
  const unsigned PartSize; // in bits
  const size_t MaxTerms;
  std::map<std::tuple<NodeId, unsigned, unsigned>, Sum> Elements;
  bool IsTooLarge = false;
};

} // namespace

/// Whether \p A and \p B are the same sum. That is a complete proof, but no
/// other answer means anything.
static bool isSameSum(const Dag &D, NodeId A, NodeId B) {
  auto SizeOf = [&](NodeId Id) -> unsigned {
    const Node &N = D[Id];
    return isArithmetic(N.Opcode) || N.Opcode == Op::MultiplyLow ||
                   N.Opcode == Op::MultiplyAddBytes ||
                   N.Opcode == Op::MultiplyHalves
               ? N.ElementBytes
               : 0;
  };
  // Larger elements may contain smaller ones, but carries stay inside of them.
  const unsigned Bytes = std::max(SizeOf(A), SizeOf(B));
  if (!Bytes)
    return false;
  if (ElementSums(D, /*UsesBits=*/false).areSame(A, B, Bytes))
    return true;
  // Bits take longer, and everything but these products has other proofs.
  auto HasProduct = [&](NodeId Root) {
    return any_of(D.reachable(Root), [&](NodeId Id) {
      const Node &N = D[Id];
      return (N.Opcode == Op::MultiplyHalves || N.Opcode == Op::MultiplyLow) &&
             !isConstant(D[N.Lhs].Opcode) && !isConstant(D[N.Rhs].Opcode);
    });
  };
  return HasProduct(A) && HasProduct(B) &&
         ElementSums(D, /*UsesBits=*/true).areSame(A, B, Bytes);
}

namespace {

/// The bits that have to be compared for two values to be equal.
struct BitRange {
  unsigned Step = 8, End = 1;
};

} // namespace

/// Many operations treat all bits, all bytes or all elements alike. Then it is
/// enough to look at one of them.
static BitRange bitsToCompare(const Dag &D, ArrayRef<NodeId> Order,
                              unsigned Width) {
  auto [Step, End] = BitRange();
  for (NodeId Id : Order) {
    const Node &N = D[Id];
    if (N.Opcode == Op::Input && D.facts(N.Lhs)) {
      Step = 1;
      End = Width;
    }
    if (movesBytes(N.Opcode) || hasPositions(N.Opcode))
      End = Width;
    // The bits of a position have different meanings.
    if (hasPositions(N.Opcode) && !isConstant(D[N.Rhs].Opcode))
      Step = 1;
    if (N.Opcode == Op::MoveMask || N.Opcode == Op::SignExtend ||
        isPack(N.Opcode)) {
      Step = 1;
      End = Width;
    }
    if (isShift(N.Opcode) || isElementwise(N.Opcode) || N.Opcode == Op::Blend) {
      Step = 1;
      End = std::max(End, 64u);
    }
    if (N.Opcode == Op::Const) {
      const auto Bytes = ArrayRef(N.Mask).take_front(N.Width / 8);
      if (any_of(Bytes, [](uint8_t Byte) { return Byte && Byte != 0xff; }))
        Step = 1;
      const bool Repeats =
          Bytes.drop_front(std::min<size_t>(8, Bytes.size()))
              .equals(Bytes.drop_back(std::min<size_t>(8, Bytes.size())));
      End = std::max(End, Repeats ? 64u : Width);
    }
  }
  return {Step, std::min(End, Width)};
}

using Counterexample = DenseMap<uint32_t, ByteValue>;

template <typename Functions>
static void setInputs(const BitFunctions<Functions> &F,
                      ArrayRef<std::pair<unsigned, bool>> Solution,
                      Counterexample &Out) {
  for (auto [Variable, Value] : Solution) {
    if (!F.isInput(Variable))
      continue;
    const auto [Key, Bit] = F.input(Variable);
    Out[Key][Bit / 8] |= Value << Bit % 8;
  }
}

static Verdict checkWithDiagrams(const Dag &D, NodeId A, NodeId B,
                                 ArrayRef<NodeId> Order, BitRange Range,
                                 VariableOrder Variables, unsigned MaxNodes,
                                 Counterexample *Example) {
  BitFunctions<Functions> F(D, MaxNodes);
  if (Variables == VariableOrder::FirstUse)
    F.orderVariables(Order);
  else
    F.interleaveVariables(Order);
  for (unsigned I = 0; I < Range.End; I += Range.Step) {
    const Functions::Id InA = F.bit(A, I), InB = F.bit(B, I);
    if (F.isTooLarge())
      return Verdict::Unknown;
    if (InA == InB)
      continue;
    if (!F.isExact())
      return Verdict::Unknown;
    if (Example) {
      const Functions::Id Difference = F.functions().exclusiveOr(InA, InB);
      if (F.isTooLarge())
        return Verdict::Unknown;
      setInputs(F, F.functions().solution(Difference), *Example);
    }
    return Verdict::Different;
  }
  return Verdict::Equal;
}

/// Slower than diagrams where those are small, but does not need an order of
/// variables, and knows what products of two variables are.
static Verdict checkWithSat(const Dag &D, NodeId A, NodeId B, BitRange Range,
                            uint64_t MaxConflicts, Counterexample *Example) {
  BitFunctions<Circuit> F(D, /*MaxNodes=*/1 << 18);
  for (unsigned I = 0; I < Range.End; I += Range.Step) {
    const Circuit::Id InA = F.bit(A, I), InB = F.bit(B, I);
    if (F.isTooLarge())
      return Verdict::Unknown;
    if (InA == InB)
      continue;
    Circuit &C = F.functions();
    if (C.numConflicts() >= MaxConflicts)
      return Verdict::Unknown;
    switch (C.areEqual(InA, InB, MaxConflicts - C.numConflicts())) {
    case SatSolver::Answer::Yes:
      continue;
    case SatSolver::Answer::Unknown:
      return Verdict::Unknown;
    case SatSolver::Answer::No:
      if (Example)
        setInputs(F, C.solution(), *Example);
      return Verdict::Different;
    }
  }
  return Verdict::Equal;
}

/// A new input for the value \p Id of \p D. What is assumed about it stays true
/// if it is an input already.
static NodeId inputFor(const Dag &D, NodeId Id, Dag &Out) {
  if (D[Id].Opcode == Op::Input)
    if (const BitFacts *Facts = D.facts(D[Id].Lhs))
      Out.assume(Id, *Facts);
  return Out.input(Id, D[Id].Width);
}

/// Copies \p A and \p B to \p Out, but with inputs for the last values that
/// both need. Returns false if there are none except for inputs and constants.
static bool cutAtSharedValues(const Dag &D, NodeId &A, NodeId &B, Dag &Out) {
  const SmallVector<NodeId> OfA = D.reachable(A), OfB = D.reachable(B);
  DenseSet<NodeId> InA(OfA.begin(), OfA.end()), Shared;
  for (NodeId Id : OfB)
    if (InA.contains(Id))
      Shared.insert(Id);
  if (none_of(Shared, [&](NodeId Id) { return hasOperands(D[Id].Opcode); }))
    return false;
  std::set<NodeId, std::greater<>> Needed = {A, B};
  for (NodeId Id : Needed) // also visits what we add
    if (!Shared.contains(Id))
      for (NodeId Operand : operands(D[Id]))
        Needed.insert(Operand);
  DenseMap<NodeId, NodeId> Copy;
  for (NodeId Id : reverse(Needed)) {
    const Node &N = D[Id];
    Copy[Id] =
        Shared.contains(Id) && !isConstant(N.Opcode)
            ? inputFor(D, Id, Out)
            : Out.withOperands(N, [&](NodeId O) { return Copy.lookup(O); });
  }
  A = Copy.lookup(A);
  B = Copy.lookup(B);
  return true;
}

Verdict checkEquivalent(const Dag &D, NodeId A, NodeId B, unsigned MaxNodes,
                        Counterexample *Example, uint64_t MaxConflicts) {
  assert(D[A].Width == D[B].Width && "comparing values of different widths");
  if (A == B || isSameSum(D, A, B))
    return Verdict::Equal;
  // The limits are for values of up to 256 bits, and larger ones have more
  // parts that are as hard.
  const unsigned Scale = std::max(1, D[A].Width / 256);
  MaxNodes *= Scale;
  MaxConflicts *= Scale;

  // Often it does not matter how shared values are computed. If it does, this
  // says that they are different, but not for which inputs.
  const unsigned MaxNodesForParts = Scale << 14;
  Dag Last;
  if (NodeId LastA = A, LastB = B; cutAtSharedValues(D, LastA, LastB, Last)) {
    SmallVector<NodeId> Order = Last.reachable(LastA);
    append_range(Order, Last.reachable(LastB));
    if (isSameSum(Last, LastA, LastB) ||
        checkWithDiagrams(
            Last, LastA, LastB, Order, bitsToCompare(Last, Order, D[A].Width),
            VariableOrder::FirstUse, std::min(MaxNodes, MaxNodesForParts),
            nullptr) == Verdict::Equal)
      return Verdict::Equal;
  }

  SmallVector<NodeId> Order = D.reachable(A);
  append_range(Order, D.reachable(B));
  const BitRange Range = bitsToCompare(D, Order, D[A].Width);
  for (VariableOrder Variables :
       {VariableOrder::FirstUse, VariableOrder::Interleaved})
    if (const Verdict V = checkWithDiagrams(D, A, B, Order, Range, Variables,
                                            MaxNodes, Example);
        V != Verdict::Unknown)
      return V;
  return MaxConflicts ? checkWithSat(D, A, B, Range, MaxConflicts, Example)
                      : Verdict::Unknown;
}

/// Copies \p A and \p B to \p Out, but only their last operations: \p Depth of
/// them on every path, and constants. With \p OnlyLogic, paths also end at
/// everything but bitwise operations. Returns whether that is everything.
static bool copyLastOperations(const Dag &D, NodeId &A, NodeId &B,
                               unsigned Depth, bool OnlyLogic, Dag &Out) {
  auto IsEnd = [&](NodeId Id, unsigned Steps) {
    return Steps >= Depth || (OnlyLogic && !isLogic(D[Id].Opcode));
  };
  // The shortest path to one of the two. Users have larger ids.
  std::map<NodeId, unsigned, std::greater<>> Distance = {{A, 0}, {B, 0}};
  bool IsComplete = true;
  for (const auto &[Id, Steps] : Distance) { // also visits what we add
    if (!hasOperands(D[Id].Opcode))
      continue;
    if (IsEnd(Id, Steps)) {
      IsComplete = false;
      continue;
    }
    for (NodeId Operand : operands(D[Id])) {
      auto [It, Inserted] = Distance.try_emplace(Operand, Steps + 1);
      if (!Inserted)
        It->second = std::min(It->second, Steps + 1);
    }
  }
  DenseMap<NodeId, NodeId> Copy;
  for (auto [Id, Steps] : reverse(Distance)) {
    const Node &N = D[Id];
    if (isConstant(N.Opcode))
      Copy[Id] = Out.withOperands(N, 0, 0);
    else if (N.Opcode == Op::Input || IsEnd(Id, Steps))
      Copy[Id] = inputFor(D, Id, Out);
    else
      Copy[Id] = Out.withOperands(N, [&](NodeId O) { return Copy.lookup(O); });
  }
  A = Copy.lookup(A);
  B = Copy.lookup(B);
  return IsComplete;
}

Verdict checkLastOperations(const Dag &D, NodeId A, NodeId B,
                            unsigned MaxDepth) {
  // Equal results for any inputs are equal for the real ones. Different ones
  // may be a matter of operations that we did not look at.
  auto Check = [&](unsigned Depth, bool OnlyLogic, bool &IsComplete,
                   uint64_t MaxConflicts = 0) {
    Dag Last;
    NodeId LastA = A, LastB = B;
    IsComplete = copyLastOperations(D, LastA, LastB, Depth, OnlyLogic, Last);
    return checkEquivalent(Last, LastA, LastB,
                           MaxConflicts ? DefaultMaxNodes : 1 << 14, nullptr,
                           MaxConflicts);
  };
  bool IsComplete;
  // This is cheap for any number of operations, because all bits are alike.
  if (Check(/*Depth=*/32, /*OnlyLogic=*/true, IsComplete) == Verdict::Equal)
    return Verdict::Equal;
  for (unsigned Depth = 2; Depth <= MaxDepth; Depth *= 2) {
    const Verdict V = Check(Depth, /*OnlyLogic=*/false, IsComplete);
    if (V == Verdict::Equal || (IsComplete && V != Verdict::Unknown))
      return V;
    if (IsComplete)
      break;
  }
  // The solvers prove whole windows with this effort. They are not deeper.
  constexpr unsigned MaxDepthOfWindow = 8;
  for (unsigned Depth = 2; Depth <= std::min(MaxDepth, MaxDepthOfWindow);
       Depth *= 2) {
    const Verdict V =
        Check(Depth, /*OnlyLogic=*/false, IsComplete, DefaultMaxConflicts);
    if (V == Verdict::Equal || IsComplete)
      return V;
  }
  return Verdict::Unknown;
}

SmallVector<Verdict> checkBlocks(const Dag &D, ArrayRef<NodeId> A,
                                 ArrayRef<NodeId> B,
                                 DenseMap<NodeId, unsigned> *EqualTo) {
  std::set<NodeId> Needed;
  for (ArrayRef<NodeId> Roots : {A, B})
    for (NodeId Root : Roots)
      for (NodeId Id : D.reachable(Root))
        Needed.insert(Id);
  const SmallVector<NodeId> Order(Needed.begin(), Needed.end());

  // Values that are different for random inputs are different. Most others are
  // equal, but that needs a proof. Comparisons of random numbers are nearly
  // always false, so half of the samples have few different numbers. Some are
  // the same after a shuffle of their bytes.
  constexpr unsigned Words = MaxBytes / 8, Samples = 8;
  SmallVector<hash_code> Hashes(Order.size(), hash_code(0));
  SmallVector<uint64_t, 0> First; // the values of the first sample
  BitVector Varies(Order.size()); // whether any other one is different
  std::mt19937_64 Random(1);
  for (unsigned Sample = 0; Sample != Samples; ++Sample) {
    const uint32_t Byte = Random() & 0xff;
    const uint32_t Common[] = {0, ~0u, Byte * 0x01010101,
                               static_cast<uint32_t>(Random())};
    std::map<std::pair<uint32_t, unsigned>, uint64_t> Inputs;
    const auto Values =
        evaluateAll(D, Order, Words, [&](uint32_t Key, unsigned I) {
          auto [It, Inserted] = Inputs.try_emplace({Key, I});
          if (Inserted) {
            const uint64_t R = Random();
            It->second = Sample % 2 == 0 ? R
                                         : uint64_t(Common[R % 4]) << 32 |
                                               Common[R / 4 % 4];
          }
          return It->second;
        });
    for (auto [Index, Id] : enumerate(Order)) {
      const unsigned Width = D[Id].Width;
      hash_code Hash = hash_combine(Hashes[Index], Width);
      for (unsigned I = 0; I < Width; I += 64) {
        const uint64_t Used =
            maskTrailingOnes<uint64_t>(std::min(Width - I, 64u));
        const unsigned Word = Index * Words + I / 64;
        Hash = hash_combine(Hash, Values[Word] & Used);
        if (Sample && (Values[Word] ^ First[Word]) & Used)
          Varies.set(Index);
      }
      Hashes[Index] = Hash;
    }
    if (Sample == 0)
      First = Values;
  }

  // Many comparisons are false for all samples. They look the same, but that
  // does not mean much, so only try hard if they should be equal.
  DenseMap<NodeId, NodeId> Counterparts;
  for (auto [Old, New] : zip_equal(A, B)) {
    Counterparts.try_emplace(Old, New);
    Counterparts.try_emplace(New, Old);
  }

  // Build both versions again. Values that are proved to be equal become the
  // same node, so later ones only differ in what comes after them.
  Dag Merged;
  Merged.copyFacts(D);
  DenseMap<NodeId, NodeId> Copy;
  DenseMap<uint64_t, SmallVector<NodeId, 1>> ByHash;
  constexpr unsigned MaxTries = 4;
  for (auto [Index, Id] : enumerate(Order)) {
    const Node &N = D[Id];
    NodeId New =
        Merged.withOperands(N, [&](NodeId O) { return Copy.lookup(O); });
    SmallVector<NodeId, 1> &Same = ByHash[size_t(Hashes[Index])];
    std::optional<NodeId> Expected;
    if (auto It = Counterparts.find(Id); It != Counterparts.end())
      if (auto Other = Copy.find(It->second); Other != Copy.end())
        if (auto *Pos = find(Same, Other->second); Pos != Same.end()) {
          Expected = *Pos;
          std::rotate(Same.begin(), Pos, std::next(Pos));
        }
    if (!is_contained(Same, New)) {
      const bool IsLikely = Varies[Index];
      auto *Known = find_if(ArrayRef(Same).take_front(MaxTries), [&](NodeId O) {
        return Merged[O].Width == N.Width &&
               checkLastOperations(Merged, O, New,
                                   IsLikely || O == Expected ? 32 : 2) ==
                   Verdict::Equal;
      });
      if (Known != ArrayRef(Same).take_front(MaxTries).end())
        New = *Known;
      else
        Same.push_back(New);
    }
    Copy[Id] = New;
  }

  if (EqualTo)
    *EqualTo = Copy;

  auto HashOf = [&](NodeId Id) {
    return Hashes[lower_bound(Order, Id) - Order.begin()];
  };
  return map_to_vector(zip_equal(A, B), [&](const auto &Pair) {
    auto [Old, New] = Pair;
    if (Copy.lookup(Old) == Copy.lookup(New))
      return Verdict::Equal;
    if (HashOf(Old) != HashOf(New))
      return Verdict::Different;
    // Nothing on the way is equal, for example because everything has another
    // size now. This is the last chance, so try as hard as for a window.
    return checkEquivalent(D, Old, New) == Verdict::Equal ? Verdict::Equal
                                                          : Verdict::Unknown;
  });
}

} // namespace superopt
