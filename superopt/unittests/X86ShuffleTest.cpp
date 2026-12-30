// Assembles every shuffle and shift instruction that we model with every
// immediate, runs it and compares it with our semantics.

#include "HostCode.h"
#include "MCTargetDesc/X86MCTargetDesc.h"
#include "X86Shuffles.h"
#include "gtest/gtest.h"
#include <optional>
#include <random>

using namespace llvm;
using namespace superopt;

namespace {

template <typename Function> void forEachInstruction(Function Visit) {
  for (const ShuffleForm &Form : shuffleForms())
    for (unsigned Imm = 0; Imm != std::max<unsigned>(Form.NumImms, 1); ++Imm)
      Visit(Form, Imm);
}

TEST(X86ShuffleTest, ChoicesComputeTheirShuffle) {
  unsigned NumChoices = 0;
  forEachInstruction([&](const ShuffleForm &Form, unsigned Imm) {
    Dag D;
    // Operands may be wider than the result.
    NodeId A = D.input(0, 512), B = D.input(1, 512);
    for (NodeId Second : {A, B}) {
      NodeId Root = D.shuffle(Form.Width, Form.mask(Imm), A, Second);
      const Node N = D[Root];
      if (N.Opcode != Op::Shuffle)
        continue; // an operand or zero
      bool FoundItself = false;
      for (const ShuffleChoice &C : shuffleChoices(N)) {
        const ShuffleForm &Other = shuffleForms()[C.Form];
        FoundItself |= Other.Opcode == Form.Opcode;
        ASSERT_EQ(Form.Width, Other.Width);
        ASSERT_EQ(Root, D.shuffle(Other.Width, Other.mask(C.Imm),
                                  C.UsesRhs[0] ? N.Rhs : N.Lhs,
                                  C.UsesRhs[1] ? N.Rhs : N.Lhs));
        ++NumChoices;
      }
      EXPECT_TRUE(FoundItself);
    }
  });
  EXPECT_GT(NumChoices, 1000u);
}

#if defined(__x86_64__) && defined(__GNUC__)

/// Applies instructions to memory operands.
class FunctionAssembler : public Assembler {
public:
  /// void function(const void *A, const void *B, void *Result). A third source
  /// follows B in memory.
  void function(unsigned Opcode, unsigned NumSources,
                std::optional<unsigned> Imm,
                SmallVectorImpl<char> &Code) const {
    auto Load = [&](MCRegister Dst, MCRegister Base, unsigned Offset) {
      encode(MCInstBuilder(X86::VMOVDQUYrm)
                 .addReg(Dst)
                 .addReg(Base)
                 .addImm(1)
                 .addReg(0)
                 .addImm(Offset)
                 .addReg(0),
             Code);
    };
    Load(X86::YMM0, X86::RDI, 0);
    Load(X86::YMM1, X86::RSI, 0);
    if (NumSources == 3)
      Load(X86::YMM2, X86::RSI, 32);
    // The SSE instructions overwrite their first operand, so all do.
    const MCInstrDesc &Desc = instructions().get(Opcode);
    auto Register = [&](unsigned Operand, unsigned Number) {
      bool Is256 = Desc.operands()[Operand].RegClass == X86::VR256RegClassID;
      return MCRegister((Is256 ? X86::YMM0 : X86::XMM0) + Number);
    };
    MCInstBuilder Inst(Opcode);
    Inst.addReg(Register(0, 0)).addReg(Register(1, 0));
    for (unsigned Source = 1; Source != NumSources; ++Source)
      Inst.addReg(Register(Source + 1, Source));
    if (Imm)
      Inst.addImm(*Imm);
    encode(Inst, Code);
    encode(MCInstBuilder(X86::VMOVDQUYmr)
               .addReg(X86::RDX)
               .addImm(1)
               .addReg(0)
               .addImm(0)
               .addReg(0)
               .addReg(X86::YMM0),
           Code);
    encode(MCInstBuilder(X86::VZEROUPPER), Code);
    encode(MCInstBuilder(X86::RET64), Code);
  }
};

using Function = void (*)(const uint64_t *, const uint64_t *, uint64_t *);

/// Assembled functions, in the order in which they were added.
class HostCode {
public:
  void add(unsigned Opcode, unsigned NumSources, std::optional<unsigned> Imm) {
    Offsets.push_back(Code.size());
    Asm.function(Opcode, NumSources, Imm, Code);
  }
  void finish() { Memory.fill(Code); }
  Function next() { return Memory.at<Function>(Offsets[Next++]); }

private:
  const FunctionAssembler Asm;
  SmallVector<char> Code;
  std::vector<size_t> Offsets;
  size_t Next = 0;
  HostMemory Memory;
};

TEST(X86ShuffleTest, SemanticsMatchTheHost) {
  if (!__builtin_cpu_supports("avx2"))
    GTEST_SKIP() << "host has no AVX2";
  // X86InstructionsTest has the others.
  auto ForEach = [](auto Visit) {
    forEachInstruction([&](const ShuffleForm &Form, unsigned Imm) {
      if (Form.Needs != Isa::AVX512)
        Visit(Form, Imm);
    });
  };
  HostCode Code;
  ForEach([&](const ShuffleForm &Form, unsigned Imm) {
    Code.add(Form.Opcode, Form.NumSources,
             Form.NumImms ? std::optional(Imm * Form.ImmScale) : std::nullopt);
  });
  ASSERT_NO_FATAL_FAILURE(Code.finish());

  std::mt19937_64 Random(1);
  ForEach([&](const ShuffleForm &Form, unsigned Imm) {
    const Function Host = Code.next();
    Dag D;
    NodeId Root =
        D.shuffle(Form.Width, Form.mask(Imm), D.input(0, 256), D.input(1, 256));
    for (unsigned Test = 0; Test != 4; ++Test) {
      uint64_t In[2][4], Expected[4];
      for (auto &Register : In)
        for (uint64_t &Word : Register)
          Word = Random();
      Host(In[0], In[1], Expected);
      auto Actual = evaluate(
          D, Root, 4, [&](uint32_t Key, unsigned I) { return In[Key][I]; });
      ASSERT_TRUE(
          std::equal(Expected, Expected + Form.Width / 64, Actual.begin()))
          << "opcode " << Form.Opcode << ", immediate " << Imm;
    }
  });
}

TEST(X86ShuffleTest, ShiftsMatchTheHost) {
  if (!__builtin_cpu_supports("avx2"))
    GTEST_SKIP() << "host has no AVX2";
  // All immediates, also those that are larger than an element.
  auto ForEachShift = [](auto Visit) {
    for (const ElementForm &Form : elementForms())
      if (isShift(Form.Opcode) && Form.Opcode != Op::RotateLeft)
        for (auto [Opcode, Width] :
             {std::pair(Form.SSE2, 128u), {Form.AVX, 128u}, {Form.AVX2, 256u}})
          for (unsigned Amount = 0; Amount != 256; ++Amount)
            Visit(Form, Opcode, Width, Amount);
  };
  HostCode Code;
  ForEachShift([&](const ElementForm &, unsigned Opcode, unsigned,
                   unsigned Amount) { Code.add(Opcode, 1, Amount); });
  ASSERT_NO_FATAL_FAILURE(Code.finish());

  std::mt19937_64 Random(1);
  ForEachShift([&](const ElementForm &Form, unsigned Opcode, unsigned Width,
                   unsigned Amount) {
    const Function Host = Code.next();
    Dag D;
    const NodeId Root =
        D.shift(Form.Opcode, Form.ElementBytes, Amount, D.input(0, Width));
    for (unsigned Test = 0; Test != 4; ++Test) {
      uint64_t In[4], Expected[4];
      for (uint64_t &Word : In)
        Word = Random();
      Host(In, In, Expected);
      auto Actual =
          evaluate(D, Root, 4, [&](uint32_t, unsigned I) { return In[I]; });
      ASSERT_TRUE(std::equal(Expected, Expected + Width / 64, Actual.begin()))
          << "opcode " << Opcode << ", amount " << Amount;
    }
  });
}

TEST(X86ShuffleTest, ElementwiseOperationsMatchTheHost) {
  if (!__builtin_cpu_supports("avx2"))
    GTEST_SKIP() << "host has no AVX2";
  auto ForEachAddition = [](auto Visit) {
    for (const ElementForm &Form : elementForms())
      if (!isShift(Form.Opcode))
        for (auto [Opcode, Width] :
             {std::pair(Form.SSE2, 128u), {Form.AVX, 128u}, {Form.AVX2, 256u}})
          if (Opcode) // some have no form without AVX2
            Visit(Form, Opcode, Width);
  };
  HostCode Code;
  ForEachAddition([&](const ElementForm &Form, unsigned Opcode, unsigned) {
    Code.add(Opcode, Form.Opcode == Op::Absolute ? 1 : 2, std::nullopt);
  });
  ASSERT_NO_FATAL_FAILURE(Code.finish());

  std::mt19937_64 Random(1);
  ForEachAddition([&](const ElementForm &Form, unsigned Opcode,
                      unsigned Width) {
    const Function Host = Code.next();
    Dag D;
    const NodeId Root = D.arithmetic(Form.Opcode, Form.ElementBytes,
                                     D.input(0, Width), D.input(1, Width));
    for (unsigned Test = 0; Test != 100; ++Test) {
      uint64_t In[2][4], Expected[4];
      for (auto &Register : In)
        for (uint64_t &Word : Register)
          Word = Random();
      // Otherwise hardly any elements would be equal.
      for (unsigned Byte = 0; Byte != 32; ++Byte)
        if (Test % 2 && Random() % 8) {
          const uint64_t Mask = uint64_t(0xff) << Byte % 8 * 8;
          uint64_t &Word = In[1][Byte / 8];
          Word = (Word & ~Mask) | (In[0][Byte / 8] & Mask);
        }
      // The same goes for shifts by less than the size of an element.
      if (isVariableShift(Form.Opcode) && Test % 4)
        for (uint64_t &Word : In[1])
          Word &= Form.ElementBytes == 4 ? 0x0000003f0000003f : 0x7f;
      Host(In[0], In[1], Expected);
      auto Actual = evaluate(
          D, Root, 4, [&](uint32_t Key, unsigned I) { return In[Key][I]; });
      ASSERT_TRUE(std::equal(Expected, Expected + Width / 64, Actual.begin()))
          << "opcode " << Opcode;
    }
  });
}

TEST(X86ShuffleTest, VariableShufflesMatchTheHost) {
  if (!__builtin_cpu_supports("avx2"))
    GTEST_SKIP() << "host has no AVX2";
  const std::pair<unsigned, unsigned> Forms[] = {
      {X86::PSHUFBrr, 128}, {X86::VPSHUFBrr, 128}, {X86::VPSHUFBYrr, 256}};
  HostCode Code;
  for (auto [Opcode, Width] : Forms)
    Code.add(Opcode, 2, std::nullopt);
  ASSERT_NO_FATAL_FAILURE(Code.finish());

  std::mt19937_64 Random(1);
  for (auto [Opcode, Width] : Forms) {
    const Function Host = Code.next();
    // Random positions include those with bits that have to be ignored.
    for (unsigned Test = 0; Test != 1000; ++Test) {
      uint64_t In[2][4], Expected[4];
      for (auto &Register : In)
        for (uint64_t &Word : Register)
          Word = Random();
      Host(In[0], In[1], Expected);
      ByteValue Positions = {};
      for (unsigned Byte = 0; Byte != Width / 8; ++Byte)
        Positions[Byte] = In[1][Byte / 8] >> Byte % 8 * 8 & 0xff;
      Dag D;
      const NodeId Root =
          D.shuffleBytes(D.input(0, Width), D.constant(Width, Positions));
      auto Actual =
          evaluate(D, Root, 4, [&](uint32_t, unsigned I) { return In[0][I]; });
      ASSERT_TRUE(std::equal(Expected, Expected + Width / 64, Actual.begin()))
          << "opcode " << Opcode;
    }
  }
}

TEST(X86ShuffleTest, PermutesMatchTheHost) {
  if (!__builtin_cpu_supports("avx2"))
    GTEST_SKIP() << "host has no AVX2";
  const unsigned Opcodes[] = {X86::VPERMDYrr, X86::VPERMPSYrr};
  HostCode Code;
  for (unsigned Opcode : Opcodes)
    Code.add(Opcode, 2, std::nullopt);
  ASSERT_NO_FATAL_FAILURE(Code.finish());

  std::mt19937_64 Random(1);
  for (unsigned Opcode : Opcodes) {
    const Function Host = Code.next();
    Dag D;
    const NodeId Root = D.permuteElements(D.input(0, 256), D.input(1, 256));
    for (unsigned Test = 0; Test != 1000; ++Test) {
      uint64_t In[2][4], Expected[4];
      for (auto &Register : In)
        for (uint64_t &Word : Register)
          Word = Random();
      Host(In[1], In[0], Expected); // positions first
      auto Actual = evaluate(
          D, Root, 4, [&](uint32_t Key, unsigned I) { return In[Key][I]; });
      ASSERT_TRUE(std::equal(Expected, Expected + 4, Actual.begin()))
          << "opcode " << Opcode;
    }
  }
}

TEST(X86ShuffleTest, BlendsMatchTheHost) {
  if (!__builtin_cpu_supports("avx2"))
    GTEST_SKIP() << "host has no AVX2";
  const std::tuple<unsigned, unsigned, unsigned> Forms[] = {
      {X86::VPBLENDVBrrr, 128, 1}, {X86::VPBLENDVBYrrr, 256, 1},
      {X86::VBLENDVPSrrr, 128, 4}, {X86::VBLENDVPSYrrr, 256, 4},
      {X86::VBLENDVPDrrr, 128, 8}, {X86::VBLENDVPDYrrr, 256, 8}};
  HostCode Code;
  for (auto [Opcode, Width, Bytes] : Forms)
    Code.add(Opcode, 3, std::nullopt);
  ASSERT_NO_FATAL_FAILURE(Code.finish());

  std::mt19937_64 Random(1);
  for (auto [Opcode, Width, Bytes] : Forms) {
    const Function Host = Code.next();
    Dag D;
    const NodeId Root =
        D.blend(Bytes, D.input(0, Width), D.input(1, Width), D.input(2, Width));
    for (unsigned Test = 0; Test != 1000; ++Test) {
      uint64_t In[3][4], Expected[4];
      for (auto &Register : In)
        for (uint64_t &Word : Register)
          Word = Random();
      Host(In[0], In[1], Expected);
      auto Actual = evaluate(
          D, Root, 4, [&](uint32_t Key, unsigned I) { return In[Key][I]; });
      ASSERT_TRUE(std::equal(Expected, Expected + Width / 64, Actual.begin()))
          << "opcode " << Opcode;
    }
  }
}

TEST(X86ShuffleTest, ProductsAtTheLimitsMatchTheHost) {
  if (!__builtin_cpu_supports("avx2"))
    GTEST_SKIP() << "host has no AVX2";
  // Random numbers hardly ever have the largest products, which wrap around or
  // are limited to the range of the result.
  auto ForEachProduct = [](auto Visit) {
    for (const ElementForm &Form : elementForms())
      if (isMultiply(Form.Opcode) || isPack(Form.Opcode) ||
          isSignedSaturated(Form.Opcode) || Form.Opcode == Op::Absolute ||
          Form.Opcode == Op::SumOfDifferences)
        for (auto [Opcode, Width] :
             {std::pair(Form.SSE2, 128u), {Form.AVX, 128u}, {Form.AVX2, 256u}})
          Visit(Form, Opcode, Width);
  };
  HostCode Code;
  ForEachProduct([&](const ElementForm &Form, unsigned Opcode, unsigned) {
    Code.add(Opcode, Form.Opcode == Op::Absolute ? 1 : 2, std::nullopt);
  });
  ASSERT_NO_FATAL_FAILURE(Code.finish());

  const uint8_t Bytes[] = {0, 1, 0x7f, 0x80, 0xff};
  std::mt19937_64 Random(1);
  ForEachProduct([&](const ElementForm &Form, unsigned Opcode, unsigned Width) {
    const Function Host = Code.next();
    Dag D;
    const NodeId Root = D.arithmetic(Form.Opcode, Form.ElementBytes,
                                     D.input(0, Width), D.input(1, Width));
    for (unsigned Test = 0; Test != 1000; ++Test) {
      uint64_t In[2][4], Expected[4];
      for (auto &Register : In)
        for (uint64_t &Word : Register)
          for (unsigned Byte = 0; Byte != 8; ++Byte)
            Word = Word << 8 | Bytes[Random() % std::size(Bytes)];
      Host(In[0], In[1], Expected);
      auto Actual = evaluate(
          D, Root, 4, [&](uint32_t Key, unsigned I) { return In[Key][I]; });
      ASSERT_TRUE(std::equal(Expected, Expected + Width / 64, Actual.begin()))
          << "opcode " << Opcode;
    }
  });
}

#endif

} // namespace
