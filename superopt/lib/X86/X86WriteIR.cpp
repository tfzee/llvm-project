#include "superopt/X86WriteIR.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/Module.h"

using namespace llvm;

namespace superopt {

namespace {

/// Values are vectors with any element size, or numbers up to 64 bits.
class Writer {
public:
  Writer(Module &M, BasicBlock *BB, const Dag &D) : M(M), B(BB), D(D) {}

  void setInput(uint32_t Key, Value *V) { Inputs[Key] = V; }

  /// Null if there is no good way to write it.
  Value *get(NodeId Id) {
    if (auto It = Values.find(Id); It != Values.end())
      return It->second;
    return Values[Id] = write(D[Id]);
  }

private:
  Type *vectorType(unsigned Width, unsigned Bytes) {
    return FixedVectorType::get(B.getIntNTy(8 * Bytes), Width / 8 / Bytes);
  }
  Value *as(Value *V, unsigned Bytes) {
    return B.CreateBitCast(
        V, vectorType(V->getType()->getPrimitiveSizeInBits(), Bytes));
  }
  Value *splat(unsigned Width, unsigned Bytes, uint64_t Number) {
    return ConstantInt::get(vectorType(Width, Bytes), Number, false, true);
  }
  Value *call(StringRef Name, ArrayRef<Value *> Args) {
    const Intrinsic::ID Id =
        Intrinsic::lookupIntrinsicID(("llvm.x86." + Name).str());
    if (!Id)
      return nullptr;
    Function *F = Intrinsic::getOrInsertDeclaration(&M, Id);
    SmallVector<Value *> Casted;
    for (auto [Arg, Param] : zip_equal(Args, F->args()))
      Casted.push_back(B.CreateBitCast(Arg, Param.getType()));
    return B.CreateCall(F, Casted);
  }
  /// The names of an intrinsic for 128, 256 and 512 bits.
  Value *call(unsigned Width, StringRef Small, StringRef Middle,
              StringRef Large, ArrayRef<Value *> Args) {
    return call(Width == 128 ? Small : Width == 256 ? Middle : Large, Args);
  }

  Value *write(const Node &N) {
    SmallVector<Value *, 3> Operands;
    for (NodeId Id : operands(N)) {
      Operands.push_back(get(Id));
      if (!Operands.back())
        return nullptr;
    }
    const unsigned Width = N.Width, E = N.ElementBytes;
    if (N.Opcode == Op::Input)
      return Inputs.lookup(N.Lhs);
    if (isConstant(N.Opcode)) {
      const ByteValue Value = constantValue(N);
      SmallVector<uint64_t, 8> Words;
      for (unsigned I = 0; I < Width / 8; I += 8) {
        uint64_t Word = 0;
        for (unsigned J = 0; J != 8; ++J)
          Word |= uint64_t(Value[I + J]) << 8 * J;
        Words.push_back(Word);
      }
      if (Width < 128)
        return B.getIntN(Width, Width == 64 ? Words[0] : uint32_t(Words[0]));
      return ConstantDataVector::get(B.getContext(), Words);
    }
    const bool IsVector = Operands[0]->getType()->isVectorTy();
    Value *L = Operands[0], *R = Operands[1];
    if (IsVector && E && N.Opcode != Op::SignExtend)
      L = as(L, E);
    if (R->getType()->isVectorTy() && E)
      R = as(R, E);
    const unsigned Number = E ? Width / 8 / E : 0, Bits = 8 * E;

    auto Mask = [&](Value *Bool) {
      return B.CreateSExt(Bool, vectorType(Width, E));
    };
    auto High = [&](bool IsSigned) {
      Type *Wide = vectorType(2 * Width, 2 * E);
      auto Extend = [&](Value *V) {
        return IsSigned ? B.CreateSExt(V, Wide) : B.CreateZExt(V, Wide);
      };
      return B.CreateTrunc(
          B.CreateLShr(B.CreateMul(Extend(L), Extend(R)), Bits),
          vectorType(Width, E));
    };
    auto Binary = [&](Intrinsic::ID Id) {
      return B.CreateBinaryIntrinsic(Id, L, R);
    };
    switch (N.Opcode) {
    case Op::Input:
    case Op::Zero:
    case Op::Ones:
    case Op::Const:
      break;
    case Op::And:
    case Op::Or:
    case Op::Xor:
    case Op::AndN:
      if (IsVector) {
        L = as(L, 8);
        R = as(R, 8);
      }
      return N.Opcode == Op::And   ? B.CreateAnd(L, R)
             : N.Opcode == Op::Or  ? B.CreateOr(L, R)
             : N.Opcode == Op::Xor ? B.CreateXor(L, R)
                                   : B.CreateAnd(B.CreateNot(L), R);
    case Op::InsertScalar:
      return B.CreateInsertElement(
          L, B.CreateZExtOrTrunc(Operands[1], B.getIntNTy(Bits)),
          uint64_t(N.Lane));
    case Op::InsertVector: {
      Node Shuffle = N;
      Shuffle.Mask = byteSources(N);
      return shuffle(Shuffle, Operands[0], Operands[1]);
    }
    case Op::ScalarToVector:
      return B.CreateInsertElement(Constant::getNullValue(vectorType(Width, E)),
                                   Operands[0], uint64_t(0));
    case Op::ExtractScalar:
      return B.CreateZExt(B.CreateExtractElement(L, uint64_t(N.Lane)),
                          B.getIntNTy(Width));
    case Op::ShiftLeft:
      return B.CreateShl(L, splat(Width, E, N.Amount));
    case Op::ShiftRight:
      return B.CreateLShr(L, splat(Width, E, N.Amount));
    case Op::ShiftRightSigned:
      return B.CreateAShr(L, splat(Width, E, N.Amount));
    case Op::RotateLeft:
      return B.CreateIntrinsic(Intrinsic::fshl, L->getType(),
                               {L, L, splat(Width, E, N.Amount)});
    case Op::SignExtend: {
      SmallVector<int> Lowest;
      append_range(Lowest, seq<int>(Number));
      return B.CreateSExt(
          B.CreateShuffleVector(as(Operands[0], N.Amount / 8), Lowest),
          vectorType(Width, E));
    }
    case Op::Add:
      return B.CreateAdd(L, R);
    case Op::Subtract:
      return B.CreateSub(L, R);
    case Op::CompareEqual:
      return Mask(B.CreateICmpEQ(L, R));
    case Op::CompareGreater:
      return Mask(B.CreateICmpSGT(L, R));
    case Op::CompareGreaterUnsigned:
      return Mask(B.CreateICmpUGT(L, R));
    case Op::MultiplyLow:
      return B.CreateMul(L, R);
    case Op::MultiplyHigh:
      return High(false);
    case Op::MultiplyHighSigned:
      return High(true);
    case Op::MultiplyAddWords:
      return call(Width, "sse2.pmadd.wd", "avx2.pmadd.wd",
                  "avx512.pmaddw.d.512", {L, R});
    case Op::MultiplyAddBytes:
      return call(Width, "ssse3.pmadd.ub.sw.128", "avx2.pmadd.ub.sw",
                  "avx512.pmaddubs.w.512", {L, R});
    case Op::MultiplyHalves: {
      Value *Low = splat(Width, 8, 0xffffffff);
      return B.CreateMul(B.CreateAnd(as(L, 8), Low),
                         B.CreateAnd(as(R, 8), Low));
    }
    case Op::MinUnsigned:
      return Binary(Intrinsic::umin);
    case Op::MaxUnsigned:
      return Binary(Intrinsic::umax);
    case Op::AddSaturated:
      return Binary(Intrinsic::uadd_sat);
    case Op::SubtractSaturated:
      return Binary(Intrinsic::usub_sat);
    case Op::MinSigned:
      return Binary(Intrinsic::smin);
    case Op::MaxSigned:
      return Binary(Intrinsic::smax);
    case Op::AddSaturatedSigned:
      return Binary(Intrinsic::sadd_sat);
    case Op::SubtractSaturatedSigned:
      return Binary(Intrinsic::ssub_sat);
    case Op::Average: {
      Type *Wide = vectorType(2 * Width, 2 * E);
      Value *Sum = B.CreateAdd(B.CreateZExt(L, Wide), B.CreateZExt(R, Wide));
      Sum = B.CreateAdd(Sum, splat(2 * Width, 2 * E, 1));
      return B.CreateTrunc(B.CreateLShr(Sum, 1), vectorType(Width, E));
    }
    case Op::Absolute:
      return B.CreateBinaryIntrinsic(Intrinsic::abs, L, B.getFalse());
    case Op::SumOfDifferences:
      return call(Width, "sse2.psad.bw", "avx2.psad.bw", "avx512.psad.bw.512",
                  Operands);
    case Op::ShiftLeftVariable:
    case Op::ShiftRightVariable: {
      const Twine Name =
          N.Opcode == Op::ShiftLeftVariable ? "psllv." : "psrlv.";
      const std::string Full =
          ((E == 2 || Width == 512 ? "avx512." : "avx2.") + Name +
           (E == 2   ? "w"
            : E == 4 ? "d"
                     : "q") +
           (E != 2 && Width == 128 ? "" : "." + Twine(Width)))
              .str();
      return call(Full, {L, R});
    }
    case Op::PackSigned:
    case Op::PackUnsigned: {
      const bool IsSigned = N.Opcode == Op::PackSigned;
      const std::string Name = std::string("pack") + (IsSigned ? "ss" : "us") +
                               (E == 2 ? "wb" : "dw");
      const bool IsNew = !IsSigned && E == 4; // not in SSE2
      return call(Width,
                  (IsNew ? "sse41." : "sse2.") + Name + (IsNew ? "" : ".128"),
                  "avx2." + Name, "avx512." + Name + ".512", Operands);
    }
    case Op::MoveMask: {
      Value *Signs = B.CreateICmpSLT(L, Constant::getNullValue(L->getType()));
      const unsigned Size =
          cast<FixedVectorType>(Signs->getType())->getNumElements();
      return B.CreateZExtOrTrunc(B.CreateBitCast(Signs, B.getIntNTy(Size)),
                                 B.getIntNTy(Width));
    }
    case Op::TestZero:
    case Op::TestCarry: {
      if (E)
        return nullptr;
      const std::string Name = N.Opcode == Op::TestZero ? "ptestz" : "ptestc";
      const unsigned Size = L->getType()->getPrimitiveSizeInBits();
      if (Size > 256)
        return nullptr;
      return call(Size == 128 ? "sse41." + Name : "avx." + Name + ".256",
                  {L, R});
    }
    case Op::ShuffleBytes:
      return call(Width, "ssse3.pshuf.b.128", "avx2.pshuf.b",
                  "avx512.pshuf.b.512", Operands);
    case Op::PermuteElements:
    case Op::PermuteTwo: {
      const bool HasTwo = N.Opcode == Op::PermuteTwo;
      if (!HasTwo && E == 4 && Width == 256)
        return call("avx2.permd", Operands);
      const StringRef Element = E == 1   ? "qi"
                                : E == 2 ? "hi"
                                : E == 4 ? (HasTwo ? "d" : "si")
                                         : (HasTwo ? "q" : "di");
      return call(((HasTwo ? "avx512.vpermi2var." : "avx512.permvar.") +
                   Element + "." + Twine(Width))
                      .str(),
                  Operands);
    }
    case Op::Blend: {
      Value *Selector = as(Operands[2], E);
      return B.CreateSelect(B.CreateICmpSLT(Selector, Constant::getNullValue(
                                                          Selector->getType())),
                            R, L);
    }
    case Op::Ternary: {
      // As logic, which is what LLVM gets from programs.
      Value *Result = nullptr;
      for (unsigned Row = 0; Row != 8; ++Row) {
        if (!(N.Amount >> Row & 1))
          continue;
        Value *Product = nullptr;
        for (unsigned I = 0; I != 3; ++I) {
          Value *V = as(Operands[I], 8);
          if (!(Row >> (2 - I) & 1))
            V = B.CreateNot(V);
          Product = Product ? B.CreateAnd(Product, V) : V;
        }
        Result = Result ? B.CreateOr(Result, Product) : Product;
      }
      return Result;
    }
    case Op::Shuffle:
      return shuffle(N, Operands[0], Operands[1]);
    }
    return nullptr;
  }

  Value *shuffle(const Node &N, Value *L, Value *R) {
    const unsigned Width = N.Width;
    if (Width < 128 || !L->getType()->isVectorTy())
      return nullptr;
    // The largest elements that stay whole.
    unsigned E = 8;
    auto MovesWhole = [&](unsigned First) {
      const unsigned From = N.Mask[First];
      return all_of(seq(E), [&](unsigned I) {
        return From == ZeroByte
                   ? N.Mask[First + I] == ZeroByte
                   : From % E == 0 && N.Mask[First + I] == From + I;
      });
    };
    while (!all_of(seq(Width / 8 / E),
                   [&](unsigned I) { return MovesWhole(I * E); }))
      E /= 2;
    const unsigned Size = std::max(D[N.Lhs].Width, D[N.Rhs].Width) / 8 / E;
    auto Widen = [&](Value *V) {
      V = as(V, E);
      const unsigned Has =
          cast<FixedVectorType>(V->getType())->getNumElements();
      if (Has == Size)
        return V;
      SmallVector<int> Mask;
      for (unsigned I = 0; I != Size; ++I)
        Mask.push_back(I < Has ? int(I) : -1);
      return B.CreateShuffleVector(V, Mask);
    };
    bool UsesRhs = false, HasZero = false;
    SmallVector<int> Mask, Zeros;
    for (unsigned I = 0; I != Width / 8 / E; ++I) {
      const unsigned From = N.Mask[I * E];
      const bool IsZero = From == ZeroByte;
      HasZero |= IsZero;
      UsesRhs |= !IsZero && From >= FromRhs;
      Mask.push_back(IsZero           ? -1
                     : From < FromRhs ? int(From / E)
                                      : int((From - FromRhs) / E + Size));
      Zeros.push_back(IsZero ? int(I + Width / 8 / E) : int(I));
    }
    L = Widen(L);
    if (HasZero && !UsesRhs) {
      for (int &From : Mask)
        if (From < 0)
          From = Size;
      return B.CreateShuffleVector(L, Constant::getNullValue(L->getType()),
                                   Mask);
    }
    Value *Result = UsesRhs ? B.CreateShuffleVector(L, Widen(R), Mask)
                            : B.CreateShuffleVector(L, Mask);
    return HasZero
               ? B.CreateShuffleVector(
                     Result, Constant::getNullValue(Result->getType()), Zeros)
               : Result;
  }

  Module &M;
  IRBuilder<> B;
  const Dag &D;
  DenseMap<uint32_t, Value *> Inputs;
  DenseMap<NodeId, Value *> Values;
};

} // namespace

/// Elements that fit what first uses the input \p Id.
static unsigned elementBytesFor(const Dag &D, NodeId Id) {
  for (NodeId User = Id + 1; User < D.size(); ++User)
    if (const Node &N = D[User]; is_contained(operands(N), Id))
      if (N.ElementBytes && N.Opcode != Op::SignExtend && !isPack(N.Opcode))
        // Larger ones would be in general purpose registers.
        return std::min<unsigned>(N.ElementBytes, 8);
  return 8;
}

bool writeFunction(Module &M, StringRef Name, StringRef CPU, const Dag &D,
                   NodeId Root, unsigned NumInputs) {
  LLVMContext &Context = M.getContext();
  SmallVector<Type *> Parameters(NumInputs, nullptr);
  for (NodeId Id = 0; Id < D.size(); ++Id)
    if (const Node &N = D[Id]; N.Opcode == Op::Input) {
      const unsigned Bytes = elementBytesFor(D, Id);
      Parameters[N.Lhs] =
          N.Width < 128
              ? cast<Type>(IntegerType::get(Context, N.Width))
              : FixedVectorType::get(IntegerType::get(Context, 8 * Bytes),
                                     N.Width / 8 / Bytes);
    }
  auto *F = Function::Create(
      FunctionType::get(Type::getVoidTy(Context), Parameters, false),
      Function::ExternalLinkage, Name, M);
  auto *BB = BasicBlock::Create(Context, "", F);
  Writer W(M, BB, D);
  for (auto [Key, Arg] : enumerate(F->args())) {
    Arg.setName(std::string(1, char('a' + Key % 26)) +
                (Key < 26 ? "" : std::to_string(Key / 26)));
    W.setInput(Key, &Arg);
  }
  Value *Result = W.get(Root);
  if (!Result) {
    F->eraseFromParent();
    return false;
  }
  // Now the type of the result is known.
  auto *New =
      Function::Create(FunctionType::get(Result->getType(), Parameters, false),
                       Function::ExternalLinkage, "", M);
  New->takeName(F);
  New->addFnAttr("target-cpu", CPU);
  New->addFnAttr("min-legal-vector-width", "512");
  New->splice(New->begin(), F);
  for (auto [From, To] : zip_equal(F->args(), New->args())) {
    To.takeName(&From);
    From.replaceAllUsesWith(&To);
  }
  if (const auto *Arg = dyn_cast<Argument>(Result))
    Result = New->getArg(Arg->getArgNo());
  F->eraseFromParent();
  ReturnInst::Create(Context, Result, &New->back());
  return true;
}

} // namespace superopt
