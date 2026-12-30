// Finds simpler ways to compare unsigned numbers with constants.
//
// There is no instruction for that, so code uses a minimum or changes the sign
// of both numbers. Often there is something cheaper: a shift if the limit is a
// power of two, or a single sum if only the sign of the result matters. And a
// number that is not zero, as 1, is a minimum with 1.

#include "superopt/EGraph.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/Sequence.h"
#include "llvm/Support/MathExtras.h"
#include <cstring>
#include <map>

using namespace llvm;

namespace superopt {

namespace {

class LimitFinder {
public:
  LimitFinder(const EGraph &G, Dag &D, SmallVectorImpl<Rewrite> &Rewrites)
      : G(G), D(D), Rewrites(Rewrites) {}

  void run() {
    for (ClassId C = 0; C != G.idBound(); ++C)
      for (const Node &N : G.nodes(C))
        findComparison(C, N);
    for (ClassId C = 0; C != G.idBound(); ++C)
      for (const Node &N : G.nodes(C))
        if (N.Opcode == Op::Xor)
          for (auto [Value, Other] :
               {std::pair(N.Lhs, N.Rhs), std::pair(N.Rhs, N.Lhs)})
            if (isOnes(Other))
              if (auto It = Comparisons.find(Value); It != Comparisons.end())
                negate(C, It->second);
    for (const auto &[C, L] : Comparisons)
      useShifts(C, L);
    for (ClassId C = 0; C != G.idBound(); ++C)
      for (const Node &N : G.nodes(C)) {
        if (N.Opcode == Op::MoveMask)
          useSigns(C, N, N.Lhs);
        else if (N.Opcode == Op::Blend)
          useSigns(C, N, N.Third);
        else
          useMinimum(C, N);
      }
  }

private:
  /// The elements of a constant.
  using Elements = SmallVector<uint64_t, MaxBytes>;

  /// All ones in every element of Value that is at least the one of Limits, or
  /// in all others. Limits are not zero.
  struct Comparison {
    ClassId Value;
    unsigned ElementBytes;
    Elements Limits;
    bool IsAtLeast;
    NodeId Expr;
  };

  static uint64_t largest(unsigned Bytes) {
    return maskTrailingOnes<uint64_t>(Bytes * 8);
  }
  static uint64_t signBit(unsigned Bytes) {
    return uint64_t(1) << (Bytes * 8 - 1);
  }

  bool isOnes(ClassId C) const {
    const Node *N = G.constant(C);
    return N && N->Opcode == Op::Ones;
  }
  bool isZero(ClassId C) const {
    const Node *N = G.constant(C);
    return N && N->Opcode == Op::Zero;
  }
  std::optional<Elements> elements(ClassId C, unsigned Bytes) const {
    const Node *N = G.constant(C);
    if (!N)
      return std::nullopt;
    const ByteValue Value = constantValue(*N);
    Elements Result(N->Width / 8 / Bytes);
    for (auto [I, Element] : enumerate(Result))
      std::memcpy(&Element, &Value[I * Bytes], Bytes);
    return Result;
  }
  NodeId constant(unsigned Width, unsigned Bytes, const Elements &Numbers) {
    ByteValue Value = {};
    for (auto [I, Number] : enumerate(Numbers))
      std::memcpy(&Value[I * Bytes], &Number, Bytes);
    return D.constant(Width, Value);
  }
  template <typename Function>
  static Elements map(const Elements &Numbers, Function F) {
    Elements Result;
    for (uint64_t Number : Numbers)
      Result.push_back(F(Number));
    return Result;
  }

  /// An expression for a class: a constant if it is known to be one.
  NodeId leaf(ClassId C) {
    const Node *N = G.constant(C);
    return N ? D.withOperands(*N, 0, 0) : D.input(C, G.width(C));
  }

  /// The other operand of \p N if one of them is \p C.
  static std::optional<ClassId> otherThan(const Node &N, ClassId C) {
    if (N.Lhs == C)
      return N.Rhs;
    if (N.Rhs == C)
      return N.Lhs;
    return std::nullopt;
  }

  /// Remembers that \p C is \p Expr, which compares \p Value with \p Limits.
  void add(ClassId C, NodeId Expr, ClassId Value, unsigned Bytes,
           Elements Limits, bool IsAtLeast) {
    // Zero is not a limit: every number is at least that.
    if (!is_contained(Limits, 0) && !G.constant(Value))
      Comparisons.insert(
          {C, {Value, Bytes, std::move(Limits), IsAtLeast, Expr}});
  }

  void findComparison(ClassId C, const Node &N) {
    if (!isCompare(N.Opcode) || Comparisons.count(C))
      return;
    const unsigned Bytes = N.ElementBytes;
    // One more than the largest number is 0, and then not a limit.
    auto Next = [&](uint64_t Number) { return (Number + 1) & largest(Bytes); };

    if (N.Opcode == Op::CompareGreaterUnsigned) {
      for (bool IsAtLeast : {true, false}) {
        const ClassId Value = IsAtLeast ? N.Lhs : N.Rhs;
        if (const std::optional<Elements> K =
                elements(IsAtLeast ? N.Rhs : N.Lhs, Bytes))
          add(C, D.arithmetic(N.Opcode, Bytes, leaf(N.Lhs), leaf(N.Rhs)), Value,
              Bytes, IsAtLeast ? map(*K, Next) : *K, IsAtLeast);
      }
      return;
    }

    if (N.Opcode == Op::CompareGreater) {
      // Both numbers have another sign, so this compares unsigned ones.
      for (bool IsAtLeast : {true, false}) {
        const std::optional<Elements> K =
            elements(IsAtLeast ? N.Rhs : N.Lhs, Bytes);
        if (!K)
          continue;
        const ClassId Changed = IsAtLeast ? N.Lhs : N.Rhs;
        for (const Node &X : G.nodes(Changed)) {
          if (X.Opcode != Op::Xor)
            continue;
          for (auto [Value, Sign] :
               {std::pair(X.Lhs, X.Rhs), std::pair(X.Rhs, X.Lhs)}) {
            const std::optional<Elements> Signs = elements(Sign, Bytes);
            if (!Signs ||
                any_of(*Signs, [&](uint64_t S) { return S != signBit(Bytes); }))
              continue;
            const NodeId Operand = D.binary(Op::Xor, leaf(Value), leaf(Sign));
            add(C,
                IsAtLeast ? D.arithmetic(N.Opcode, Bytes, Operand, leaf(N.Rhs))
                          : D.arithmetic(N.Opcode, Bytes, leaf(N.Lhs), Operand),
                Value, Bytes,
                map(*K,
                    [&](uint64_t Number) {
                      Number ^= signBit(Bytes);
                      return IsAtLeast ? Next(Number) : Number;
                    }),
                IsAtLeast);
          }
        }
      }
      return;
    }

    for (auto [Side, Other] :
         {std::pair(N.Lhs, N.Rhs), std::pair(N.Rhs, N.Lhs)})
      for (const Node &M : G.nodes(Side)) {
        if (M.ElementBytes != Bytes)
          continue;
        if (M.Opcode == Op::MinUnsigned || M.Opcode == Op::MaxUnsigned) {
          // Value == min(Value, K) or max(Value, K)
          const std::optional<ClassId> Limit = otherThan(M, Other);
          const std::optional<Elements> K =
              Limit ? elements(*Limit, Bytes) : std::nullopt;
          if (!K)
            continue;
          const bool IsAtLeast = M.Opcode == Op::MaxUnsigned;
          add(C,
              D.arithmetic(
                  N.Opcode, Bytes, leaf(Other),
                  D.arithmetic(M.Opcode, Bytes, leaf(Other), leaf(*Limit))),
              Other, Bytes, IsAtLeast ? *K : map(*K, Next), IsAtLeast);
        } else if (M.Opcode == Op::SubtractSaturated && isZero(Other)) {
          // max(Value - K, 0) == 0, or with K - Value.
          for (bool IsAtLeast : {false, true}) {
            const ClassId Limit = IsAtLeast ? M.Lhs : M.Rhs;
            const std::optional<Elements> K = elements(Limit, Bytes);
            if (!K)
              continue;
            add(C,
                D.arithmetic(
                    N.Opcode, Bytes,
                    D.arithmetic(M.Opcode, Bytes, leaf(M.Lhs), leaf(M.Rhs)),
                    leaf(Other)),
                IsAtLeast ? M.Rhs : M.Lhs, Bytes,
                IsAtLeast ? *K : map(*K, Next), IsAtLeast);
          }
        }
      }
  }

  void negate(ClassId C, const Comparison &L) {
    const unsigned Width = G.width(C);
    Comparison Result = L; // before the map grows
    Result.IsAtLeast = !L.IsAtLeast;
    Result.Expr = D.binary(Op::Xor, L.Expr, D.constant(Op::Ones, Width));
    Comparisons.insert({C, std::move(Result)});
  }

  /// If only the upper bits decide, compares those with zeros or ones.
  void useShifts(ClassId C, const Comparison &L) {
    const unsigned Width = G.width(C), Bytes = L.ElementBytes;
    if (!all_equal(L.Limits))
      return; // needs the same distance for all
    const uint64_t Limit = L.Limits.front();
    const NodeId Value = D.input(L.Value, Width);
    if (isPowerOf2_64(Limit) && Limit != 1) {
      const NodeId Upper =
          D.shift(Op::ShiftRight, Bytes, Log2_64(Limit), Value);
      Rewrites.push_back(
          {C, L.Expr,
           D.arithmetic(L.IsAtLeast ? Op::CompareGreater : Op::CompareEqual,
                        Bytes, Upper, D.constant(Op::Zero, Width))});
    }
    const uint64_t Rest =
        largest(Bytes) - Limit + 1; // numbers from the limit on
    if (L.IsAtLeast && isPowerOf2_64(Rest) && Bytes != 1 && Bytes != 8)
      Rewrites.push_back({C, L.Expr,
                          D.arithmetic(Op::CompareEqual, Bytes,
                                       D.shift(Op::ShiftRightSigned, Bytes,
                                               Log2_64(Rest), Value),
                                       D.constant(Op::Ones, Width))});
  }

  /// A cheap value with the signs of \p L, or of the opposite if \p IsNegated.
  std::optional<NodeId> signsOf(const Comparison &L, bool IsNegated) {
    const unsigned Width = G.width(L.Value), Bytes = L.ElementBytes;
    const uint64_t Half = signBit(Bytes);
    const NodeId Value = D.input(L.Value, Width);
    auto Constant = [&](auto F) {
      return constant(Width, Bytes, map(L.Limits, F));
    };
    const bool AllSmall =
        all_of(L.Limits, [&](uint64_t K) { return K <= Half; });
    const bool AllLarge =
        all_of(L.Limits, [&](uint64_t K) { return K >= Half; });
    // The others have no saturated sums.
    const bool HasSaturated = Bytes <= 2;

    if (L.IsAtLeast != IsNegated) {
      if (AllSmall && AllLarge)
        return Value;
      if (AllSmall) {
        // The sum reaches the sign, or the number has it already.
        const NodeId Missing = Constant([&](uint64_t K) { return Half - K; });
        if (HasSaturated)
          return D.arithmetic(Op::AddSaturated, Bytes, Value, Missing);
        return D.binary(Op::Or, D.arithmetic(Op::Add, Bytes, Value, Missing),
                        Value);
      }
      if (AllLarge) {
        const NodeId Excess = Constant([&](uint64_t K) { return K - Half; });
        if (HasSaturated)
          return D.arithmetic(Op::SubtractSaturated, Bytes, Value, Excess);
        return D.binary(
            Op::And, D.arithmetic(Op::Subtract, Bytes, Value, Excess), Value);
      }
      return std::nullopt;
    }
    if (HasSaturated && AllSmall)
      return D.arithmetic(Op::SubtractSaturated, Bytes,
                          Constant([&](uint64_t K) { return Half + K - 1; }),
                          Value);
    // Shifts a one to the sign for every number below the limit.
    const unsigned Bits = Bytes * 8;
    if (!HasSaturated &&
        all_of(L.Limits, [&](uint64_t K) { return K <= Bits; }))
      return D.arithmetic(
          Op::ShiftLeftVariable, Bytes, Constant([&](uint64_t K) {
            return largest(Bytes) << (Bits - K) & largest(Bytes);
          }),
          Value);
    return std::nullopt;
  }

  /// \p N only reads the signs of \p Selector.
  void useSigns(ClassId C, const Node &N, ClassId Selector) {
    auto It = Comparisons.find(Selector);
    if (It == Comparisons.end() || It->second.ElementBytes != N.ElementBytes)
      return;
    const Comparison &L = It->second;
    if (N.Opcode == Op::MoveMask) {
      if (const std::optional<NodeId> Signs = signsOf(L, false))
        Rewrites.push_back({C, D.moveMask(N.ElementBytes, L.Expr),
                            D.moveMask(N.ElementBytes, *Signs)});
      return;
    }
    const NodeId IfClear = leaf(N.Lhs), IfSet = leaf(N.Rhs);
    const NodeId From = D.blend(N.ElementBytes, IfClear, IfSet, L.Expr);
    if (const std::optional<NodeId> Signs = signsOf(L, false))
      Rewrites.push_back(
          {C, From, D.blend(N.ElementBytes, IfClear, IfSet, *Signs)});
    if (const std::optional<NodeId> Signs = signsOf(L, true))
      Rewrites.push_back(
          {C, From, D.blend(N.ElementBytes, IfSet, IfClear, *Signs)});
  }

  /// The value of which \p C has all ones in every element that is not zero, if
  /// \p C is ~(Value == 0).
  std::optional<ClassId> notZero(ClassId C, unsigned Bytes) const {
    for (const Node &N : G.nodes(C))
      if (N.Opcode == Op::Xor)
        for (auto [Value, Other] :
             {std::pair(N.Lhs, N.Rhs), std::pair(N.Rhs, N.Lhs)})
          if (isOnes(Other))
            if (const auto Result = equalToZero(Value, Bytes))
              return Result;
    return std::nullopt;
  }
  std::optional<ClassId> equalToZero(ClassId C, unsigned Bytes) const {
    for (const Node &N : G.nodes(C))
      if (N.Opcode == Op::CompareEqual && N.ElementBytes == Bytes)
        for (auto [Value, Other] :
             {std::pair(N.Lhs, N.Rhs), std::pair(N.Rhs, N.Lhs)})
          if (isZero(Other) && !G.constant(Value))
            return Value;
    return std::nullopt;
  }

  /// Uses that a number is 1 if it is not zero in the form of a minimum.
  void useMinimum(ClassId C, const Node &N) {
    const unsigned Width = N.Width;
    // As an expression, to prove it.
    auto NotZero = [&](NodeId Value, unsigned Bytes) {
      return D.binary(Op::Xor,
                      D.arithmetic(Op::CompareEqual, Bytes, Value,
                                   D.constant(Op::Zero, Width)),
                      D.constant(Op::Ones, Width));
    };
    auto Minimum = [&](NodeId Value, unsigned Bytes) {
      return D.arithmetic(
          Op::MinUnsigned, Bytes, Value,
          constant(Width, Bytes, Elements(Width / 8 / Bytes, 1)));
    };

    if (N.Opcode == Op::AndN || N.Opcode == Op::And) {
      // ~(Value == 0) & K, where K is 0 or 1
      for (bool KIsRhs : {true, false}) {
        if (N.Opcode == Op::AndN && !KIsRhs)
          continue;
        const ClassId K = KIsRhs ? N.Rhs : N.Lhs, Mask = KIsRhs ? N.Lhs : N.Rhs;
        if (!G.constant(K))
          continue;
        for (unsigned Bytes : {1, 2, 4}) {
          const std::optional<ClassId> Value = N.Opcode == Op::AndN
                                                   ? equalToZero(Mask, Bytes)
                                                   : notZero(Mask, Bytes);
          if (!Value ||
              any_of(*elements(K, Bytes), [](uint64_t E) { return E > 1; }))
            continue;
          const NodeId X = leaf(*Value);
          Rewrites.push_back(
              {C, D.binary(Op::And, NotZero(X, Bytes), leaf(K)),
               D.arithmetic(Op::MinUnsigned, Bytes, X, leaf(K))});
        }
      }
      return;
    }
    const unsigned Bytes = N.ElementBytes;
    if (Bytes == 0 || Bytes > 4)
      return; // there is no such minimum
    if (N.Opcode == Op::ShiftRight && N.Amount == Bytes * 8 - 1) {
      if (const std::optional<ClassId> Value = notZero(N.Lhs, Bytes)) {
        const NodeId X = leaf(*Value);
        Rewrites.push_back(
            {C, D.shift(N.Opcode, Bytes, N.Amount, NotZero(X, Bytes)),
             Minimum(X, Bytes)});
      }
      return;
    }
    if (!isArithmetic(N.Opcode))
      return;
    // All ones are -1, so the opposite operation adds or subtracts 1.
    const bool IsAdd = N.Opcode == Op::Add;
    for (bool MaskIsRhs : {true, false}) {
      if (!MaskIsRhs && !IsAdd)
        continue;
      const ClassId Mask = MaskIsRhs ? N.Rhs : N.Lhs,
                    Other = MaskIsRhs ? N.Lhs : N.Rhs;
      if (const std::optional<ClassId> Value = notZero(Mask, Bytes)) {
        const NodeId X = leaf(*Value), Rest = leaf(Other);
        Rewrites.push_back(
            {C, D.arithmetic(N.Opcode, Bytes, Rest, NotZero(X, Bytes)),
             D.arithmetic(IsAdd ? Op::Subtract : Op::Add, Bytes, Rest,
                          Minimum(X, Bytes))});
      }
    }
  }

  const EGraph &G;
  Dag &D;
  SmallVectorImpl<Rewrite> &Rewrites;
  std::map<ClassId, Comparison> Comparisons;
};

/// An unsigned comparison as it is, where others need a second instruction for
/// it. Only AVX-512 can do that.
void findUnsigned(const EGraph &G, Dag &D, SmallVectorImpl<Rewrite> &Rewrites) {
  for (ClassId C = 0; C != G.idBound(); ++C)
    for (const Node &N : G.nodes(C)) {
      if (N.Opcode != Op::CompareEqual)
        continue;
      auto Leaf = [&](ClassId O) {
        const Node *K = G.constant(O);
        return K ? D.withOperands(*K, 0, 0) : D.input(O, N.Width);
      };
      for (auto [Side, Other] :
           {std::pair(N.Lhs, N.Rhs), std::pair(N.Rhs, N.Lhs)})
        for (const Node &M : G.nodes(Side)) {
          // What is not greater, if the comparison is true.
          ClassId Small, Large;
          const Node *K = G.constant(Other);
          if (M.Opcode == Op::SubtractSaturated && K && K->Opcode == Op::Zero) {
            Small = M.Lhs;
            Large = M.Rhs;
          } else if ((M.Opcode == Op::MinUnsigned ||
                      M.Opcode == Op::MaxUnsigned) &&
                     (M.Lhs == Other || M.Rhs == Other)) {
            Small = Other;
            Large = M.Lhs == Other ? M.Rhs : M.Lhs;
            if (M.Opcode == Op::MaxUnsigned)
              std::swap(Small, Large);
          } else {
            continue;
          }
          if (M.ElementBytes != N.ElementBytes)
            continue;
          Rewrites.push_back(
              {C,
               D.arithmetic(N.Opcode, N.ElementBytes, D.withOperands(M, Leaf),
                            Leaf(Other)),
               D.binary(Op::Xor,
                        D.arithmetic(Op::CompareGreaterUnsigned, N.ElementBytes,
                                     Leaf(Small), Leaf(Large)),
                        D.constant(Op::Ones, N.Width))});
        }
    }
}

} // namespace

void findUnsignedRewrites(const EGraph &G, Dag &D,
                          function_ref<bool(const Node &)> IsSupported,
                          SmallVectorImpl<Rewrite> &Rewrites) {
  if (IsSupported({Op::CompareGreaterUnsigned, 128, 0, 0, 1}))
    findUnsigned(G, D, Rewrites);
}

void findLimitRewrites(const EGraph &G, Dag &D,
                       SmallVectorImpl<Rewrite> &Rewrites) {
  LimitFinder(G, D, Rewrites).run();
}

} // namespace superopt
