#include "superopt/Check.h"
#include "superopt/EGraph.h"
#include "superopt/Optimize.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"
#include <random>

using namespace llvm;
using namespace superopt;

namespace {

/// All versions that the rules find for a formula, as text. Checks them.
std::vector<std::string> versions(StringRef Formula) {
  Dag D;
  const std::optional<NodeId> Root = parse(D, Formula, 128);
  if (!Root) {
    ADD_FAILURE() << "cannot read " << Formula.str();
    return {};
  }
  EGraph G;
  DenseMap<NodeId, ClassId> Classes;
  for (NodeId Id : D.reachable(*Root))
    Classes[Id] =
        G.add(mapOperands(D[Id], [&](NodeId O) { return Classes.lookup(O); }));
  G.rebuild();
  Dag New;
  SmallVector<Rewrite> Rewrites;
  findLimitRewrites(G, New, Rewrites);
  std::vector<std::string> Result;
  for (const Rewrite &R : Rewrites) {
    EXPECT_EQ(Verdict::Equal, checkEquivalent(New, R.From, R.To))
        << Formula.str();
    if (R.Class != Classes.lookup(*Root))
      continue;
    // Inputs of the rewrites are classes, which are nodes here.
    Dag Named;
    DenseMap<NodeId, NodeId> Copy;
    for (NodeId Id : New.reachable(R.To)) {
      const Node &N = New[Id];
      Copy[Id] =
          N.Opcode == Op::Input
              ? Named.input(G.nodes(N.Lhs).front().Lhs, N.Width)
              : Named.withOperands(N, [&](NodeId O) { return Copy.lookup(O); });
    }
    std::string Text;
    raw_string_ostream OS(Text);
    print(OS, Named, Copy.lookup(R.To));
    Result.push_back(Text);
  }
  return Result;
}

std::string splat(unsigned Bytes, uint64_t Number) {
  return ("splat" + Twine(Bytes * 8) + "(0x" +
          utohexstr(Number, /*LowerCase=*/true, Bytes * 2) + ")")
      .str();
}
/// All ways to say that a is at least \p Limit, or less than that.
std::vector<std::string> comparisons(unsigned Bytes, uint64_t Limit,
                                     bool IsAtLeast) {
  const std::string Bits = utostr(Bytes * 8);
  const uint64_t Sign = uint64_t(1) << (Bytes * 8 - 1);
  const std::string A = "a ^ " + splat(Bytes, Sign);
  std::vector<std::string> Result;
  if (IsAtLeast) {
    Result.push_back("gt" + Bits + "(" + A + ", " +
                     splat(Bytes, (Limit - 1) ^ Sign) + ")");
    if (Bytes <= 4)
      Result.push_back("eq" + Bits + "(a, umax" + Bits + "(a, " +
                       splat(Bytes, Limit) + "))");
    if (Bytes <= 2)
      Result.push_back("eq" + Bits + "(usubsat" + Bits + "(" +
                       splat(Bytes, Limit) + ", a), 0)");
  } else {
    Result.push_back("gt" + Bits + "(" + splat(Bytes, Limit ^ Sign) + ", " + A +
                     ")");
    if (Bytes <= 4)
      Result.push_back("eq" + Bits + "(a, umin" + Bits + "(a, " +
                       splat(Bytes, Limit - 1) + "))");
    if (Bytes <= 2)
      Result.push_back("eq" + Bits + "(usubsat" + Bits + "(a, " +
                       splat(Bytes, Limit - 1) + "), 0)");
  }
  const size_t Number = Result.size();
  for (size_t I = 0; I != Number; ++I) { // the opposite, negated
    if (IsAtLeast)
      break;
    Result.push_back("(" + comparisons(Bytes, Limit, true)[I] + ") ^ ones");
  }
  return Result;
}

TEST(LimitsTest, EveryLimitOfBytes) {
  for (unsigned Limit = 1; Limit != 256; ++Limit)
    for (bool IsAtLeast : {true, false})
      for (const std::string &Comparison : comparisons(1, Limit, IsAtLeast)) {
        versions(Comparison);
        // Only the signs matter.
        EXPECT_FALSE(versions("blend8(b, c, " + Comparison + ")").empty())
            << Comparison;
        if (IsAtLeast || Limit <= 128) {
          EXPECT_FALSE(versions("movemask8(" + Comparison + ")").empty())
              << Comparison;
        }
      }
}

TEST(LimitsTest, LimitsOfLargeElements) {
  std::mt19937_64 Random(1);
  for (unsigned Bytes : {2, 4, 8})
    for (unsigned Test = 0; Test != 60; ++Test) {
      const uint64_t Mask = ~uint64_t(0) >> (64 - Bytes * 8);
      const unsigned Bit = Random() % (Bytes * 8);
      // Powers of two, numbers next to them, and any others.
      uint64_t Limit = Test % 3 == 0   ? uint64_t(1) << Bit
                       : Test % 3 == 1 ? -(uint64_t(1) << Bit)
                                       : Random() >> Random() % 64;
      Limit = (Limit + Test % 2) & Mask;
      if (Limit == 0)
        continue;
      for (bool IsAtLeast : {true, false})
        for (const std::string &Comparison :
             comparisons(Bytes, Limit, IsAtLeast)) {
          versions(Comparison);
          if (Bytes >= 4) {
            versions("movemask" + utostr(Bytes * 8) + "(" + Comparison + ")");
            versions("blend" + utostr(Bytes * 8) + "(b, c, " + Comparison +
                     ")");
          }
        }
    }
}

TEST(LimitsTest, FindsCheapVersions) {
  auto Finds = [](StringRef Formula, StringRef Version) {
    const std::vector<std::string> All = versions(Formula);
    EXPECT_TRUE(is_contained(All, Version))
        << Formula.str() << " gives " << join(All, "; ");
  };
  Finds("eq32(a, umin32(a, splat32(0x00003fff)))", "eq32(lshr32(a, 14), 0)");
  Finds("eq32(a, umax32(a, splat32(0xfffff800)))", "eq32(ashr32(a, 11), ones)");
  Finds("movemask8(eq8(a, umax8(a, splat8(0x0a))))",
        "movemask8(uaddsat8(a, splat8(0x76)))");
  Finds("movemask8(eq8(a, umax8(a, splat8(0x80))))", "movemask8(a)");
  // Not only for the same limit everywhere.
  Finds("movemask8(eq8(a, umax8(a, splat16(0x0a20))))",
        "movemask8(uaddsat8(a, splat16(0x7660)))");
  Finds("blend64(b, c, gt64(a ^ splat64(0x8000000000000000), "
        "splat64(0x8000000000000009)))",
        "blend64(c, b, shlv64(splat64(0xffc0000000000000), a))");
  // Not zero, as a number.
  const std::string One = "splat32(0x00000001)",
                    Minimum = "umin32(a, " + One + ")";
  Finds("~eq32(a, 0) & " + One, Minimum);
  Finds("(eq32(a, 0) ^ ones) & " + One, Minimum);
  Finds("lshr32(eq32(a, 0) ^ ones, 31)", Minimum);
  Finds("sub32(b, eq32(a, 0) ^ ones)", "add32(b, " + Minimum + ")");
  Finds("add32(b, eq32(a, 0) ^ ones)", "sub32(b, " + Minimum + ")");
}

TEST(LimitsTest, LeavesOtherCodeAlone) {
  for (const char *Formula :
       {// Always true.
        "eq8(a, umin8(a, ones))", "eq8(a, umax8(a, 0))",
        // Signed, or between two variables.
        "gt8(a, splat8(0x10))", "eq8(a, umin8(a, b))",
        "eq8(b, umin8(a, splat8(0x10)))",
        // The result is not 0 or 1.
        "~eq8(a, 0) & splat8(0x02)", "lshr16(eq16(a, 0) ^ ones, 14)",
        // The elements have different sizes.
        "movemask8(eq16(a, umax16(a, splat16(0x0100))))",
        "sub8(b, eq16(a, 0) ^ ones)",
        // Only some of the limits have the sign.
        "movemask8(eq8(a, umax8(a, splat16(0x9010))))"})
    EXPECT_TRUE(versions(Formula).empty()) << Formula;
}

} // namespace
