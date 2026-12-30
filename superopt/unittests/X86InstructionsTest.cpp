// Reads every instruction that we model as importBlock does for real code, runs
// it on random numbers, and compares the results. That covers what the
// operations do as well as the order of operands and the use of masks.

#include "HostCode.h"
#include "X86InstrInfo.h"
#include "X86Masks.h"
#include "X86Subtarget.h"
#include "superopt/X86Block.h"
#include "superopt/X86Evex.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineModuleInfo.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/Target/TargetOptions.h"
#include <random>

using namespace llvm;
using namespace superopt;

namespace {

#if defined(__x86_64__) && defined(__GNUC__)

using Register512 = std::array<uint64_t, 8>;
constexpr unsigned MaxOperands = 4;
struct State {
  Register512 Vectors[MaxOperands];
  uint64_t Masks[2];
  Register512 Result;
  uint64_t ResultMask;
};
using Function = void (*)(State *);

struct InstructionsTest : testing::Test {
  LLVMContext Context;
  std::unique_ptr<TargetMachine> TM;
  std::unique_ptr<Module> M;
  std::unique_ptr<MachineModuleInfo> MMI;
  MachineFunction *MF = nullptr;
  MachineBasicBlock *MBB = nullptr;
  const X86InstrInfo *TII = nullptr;
  Assembler Asm;
  std::mt19937_64 Random{1};

  void SetUp() override {
    LLVMInitializeX86Target();
    const Triple TT("x86_64-unknown-linux-gnu");
    std::string Error;
    const Target *T = TargetRegistry::lookupTarget(TT, Error);
    TM.reset(T->createTargetMachine(TT, "x86-64-v4", "+avx512vbmi",
                                    TargetOptions(), std::nullopt));
    M = std::make_unique<Module>("test", Context);
    M->setDataLayout(TM->createDataLayout());
    auto *F = llvm::Function::Create(
        FunctionType::get(Type::getVoidTy(Context), false),
        GlobalValue::ExternalLinkage, "f", *M);
    MMI = std::make_unique<MachineModuleInfo>(TM.get());
    MF = &MMI->getOrCreateMachineFunction(*F);
    MBB = MF->CreateMachineBasicBlock();
    MF->push_back(MBB);
    TII = MF->getSubtarget<X86Subtarget>().getInstrInfo();
  }

  /// An instruction with its operands in registers, as the model sees it and
  /// as code that loads and stores them.
  struct Test {
    unsigned Opcode;
    int64_t Imm;
    Dag D;
    NodeId Result;
    unsigned Width;
    unsigned MaskBytes = 0;         // if the result is in a mask register
    DenseMap<uint32_t, int> Inputs; // operand by key, or -1 - number of a mask
    DenseMap<uint32_t, unsigned> MaskSizes; // by key: bytes of an element
    size_t Offset;
  };
  std::vector<Test> Tests;
  SmallVector<char, 0> Code;

  static bool isVector(int RC) {
    return is_contained({X86::VR128RegClassID, X86::VR128XRegClassID,
                         X86::VR256RegClassID, X86::VR256XRegClassID,
                         X86::VR512RegClassID},
                        RC);
  }
  static MCRegister vector(int RC, unsigned Number) {
    const MCRegister First =
        RC == X86::VR128RegClassID || RC == X86::VR128XRegClassID   ? X86::XMM0
        : RC == X86::VR256RegClassID || RC == X86::VR256XRegClassID ? X86::YMM0
                                                                    : X86::ZMM0;
    return MCRegister(First.id() + Number);
  }

  /// How an operand in a general purpose register is in R8.
  struct ScalarClass {
    const TargetRegisterClass *Class;
    MCRegister Physical;
  };
  static const ScalarClass *findScalar(const TargetRegisterClass *RC) {
    static const ScalarClass Classes[] = {{&X86::GR32RegClass, X86::R8D},
                                          {&X86::GR64RegClass, X86::R8}};
    const auto *It = find_if(Classes, [&](const ScalarClass &C) {
      return RC->hasSubClassEq(C.Class);
    });
    return It == std::end(Classes) ? nullptr : It;
  }

  /// Adds tests for \p Opcode if the model covers it.
  bool add(unsigned Opcode, int64_t Imm) {
    const MCInstrDesc &Desc = TII->get(Opcode);
    MachineRegisterInfo &MRI = MF->getRegInfo();
    MBB->clear();
    MRI.clearVirtRegs();
    auto MI = BuildMI(*MBB, MBB->end(), DebugLoc(), Desc);
    MCInst Inst;
    Inst.setOpcode(Opcode);
    Test T{Opcode, Imm, {}, 0, 0};
    unsigned NumVectors = 0, NumMasks = 0;
    SmallVector<unsigned, 1> HasScalar; // operands in R8
    std::optional<Register> Dst;
    for (const auto &[I, Info] : enumerate(Desc.operands())) {
      if (Info.OperandType == MCOI::OPERAND_IMMEDIATE ||
          Info.OperandType == MCOI::OPERAND_UNKNOWN) {
        MI.addImm(Imm);
        Inst.addOperand(MCOperand::createImm(Imm));
        continue;
      }
      if (Info.OperandType != MCOI::OPERAND_REGISTER)
        return false;
      const TargetRegisterClass *RC = TII->getRegClass(Desc, I);
      if (const ScalarClass *Scalar = findScalar(RC); Scalar && I != 0) {
        if (NumVectors == MaxOperands)
          return false;
        const Register Reg = MRI.createVirtualRegister(Scalar->Class);
        MI.addUse(Reg);
        T.Inputs[Reg.id()] = NumVectors;
        HasScalar.push_back(NumVectors++);
        Inst.addOperand(MCOperand::createReg(Scalar->Physical));
        continue;
      }
      const Register Reg = MRI.createVirtualRegister(RC);
      const bool IsVector = isVector(Info.RegClass);
      if (!IsVector && !maskBits(Reg, MRI))
        return false;
      if (I == 0) {
        MI.addDef(Reg);
        Dst = Reg;
        // Another register than the operands, unless it has to be one of them.
        unsigned Number = MaxOperands;
        for (unsigned Use = 1; Use != Desc.getNumOperands(); ++Use)
          if (Desc.getOperandConstraint(Use, MCOI::TIED_TO) == 0)
            Number = 0; // which is always the first vector
        Inst.addOperand(MCOperand::createReg(
            IsVector ? vector(Info.RegClass, Number) : MCRegister(X86::K3)));
        continue;
      }
      MI.addUse(Reg);
      if (IsVector) {
        if (NumVectors == MaxOperands)
          return false;
        T.Inputs[Reg.id()] = NumVectors;
        Inst.addOperand(
            MCOperand::createReg(vector(Info.RegClass, NumVectors++)));
      } else {
        if (NumMasks == 2)
          return false;
        T.Inputs[Reg.id()] = -1 - int(NumMasks);
        Inst.addOperand(MCOperand::createReg(MCRegister(X86::K1 + NumMasks++)));
      }
    }
    if (!Dst)
      return false;
    const EvexForms Forms(*MF);
    const X86Block Block = importBlock(*MBB, T.D);
    if (auto It = Block.Values.find(*Dst); It != Block.Values.end()) {
      T.Result = It->second;
    } else if (auto It = Block.Masks.find(*Dst); It != Block.Masks.end()) {
      T.Result = It->second.Value;
      T.MaskBytes = It->second.ElementBytes;
    } else {
      return false;
    }
    T.Width = T.D[T.Result].Width;
    for (const auto &[Reg, Value] : Block.Masks)
      if (Reg != *Dst)
        T.MaskSizes[Reg.id()] = Value.ElementBytes;

    T.Offset = Code.size();
    const bool IsEvex = usesAvx512(Opcode);
    auto Memory = [&](MCInstBuilder Builder, unsigned Offset) -> MCInst {
      return Builder.addReg(X86::RDI).addImm(1).addReg(0).addImm(Offset).addReg(
          0);
    };
    for (unsigned I = 0; I != NumVectors; ++I) {
      const unsigned Offset = offsetof(State, Vectors) + I * 64;
      if (IsEvex)
        Asm.encode(
            Memory(MCInstBuilder(X86::VMOVDQU64Zrm).addReg(X86::ZMM0 + I),
                   Offset),
            Code);
      else
        Asm.encode(Memory(MCInstBuilder(X86::VMOVDQUYrm).addReg(X86::YMM0 + I),
                          Offset),
                   Code);
    }
    for (unsigned I : HasScalar)
      Asm.encode(Memory(MCInstBuilder(X86::MOV64rm).addReg(X86::R8),
                        offsetof(State, Vectors) + I * 64),
                 Code);
    for (unsigned I = 0; I != NumMasks; ++I)
      Asm.encode(Memory(MCInstBuilder(X86::KMOVQkm).addReg(X86::K1 + I),
                        offsetof(State, Masks) + I * 8),
                 Code);
    Asm.encode(Inst, Code);
    auto Store = [&](unsigned Opcode, unsigned Offset, MCRegister From) {
      Asm.encode(MCInstBuilder(Opcode)
                     .addReg(X86::RDI)
                     .addImm(1)
                     .addReg(0)
                     .addImm(Offset)
                     .addReg(0)
                     .addReg(From),
                 Code);
    };
    const MCRegister Out = Inst.getOperand(0).getReg();
    if (T.MaskBytes)
      Store(X86::KMOVQmk, offsetof(State, ResultMask), Out);
    else if (IsEvex)
      Store(X86::VMOVDQU64Zmr, offsetof(State, Result),
            X86::ZMM0 + numberOf(Out));
    else
      Store(X86::VMOVDQUYmr, offsetof(State, Result),
            X86::YMM0 + numberOf(Out));
    Asm.encode(MCInstBuilder(X86::VZEROUPPER), Code);
    Asm.encode(MCInstBuilder(X86::RET64), Code);
    Tests.push_back(std::move(T));
    return true;
  }

  static unsigned numberOf(MCRegister Reg) {
    return Reg.id() >= X86::ZMM0   ? Reg.id() - X86::ZMM0
           : Reg.id() >= X86::YMM0 ? Reg.id() - X86::YMM0
                                   : Reg.id() - X86::XMM0;
  }

  bool usesAvx512(unsigned Opcode) const {
    const MCInstrDesc &Desc = TII->get(Opcode);
    return (Desc.TSFlags & X86II::EncodingMask) == X86II::EVEX ||
           TII->getName(Opcode).starts_with("K");
  }

  /// Adds everything that we model and \p Filter wants.
  unsigned addAll(function_ref<bool(unsigned)> Filter) {
    unsigned Number = 0;
    for (unsigned Opcode = 0; Opcode != X86::INSTRUCTION_LIST_END; ++Opcode) {
      const MCInstrDesc &Desc = TII->get(Opcode);
      if (Desc.isPseudo() || Desc.getNumDefs() != 1 || Desc.mayLoad() ||
          Desc.mayStore() || Desc.isBranch() || Desc.isCall() ||
          TII->getName(Opcode).ends_with("_REV") || !Filter(Opcode))
        continue;
      const bool HasImm = any_of(Desc.operands(), [](const MCOperandInfo &O) {
        return O.OperandType == MCOI::OPERAND_IMMEDIATE ||
               O.OperandType == MCOI::OPERAND_UNKNOWN;
      });
      bool IsKnown = false;
      for (int64_t Imm = 0; Imm != (HasImm ? 256 : 1); ++Imm)
        IsKnown |= add(Opcode, Imm);
      Number += IsKnown;
    }
    return Number;
  }

  void fill(State &S) {
    static constexpr uint8_t Special[] = {0, 1, 0x7f, 0x80, 0xff};
    const unsigned Kind = Random() % 4;
    for (Register512 &V : S.Vectors)
      for (uint64_t &Word : V) {
        Word = Random();
        if (Kind == 1) // small numbers, as distances or positions
          Word &= 0x3f3f3f3f3f3f3f3f;
        if (Kind == 2)
          for (unsigned Byte = 0; Byte != 8; ++Byte)
            Word = Word << 8 | Special[Random() % std::size(Special)];
      }
    if (Kind == 3) // equal elements
      for (unsigned Word = 0; Word != 8; ++Word)
        if (Random() % 2)
          S.Vectors[1][Word] = S.Vectors[0][Word];
    for (uint64_t &Mask : S.Masks)
      Mask = Random();
  }

  void check(unsigned NumSamples) {
    HostMemory Memory;
    ASSERT_NO_FATAL_FAILURE(Memory.fill(Code));
    unsigned LastWrong = 0; // report each instruction once, but all of them
    for (const Test &T : Tests) {
      if (T.Opcode == LastWrong)
        continue;
      const Function Host = Memory.at<Function>(T.Offset);
      for (unsigned Sample = 0; Sample != NumSamples; ++Sample) {
        State S;
        fill(S);
        Host(&S);
        const auto Actual = evaluate(
            T.D, T.Result, 8, [&](uint32_t Key, unsigned Word) -> uint64_t {
              const int Operand = T.Inputs.lookup(Key);
              if (Operand >= 0)
                return S.Vectors[Operand][Word];
              uint64_t Result = 0;
              const unsigned Bytes = T.MaskSizes.lookup(Key);
              for (unsigned Byte = 0; Byte != 8; ++Byte)
                if (S.Masks[-1 - Operand] >> ((Word * 8 + Byte) / Bytes) & 1)
                  Result |= uint64_t(0xff) << Byte * 8;
              return Result;
            });
        if (T.MaskBytes) {
          uint64_t Mask = 0;
          for (unsigned I = 0; I != T.Width / 8 / T.MaskBytes; ++I) {
            const unsigned Byte = I * T.MaskBytes;
            Mask |= uint64_t(Actual[Byte / 8] >> Byte % 8 * 8 & 1) << I;
          }
          const unsigned Bits = T.Width / 8 / T.MaskBytes;
          const uint64_t Expected =
              S.ResultMask & maskTrailingOnes<uint64_t>(Bits);
          if (Mask != Expected) {
            ADD_FAILURE() << TII->getName(T.Opcode).str() << ' ' << T.Imm
                          << ": CPU " << std::hex << Expected << ", model "
                          << Mask;
            LastWrong = T.Opcode;
            break;
          }
          continue;
        }
        unsigned Word = 0;
        while (Word != T.Width / 64 && S.Result[Word] == Actual[Word])
          ++Word;
        if (Word != T.Width / 64) {
          ADD_FAILURE() << TII->getName(T.Opcode).str() << ' ' << T.Imm
                        << ": word " << Word << ": CPU " << std::hex
                        << S.Result[Word] << ", model " << Actual[Word];
          LastWrong = T.Opcode;
          break;
        }
      }
    }
  }
};

TEST_F(InstructionsTest, Avx2MatchesTheHost) {
  if (!__builtin_cpu_supports("avx2"))
    GTEST_SKIP() << "host has no AVX2";
  const unsigned Number = addAll([&](unsigned Opcode) {
    return (TII->get(Opcode).TSFlags & X86II::EncodingMask) == X86II::VEX &&
           !usesAvx512(Opcode);
  });
  EXPECT_GT(Number, 200u);
  check(4);
}

TEST_F(InstructionsTest, Avx512MatchesTheHost) {
  const unsigned Number =
      addAll([&](unsigned Opcode) { return usesAvx512(Opcode); });
  EXPECT_GT(Number, 1000u);
  if (!__builtin_cpu_supports("avx512f") ||
      !__builtin_cpu_supports("avx512bw") ||
      !__builtin_cpu_supports("avx512dq") ||
      !__builtin_cpu_supports("avx512vl") ||
      !__builtin_cpu_supports("avx512vbmi"))
    GTEST_SKIP() << "host has no AVX-512, so " << Number
                 << " instructions were NOT compared";
  check(4);
}

#endif

} // namespace
