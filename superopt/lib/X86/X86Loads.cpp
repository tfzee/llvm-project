// Merges loads of neighbouring numbers.
//
// Where LLVM calculates with larger numbers than necessary, it loads a few
// small ones at a time and extends them as part of the load. To see that the
// small numbers would do, we need them next to each other in one register.

#include "MCTargetDesc/X86BaseInfo.h"
#include "X86InstrInfo.h"
#include "X86Shuffles.h"
#include "X86Subtarget.h"
#include "superopt/X86Block.h"
#include "superopt/X86Evex.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/CodeGen/MachineBasicBlock.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"

using namespace llvm;

namespace superopt {

namespace {

/// A load that extends what it reads.
struct Part {
  MachineInstr *MI;
  const ExtendLoad *Form;
  int64_t Offset;
  unsigned Number; // in the block
};

} // namespace

static const MachineOperand &address(const MachineInstr &MI, unsigned I) {
  return MI.getOperand(1 + I);
}

/// Whether both addresses only differ in their offset.
static bool hasSameBase(const MachineInstr &A, const MachineInstr &B) {
  return all_of(
      ArrayRef<unsigned>({X86::AddrBaseReg, X86::AddrScaleAmt,
                          X86::AddrIndexReg, X86::AddrSegmentReg}),
      [&](unsigned I) { return address(A, I).isIdenticalTo(address(B, I)); });
}

/// Loads \p Bytes bytes from the address of \p Parts, sorted, in front of the
/// first of them in the block, and takes what they load from there.
static void merge(ArrayRef<Part> Parts, unsigned Bytes) {
  const Part &Lowest = Parts.front();
  MachineInstr &First = *min_element(Parts, [](const Part &A, const Part &B) {
                           return A.Number < B.Number;
                         })->MI;
  MachineBasicBlock &MBB = *First.getParent();
  MachineFunction &MF = *MBB.getParent();
  MachineRegisterInfo &MRI = MF.getRegInfo();
  const X86Subtarget &ST = MF.getSubtarget<X86Subtarget>();
  const X86InstrInfo &TII = *ST.getInstrInfo();

  const TargetRegisterClass *Class128 =
      usesEvex(ST) ? &X86::VR128XRegClass : &X86::VR128RegClass;
  const TargetRegisterClass *Class256 =
      usesEvex(ST) ? &X86::VR256XRegClass : &X86::VR256RegClass;
  const Register Whole =
      MRI.createVirtualRegister(Bytes == 64   ? &X86::VR512RegClass
                                : Bytes == 32 ? Class256
                                              : Class128);
  const unsigned Move = Bytes == 64   ? X86::VMOVDQU64Zrm
                        : Bytes == 32 ? X86::VMOVDQUYrm
                        : ST.hasAVX() ? X86::VMOVDQUrm
                                      : X86::MOVDQUrm;
  auto Load = BuildMI(MBB, First, First.getDebugLoc(), TII.get(Move), Whole);
  for (unsigned I = 0; I != X86::AddrNumOperands; ++I) {
    const MachineOperand &MO = address(*Lowest.MI, I);
    if (MO.isReg() && MO.getReg().isVirtual())
      MRI.clearKillFlags(MO.getReg());
    Load.add(address(*Lowest.MI, I));
  }
  const MachineMemOperand &Memory = **Lowest.MI->memoperands_begin();
  Load.addMemOperand(MF.getMachineMemOperand(Memory.getPointerInfo(),
                                             MachineMemOperand::MOLoad, Bytes,
                                             Memory.getBaseAlign()));

  for (const Part &P : Parts) {
    MachineInstr &MI = *P.MI;
    const DebugLoc &DL = MI.getDebugLoc();
    const unsigned Start = P.Offset - Lowest.Offset;
    Register Value = Whole;
    const unsigned Size = P.Form->Bytes == 32 ? 32 : 16;
    if (Bytes > Size) {
      Value = MRI.createVirtualRegister(Size == 32 ? Class256 : Class128);
      if (Start < Size)
        BuildMI(MBB, MI, DL, TII.get(TargetOpcode::COPY), Value)
            .addReg(Whole, RegState{},
                    Size == 32 ? X86::sub_ymm : X86::sub_xmm);
      else
        BuildMI(MBB, MI, DL,
                TII.get(Bytes == 32  ? X86::VEXTRACTI128rri
                        : Size == 32 ? X86::VEXTRACTI64X4Zrri
                                     : X86::VEXTRACTI32X4Zrri),
                Value)
            .addReg(Whole)
            .addImm(Start / Size);
    }
    if (Start % Size) {
      const Register Moved = MRI.createVirtualRegister(Class128);
      BuildMI(MBB, MI, DL,
              TII.get(ST.hasAVX() ? X86::VPSRLDQri : X86::PSRLDQri), Moved)
          .addReg(Value)
          .addImm(Start % Size);
      Value = Moved;
    }
    BuildMI(MBB, MI, DL, TII.get(P.Form->Register), MI.getOperand(0).getReg())
        .addReg(Value);
    MI.eraseFromParent();
  }
}

/// Merges some of \p Parts, between which nothing writes to memory. Returns
/// whether there are any, and only that if \p OnlyCheck is set.
static bool mergeParts(ArrayRef<Part> Parts, unsigned MaxBytes,
                       bool OnlyCheck) {
  bool Changed = false;
  SmallVector<Part> Rest(Parts);
  while (!Rest.empty()) {
    SmallVector<Part> Same, Others;
    for (const Part &P : Rest)
      (hasSameBase(*Rest.front().MI, *P.MI) ? Same : Others).push_back(P);
    Rest = std::move(Others);
    stable_sort(
        Same, [](const Part &A, const Part &B) { return A.Offset < B.Offset; });
    // Only use 64 bytes where the code already has such registers.
    const bool HasZmm = any_of(Same, [](const Part &P) {
      const MachineInstr &MI = *P.MI;
      return X86::VR512RegClass.hasSubClassEq(
          MI.getMF()->getRegInfo().getRegClass(MI.getOperand(0).getReg()));
    });
    const unsigned Largest = HasZmm ? MaxBytes : std::min(MaxBytes, 32u);
    for (size_t I = 0; I < Same.size();) {
      // As many as follow each other without a gap, at most a register.
      size_t End = I, LastWhole = I;
      unsigned Bytes = 0, Whole = 0;
      while (End != Same.size() && Bytes < Largest &&
             Same[End].Offset == Same[I].Offset + int64_t(Bytes)) {
        Bytes += Same[End++].Form->Bytes;
        if (Bytes >= 16 && isPowerOf2_32(Bytes) && Bytes <= Largest) {
          Whole = Bytes;
          LastWhole = End;
        }
      }
      if (LastWhole - I < 2) {
        ++I;
        continue;
      }
      if (!OnlyCheck)
        merge(ArrayRef(Same).slice(I, LastWhole - I), Whole);
      I = LastWhole;
      Changed = true;
    }
  }
  return Changed;
}

static bool mergeLoads(MachineBasicBlock &MBB, bool OnlyCheck) {
  const X86Subtarget &ST = MBB.getParent()->getSubtarget<X86Subtarget>();
  const unsigned MaxBytes = usesEvex(ST) ? 64 : ST.hasAVX2() ? 32 : 16;
  bool Changed = false;
  SmallVector<Part> Parts;
  unsigned Number = 0;
  for (MachineInstr &MI : make_early_inc_range(MBB)) {
    ++Number;
    if (MI.mayStore() || MI.isCall() || MI.hasUnmodeledSideEffects() ||
        MI.hasOrderedMemoryRef()) {
      Changed |= mergeParts(Parts, MaxBytes, OnlyCheck);
      Parts.clear();
      continue;
    }
    const ExtendLoad *Form = findExtendLoad(MI.getOpcode());
    if (Form && Form->Bytes >= 8 && MI.hasOneMemOperand() &&
        address(MI, X86::AddrDisp).isImm())
      Parts.push_back({&MI, Form, address(MI, X86::AddrDisp).getImm(), Number});
  }
  return mergeParts(Parts, MaxBytes, OnlyCheck) || Changed;
}

bool mergeLoads(MachineBasicBlock &MBB) {
  return mergeLoads(MBB, /*OnlyCheck=*/false);
}
bool canMergeLoads(MachineBasicBlock &MBB) {
  return mergeLoads(MBB, /*OnlyCheck=*/true);
}

} // namespace superopt
