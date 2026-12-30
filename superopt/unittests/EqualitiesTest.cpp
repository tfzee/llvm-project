#include "superopt/Equalities.h"
#include "superopt/EGraph.h"
#include "superopt/Optimize.h"
#include "superopt/Window.h"
#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"

using namespace llvm;
using namespace superopt;

namespace {

/// Adds \p Id to \p G. The inputs become classes.
ClassId addTo(EGraph &G, const Dag &D, NodeId Id) {
  return G.add(mapOperands(D[Id], [&](NodeId O) { return addTo(G, D, O); }));
}

struct EqualitiesTest : testing::Test {
  Dag D;
  const NodeId A = D.input(0, 128), B = D.input(1, 128), C = D.input(2, 128);
  Equalities Known;

  EqualitiesTest() {
    // (a ^ b) - 2 * (~a & b) = a - b
    const NodeId Borrow =
        D.shift(Op::ShiftLeft, 2, 1, D.binary(Op::AndN, A, B));
    Known.add(D, D.arithmetic(Op::Subtract, 2, D.binary(Op::Xor, A, B), Borrow),
              D.arithmetic(Op::Subtract, 2, A, B));
  }
  /// Whether \p From becomes equal to \p To.
  bool finds(NodeId From, NodeId To) {
    EGraph G;
    const ClassId Class = addTo(G, D, From);
    Known.apply(G, 1000);
    return G.find(Class) == G.find(addTo(G, D, To));
  }
};

TEST_F(EqualitiesTest, MatchesOtherInputsAndOrders) {
  // Other inputs, one of them computed, and commuted operands.
  const NodeId X = D.arithmetic(Op::Add, 2, C, A);
  const NodeId Borrow = D.shift(Op::ShiftLeft, 2, 1, D.binary(Op::AndN, X, A));
  EXPECT_TRUE(
      finds(D.arithmetic(Op::Subtract, 2, D.binary(Op::Xor, A, X), Borrow),
            D.arithmetic(Op::Subtract, 2, X, A)));
}

TEST_F(EqualitiesTest, NeedsTheSameOperationsAndInputs) {
  auto Difference = [&](unsigned Bytes, unsigned Amount, NodeId Other) {
    return D.arithmetic(
        Op::Subtract, Bytes, D.binary(Op::Xor, A, B),
        D.shift(Op::ShiftLeft, Bytes, Amount, D.binary(Op::AndN, A, Other)));
  };
  EXPECT_TRUE(finds(Difference(2, 1, B), D.arithmetic(Op::Subtract, 2, A, B)));
  EXPECT_FALSE(finds(Difference(4, 1, B), D.arithmetic(Op::Subtract, 4, A, B)));
  EXPECT_FALSE(finds(Difference(2, 2, B), D.arithmetic(Op::Subtract, 2, A, B)));
  EXPECT_FALSE(finds(Difference(2, 1, C), D.arithmetic(Op::Subtract, 2, A, B)));
}

TEST_F(EqualitiesTest, RemembersEachOnce) {
  // The same with other numbers for inputs and commuted operands.
  const NodeId Borrow = D.shift(Op::ShiftLeft, 2, 1, D.binary(Op::AndN, C, A));
  Known.add(D, D.arithmetic(Op::Subtract, 2, D.binary(Op::Xor, A, C), Borrow),
            D.arithmetic(Op::Subtract, 2, C, A));
  EXPECT_EQ(1u, Known.size());
  // Nothing to use for c where this matches.
  Known.add(D, D.binary(Op::Xor, A, A), D.binary(Op::Xor, C, C));
  EXPECT_EQ(1u, Known.size());
}

/// The text without the first line.
std::string textOf(const Equalities &E) {
  std::string Text;
  raw_string_ostream OS(Text);
  E.print(OS);
  return StringRef(Text).split('\n').second.str();
}
/// Reads these lines.
Error read(Equalities &E, StringRef Lines) {
  return E.read(("superopt equalities, version 1\n" + Lines).str());
}

TEST_F(EqualitiesTest, ReadsPacksAndExtracts) {
  const NodeId Packed = D.arithmetic(Op::PackSigned, 4, A, B);
  Known.add(D, D.extract(8, 1, D.arithmetic(Op::PackSigned, 2, Packed, Packed)),
            D.extract(8, 0, D.arithmetic(Op::PackSigned, 2, Packed, Packed)));
  Known.add(D, D.extract(2, 7, D.arithmetic(Op::PackUnsigned, 4, A, B)),
            D.extract(2, 3, D.arithmetic(Op::PackUnsigned, 4, B, B)));
  EXPECT_EQ(3u, Known.size());
  Equalities Other;
  ASSERT_FALSE(errorToBool(read(Other, textOf(Known))));
  EXPECT_EQ(textOf(Known), textOf(Other));
  // There is no such element.
  EXPECT_TRUE(
      errorToBool(read(Other, "128: extract16(a, 8) = extract16(a, 7)\n")));
}

TEST_F(EqualitiesTest, ReadsWhatItWrites) {
  // All kinds of operands.
  const NodeId Ones = D.constant(Op::Ones, 128);
  const NodeId Mask = D.moveMask(1, D.arithmetic(Op::CompareEqual, 1, A, A));
  Known.add(D, Mask, D.moveMask(1, Ones));
  ByteMask Swap = {};
  for (unsigned I = 0; I != 16; ++I)
    Swap[I] = I ^ 8;
  const NodeId Once = D.shuffle(128, Swap, A, A);
  Known.add(D, D.binary(Op::Or, D.shuffle(128, Swap, Once, Once), Once),
            D.binary(Op::Or, A, Once));
  EXPECT_EQ(3u, Known.size());
  Equalities Other;
  ASSERT_FALSE(errorToBool(read(Other, textOf(Known))));
  EXPECT_EQ(3u, Other.size());
  EXPECT_EQ(textOf(Known), textOf(Other));
  // Reading them again changes nothing.
  ASSERT_FALSE(errorToBool(read(Other, textOf(Known))));
  EXPECT_EQ(3u, Other.size());
}

TEST_F(EqualitiesTest, DoesNotTrustFiles) {
  Equalities Wrong;
  ASSERT_FALSE(errorToBool(read(Wrong, "128: add8(a, b) = a | b\n")));
  EGraph G;
  addTo(G, D, D.arithmetic(Op::Add, 1, A, B));
  EXPECT_EQ(0u, Wrong.apply(G, 1000));
  EXPECT_EQ("", textOf(Wrong)); // now that this is known
}

TEST_F(EqualitiesTest, ReportsLinesItCannotRead) {
  for (const char *Line :
       {"a + b", "128: a & b", "128: a = a & a", "128: a & b = a & c",
        "64: a & a = a", "128: b & b = b", "128: a & (b = b", ": = "}) {
    Equalities E;
    EXPECT_TRUE(errorToBool(read(E, Line))) << Line;
  }
  Equalities E;
  EXPECT_TRUE(errorToBool(E.read("something else\n")));
}

TEST_F(EqualitiesTest, DropsWorseVersions) {
  auto Pruned = [](StringRef Lines) {
    Equalities E;
    EXPECT_FALSE(errorToBool(read(E, Lines)));
    E.prune();
    return textOf(E);
  };
  const std::string From = "128: (a & b) ^ ((a | b) ^ (a & b)) = ";
  const std::string Worse = From + "(a & b) | (a | b)\n",
                    Better = From + "a | b\n";
  EXPECT_EQ(Better, Pruned(Worse + Better));
  // A better version that is wrong is none.
  EXPECT_EQ(Worse, Pruned(Worse + From + "a & b\n"));
  // Some CPUs do not have what the shorter one needs.
  const std::string Minimum = "128: eq32(a, 0) ^ ones = ";
  const std::string Both =
      Minimum + "gt32(umin32(a, splat32(0x00000001)), 0)\n";
  EXPECT_EQ(Both, Pruned(Both));
  // The second one is the first one with something in place of b.
  const std::string Small = "128: (a ^ b) ^ b = a\n";
  EXPECT_EQ(Small, Pruned(Small + "128: (a ^ add8(a, b)) ^ add8(a, b) = a\n"));
}

} // namespace
