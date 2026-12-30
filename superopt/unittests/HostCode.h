// Runs single instructions.

#ifndef SUPEROPT_UNITTESTS_HOSTCODE_H
#define SUPEROPT_UNITTESTS_HOSTCODE_H

#include "MCTargetDesc/X86MCTargetDesc.h"
#include "llvm/MC/MCAsmInfo.h"
#include "llvm/MC/MCCodeEmitter.h"
#include "llvm/MC/MCContext.h"
#include "llvm/MC/MCInstBuilder.h"
#include "llvm/MC/MCInstrInfo.h"
#include "llvm/MC/MCRegisterInfo.h"
#include "llvm/MC/MCSubtargetInfo.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/Memory.h"
#include "llvm/Support/TargetSelect.h"
#include "gtest/gtest.h"

namespace superopt {

/// Turns instructions into machine code.
class Assembler {
public:
  Assembler() {
    LLVMInitializeX86TargetInfo();
    LLVMInitializeX86TargetMC();
    const llvm::Triple TT("x86_64-unknown-linux-gnu");
    std::string Error;
    const llvm::Target *T = llvm::TargetRegistry::lookupTarget(TT, Error);
    Registers.reset(T->createMCRegInfo(TT));
    Info.reset(T->createMCAsmInfo(*Registers, TT, Options));
    Subtarget.reset(T->createMCSubtargetInfo(TT, "x86-64-v4", "+avx512vbmi"));
    Instructions.reset(T->createMCInstrInfo());
    Context =
        std::make_unique<llvm::MCContext>(TT, *Info, *Registers, *Subtarget);
    Emitter.reset(T->createMCCodeEmitter(*Instructions, *Context));
  }

  void encode(const llvm::MCInst &Inst,
              llvm::SmallVectorImpl<char> &Code) const {
    llvm::SmallVector<llvm::MCFixup> Fixups;
    Emitter->encodeInstruction(Inst, Code, Fixups, *Subtarget);
  }

  const llvm::MCInstrInfo &instructions() const { return *Instructions; }

private:
  llvm::MCTargetOptions Options;
  std::unique_ptr<llvm::MCRegisterInfo> Registers;
  std::unique_ptr<llvm::MCAsmInfo> Info;
  std::unique_ptr<llvm::MCSubtargetInfo> Subtarget;
  std::unique_ptr<llvm::MCInstrInfo> Instructions;
  std::unique_ptr<llvm::MCContext> Context;
  std::unique_ptr<llvm::MCCodeEmitter> Emitter;
};

/// A piece of memory with code.
class HostMemory {
public:
  void fill(llvm::ArrayRef<char> Code) {
    std::error_code EC;
    Memory =
        llvm::sys::OwningMemoryBlock(llvm::sys::Memory::allocateMappedMemory(
            Code.size(), nullptr,
            llvm::sys::Memory::MF_READ | llvm::sys::Memory::MF_WRITE, EC));
    ASSERT_FALSE(EC) << EC.message();
    llvm::copy(Code, static_cast<char *>(Memory.base()));
    ASSERT_FALSE(llvm::sys::Memory::protectMappedMemory(
        Memory.getMemoryBlock(),
        llvm::sys::Memory::MF_READ | llvm::sys::Memory::MF_EXEC));
  }
  template <typename Function> Function at(size_t Offset) const {
    return reinterpret_cast<Function>(
        reinterpret_cast<uintptr_t>(Memory.base()) + Offset);
  }

private:
  llvm::sys::OwningMemoryBlock Memory;
};

} // namespace superopt

#endif
