#include "X86Shuffles.h"
#include "MCTargetDesc/X86MCTargetDesc.h"
#include "MCTargetDesc/X86ShuffleDecode.h"
#include "X86Subtarget.h"
#include "superopt/X86Evex.h"
#include "llvm/ADT/STLExtras.h"

using namespace llvm;

namespace superopt {

// Adapters that give all decoders of LLVM the same type.

using Mask = SmallVectorImpl<int>;

template <unsigned Width, unsigned Bits>
static void permute(unsigned I, Mask &M) {
  DecodePSHUFMask(Width / Bits, Bits, I, M);
}
template <unsigned Width> static void shuffleLow(unsigned I, Mask &M) {
  DecodePSHUFLWMask(Width / 16, I, M);
}
template <unsigned Width> static void shuffleHigh(unsigned I, Mask &M) {
  DecodePSHUFHWMask(Width / 16, I, M);
}
template <unsigned Width, unsigned Bits>
static void unpackLow(unsigned, Mask &M) {
  DecodeUNPCKLMask(Width / Bits, Bits, M);
}
template <unsigned Width, unsigned Bits>
static void unpackHigh(unsigned, Mask &M) {
  DecodeUNPCKHMask(Width / Bits, Bits, M);
}
template <unsigned Width> static void shiftLeft(unsigned I, Mask &M) {
  DecodePSLLDQMask(Width / 8, I, M);
}
template <unsigned Width> static void shiftRight(unsigned I, Mask &M) {
  DecodePSRLDQMask(Width / 8, I, M);
}
template <unsigned Width, unsigned Bits>
static void shiftElementsLeft(unsigned Bytes, Mask &M) {
  for (unsigned Byte = 0; Byte != Width / 8; ++Byte)
    M.push_back(Byte % (Bits / 8) >= Bytes ? int(Byte - Bytes)
                                           : int(SM_SentinelZero));
}
template <unsigned Width, unsigned Bits>
static void shiftElementsRight(unsigned Bytes, Mask &M) {
  for (unsigned Byte = 0; Byte != Width / 8; ++Byte)
    M.push_back(Byte % (Bits / 8) + Bytes < Bits / 8 ? int(Byte + Bytes)
                                                     : int(SM_SentinelZero));
}
template <unsigned Width, unsigned Bits>
static void rotateElements(unsigned Bytes, Mask &M) {
  constexpr unsigned Size = Bits / 8;
  for (unsigned Byte = 0; Byte != Width / 8; ++Byte)
    M.push_back(Byte / Size * Size + (Byte % Size + Size - Bytes) % Size);
}
/// The low parts of all elements, and then zeros.
template <unsigned SourceWidth, unsigned From, unsigned To>
static void truncate(unsigned, Mask &M) {
  constexpr unsigned Number = SourceWidth / From;
  for (unsigned I = 0; I != std::max(Number, 128 / To); ++I)
    M.push_back(I < Number ? int(I * (From / To)) : int(SM_SentinelZero));
}
template <unsigned Width> static void align(unsigned I, Mask &M) {
  DecodePALIGNRMask(Width / 8, I, M);
}
template <unsigned Width, unsigned Bits>
static void blend(unsigned I, Mask &M) {
  DecodeBLENDMask(Width / Bits, I, M);
}
template <unsigned Width, unsigned Bits>
static void shuffle2(unsigned I, Mask &M) {
  DecodeSHUFPMask(Width / Bits, Bits, I, M);
}
template <unsigned Width, unsigned From, unsigned To>
static void zeroExtend(unsigned, Mask &M) {
  DecodeZeroExtendMask(From, To, Width / To, /*IsAnyExtend=*/false, M);
}
template <unsigned Width, unsigned Bits>
static void broadcast(unsigned, Mask &M) {
  DecodeVectorBroadcast(Width / Bits, M);
}
template <unsigned Bits> static void moveScalar(unsigned, Mask &M) {
  DecodeScalarMoveMask(128 / Bits, /*IsLoad=*/false, M);
}
template <unsigned Width> static void duplicateDouble(unsigned, Mask &M) {
  DecodeMOVDDUPMask(Width / 64, M);
}
template <unsigned Width> static void duplicateEven(unsigned, Mask &M) {
  DecodeMOVSLDUPMask(Width / 32, M);
}
template <unsigned Width> static void duplicateOdd(unsigned, Mask &M) {
  DecodeMOVSHDUPMask(Width / 32, M);
}
static void moveLowZero(unsigned, Mask &M) { DecodeZeroMoveLowMask(2, M); }
static void moveLowToHigh(unsigned, Mask &M) { DecodeMOVLHPSMask(2, M); }
static void moveHighToLow(unsigned, Mask &M) { DecodeMOVHLPSMask(2, M); }
static void insertFloat(unsigned I, Mask &M) {
  DecodeINSERTPSMask(I, M, /*SrcIsMem=*/false);
}
template <unsigned Width> static void permute4x64(unsigned I, Mask &M) {
  DecodeVPERMMask(Width / 64, I, M);
}
static void permute2x128(unsigned I, Mask &M) { DecodeVPERM2X128Mask(4, I, M); }
static void insertHalf(unsigned I, Mask &M) {
  DecodeInsertElementMask(4, I * 2, 2, M);
}
static void extractHalf(unsigned I, Mask &M) {
  M.push_back(I * 2);
  M.push_back(I * 2 + 1);
}

/// A part of \p Bits bits of the second source takes the place of one.
template <unsigned Bits> static void insertPart(unsigned I, Mask &M) {
  constexpr unsigned Number = Bits / 64;
  DecodeInsertElementMask(8, I * Number, Number, M);
}
template <unsigned Bits> static void extractPart(unsigned I, Mask &M) {
  for (unsigned Element = 0; Element != Bits / 64; ++Element)
    M.push_back(I * (Bits / 64) + Element);
}
/// Two parts of 128 bits from each source.
static void shuffleParts(unsigned I, Mask &M) {
  decodeVSHUF64x2FamilyMask(8, 64, I, M);
}
/// The whole register, and not each part of 128 bits.
template <unsigned Bits> static void alignWhole(unsigned I, Mask &M) {
  DecodeVALIGNMask(512 / Bits, I, M);
}

ArrayRef<ShuffleForm> shuffleForms() {
  static constexpr ShuffleForm Forms[] = {
      // Integer forms come first: they win if the latency is the same. Later
      // passes (ExecutionDomainFix) switch to the floating point form if the
      // neighbours are floating point.
      {X86::PSHUFDri, Isa::SSE2, 128, 1, 256, permute<128, 32>},
      {X86::VPSHUFDri, Isa::AVX, 128, 1, 256, permute<128, 32>},
      {X86::VPSHUFDYri, Isa::AVX2, 256, 1, 256, permute<256, 32>},
      {X86::PSHUFLWri, Isa::SSE2, 128, 1, 256, shuffleLow<128>},
      {X86::VPSHUFLWri, Isa::AVX, 128, 1, 256, shuffleLow<128>},
      {X86::VPSHUFLWYri, Isa::AVX2, 256, 1, 256, shuffleLow<256>},
      {X86::PSHUFHWri, Isa::SSE2, 128, 1, 256, shuffleHigh<128>},
      {X86::VPSHUFHWri, Isa::AVX, 128, 1, 256, shuffleHigh<128>},
      {X86::VPSHUFHWYri, Isa::AVX2, 256, 1, 256, shuffleHigh<256>},
      {X86::PUNPCKLBWrr, Isa::SSE2, 128, 2, 0, unpackLow<128, 8>},
      {X86::VPUNPCKLBWrr, Isa::AVX, 128, 2, 0, unpackLow<128, 8>},
      {X86::VPUNPCKLBWYrr, Isa::AVX2, 256, 2, 0, unpackLow<256, 8>},
      {X86::PUNPCKHBWrr, Isa::SSE2, 128, 2, 0, unpackHigh<128, 8>},
      {X86::VPUNPCKHBWrr, Isa::AVX, 128, 2, 0, unpackHigh<128, 8>},
      {X86::VPUNPCKHBWYrr, Isa::AVX2, 256, 2, 0, unpackHigh<256, 8>},
      {X86::PUNPCKLWDrr, Isa::SSE2, 128, 2, 0, unpackLow<128, 16>},
      {X86::VPUNPCKLWDrr, Isa::AVX, 128, 2, 0, unpackLow<128, 16>},
      {X86::VPUNPCKLWDYrr, Isa::AVX2, 256, 2, 0, unpackLow<256, 16>},
      {X86::PUNPCKHWDrr, Isa::SSE2, 128, 2, 0, unpackHigh<128, 16>},
      {X86::VPUNPCKHWDrr, Isa::AVX, 128, 2, 0, unpackHigh<128, 16>},
      {X86::VPUNPCKHWDYrr, Isa::AVX2, 256, 2, 0, unpackHigh<256, 16>},
      {X86::PUNPCKLDQrr, Isa::SSE2, 128, 2, 0, unpackLow<128, 32>},
      {X86::VPUNPCKLDQrr, Isa::AVX, 128, 2, 0, unpackLow<128, 32>},
      {X86::VPUNPCKLDQYrr, Isa::AVX2, 256, 2, 0, unpackLow<256, 32>},
      {X86::PUNPCKHDQrr, Isa::SSE2, 128, 2, 0, unpackHigh<128, 32>},
      {X86::VPUNPCKHDQrr, Isa::AVX, 128, 2, 0, unpackHigh<128, 32>},
      {X86::VPUNPCKHDQYrr, Isa::AVX2, 256, 2, 0, unpackHigh<256, 32>},
      {X86::PUNPCKLQDQrr, Isa::SSE2, 128, 2, 0, unpackLow<128, 64>},
      {X86::VPUNPCKLQDQrr, Isa::AVX, 128, 2, 0, unpackLow<128, 64>},
      {X86::VPUNPCKLQDQYrr, Isa::AVX2, 256, 2, 0, unpackLow<256, 64>},
      {X86::PUNPCKHQDQrr, Isa::SSE2, 128, 2, 0, unpackHigh<128, 64>},
      {X86::VPUNPCKHQDQrr, Isa::AVX, 128, 2, 0, unpackHigh<128, 64>},
      {X86::VPUNPCKHQDQYrr, Isa::AVX2, 256, 2, 0, unpackHigh<256, 64>},
      {X86::PSLLDQri, Isa::SSE2, 128, 1, 16, shiftLeft<128>},
      {X86::VPSLLDQri, Isa::AVX, 128, 1, 16, shiftLeft<128>},
      {X86::VPSLLDQYri, Isa::AVX2, 256, 1, 16, shiftLeft<256>},
      {X86::PSRLDQri, Isa::SSE2, 128, 1, 16, shiftRight<128>},
      {X86::VPSRLDQri, Isa::AVX, 128, 1, 16, shiftRight<128>},
      {X86::VPSRLDQYri, Isa::AVX2, 256, 1, 16, shiftRight<256>},
      {X86::PSLLWri, Isa::SSE2, 128, 1, 2, shiftElementsLeft<128, 16>, false,
       8},
      {X86::VPSLLWri, Isa::AVX, 128, 1, 2, shiftElementsLeft<128, 16>, false,
       8},
      {X86::VPSLLWYri, Isa::AVX2, 256, 1, 2, shiftElementsLeft<256, 16>, false,
       8},
      {X86::PSLLDri, Isa::SSE2, 128, 1, 4, shiftElementsLeft<128, 32>, false,
       8},
      {X86::VPSLLDri, Isa::AVX, 128, 1, 4, shiftElementsLeft<128, 32>, false,
       8},
      {X86::VPSLLDYri, Isa::AVX2, 256, 1, 4, shiftElementsLeft<256, 32>, false,
       8},
      {X86::PSLLQri, Isa::SSE2, 128, 1, 8, shiftElementsLeft<128, 64>, false,
       8},
      {X86::VPSLLQri, Isa::AVX, 128, 1, 8, shiftElementsLeft<128, 64>, false,
       8},
      {X86::VPSLLQYri, Isa::AVX2, 256, 1, 8, shiftElementsLeft<256, 64>, false,
       8},
      {X86::PSRLWri, Isa::SSE2, 128, 1, 2, shiftElementsRight<128, 16>, false,
       8},
      {X86::VPSRLWri, Isa::AVX, 128, 1, 2, shiftElementsRight<128, 16>, false,
       8},
      {X86::VPSRLWYri, Isa::AVX2, 256, 1, 2, shiftElementsRight<256, 16>, false,
       8},
      {X86::PSRLDri, Isa::SSE2, 128, 1, 4, shiftElementsRight<128, 32>, false,
       8},
      {X86::VPSRLDri, Isa::AVX, 128, 1, 4, shiftElementsRight<128, 32>, false,
       8},
      {X86::VPSRLDYri, Isa::AVX2, 256, 1, 4, shiftElementsRight<256, 32>, false,
       8},
      {X86::PSRLQri, Isa::SSE2, 128, 1, 8, shiftElementsRight<128, 64>, false,
       8},
      {X86::VPSRLQri, Isa::AVX, 128, 1, 8, shiftElementsRight<128, 64>, false,
       8},
      {X86::VPSRLQYri, Isa::AVX2, 256, 1, 8, shiftElementsRight<256, 64>, false,
       8},
      {X86::PALIGNRrri, Isa::SSSE3, 128, 2, 17, align<128>, true},
      {X86::VPALIGNRrri, Isa::AVX, 128, 2, 17, align<128>, true},
      {X86::VPALIGNRYrri, Isa::AVX2, 256, 2, 17, align<256>, true},
      {X86::VPBLENDDrri, Isa::AVX2, 128, 2, 16, blend<128, 32>},
      {X86::VPBLENDDYrri, Isa::AVX2, 256, 2, 256, blend<256, 32>},
      {X86::PBLENDWrri, Isa::SSE41, 128, 2, 256, blend<128, 16>},
      {X86::VPBLENDWrri, Isa::AVX, 128, 2, 256, blend<128, 16>},
      {X86::VPBLENDWYrri, Isa::AVX2, 256, 2, 256, blend<256, 16>},
      {X86::MOVZPQILo2PQIrr, Isa::SSE2, 128, 1, 0, moveLowZero},
      {X86::VMOVZPQILo2PQIrr, Isa::AVX, 128, 1, 0, moveLowZero},
      {X86::PMOVZXBWrr, Isa::SSE41, 128, 1, 0, zeroExtend<128, 8, 16>},
      {X86::VPMOVZXBWrr, Isa::AVX, 128, 1, 0, zeroExtend<128, 8, 16>},
      {X86::VPMOVZXBWYrr, Isa::AVX2, 256, 1, 0, zeroExtend<256, 8, 16>},
      {X86::PMOVZXBDrr, Isa::SSE41, 128, 1, 0, zeroExtend<128, 8, 32>},
      {X86::VPMOVZXBDrr, Isa::AVX, 128, 1, 0, zeroExtend<128, 8, 32>},
      {X86::VPMOVZXBDYrr, Isa::AVX2, 256, 1, 0, zeroExtend<256, 8, 32>},
      {X86::PMOVZXBQrr, Isa::SSE41, 128, 1, 0, zeroExtend<128, 8, 64>},
      {X86::VPMOVZXBQrr, Isa::AVX, 128, 1, 0, zeroExtend<128, 8, 64>},
      {X86::VPMOVZXBQYrr, Isa::AVX2, 256, 1, 0, zeroExtend<256, 8, 64>},
      {X86::PMOVZXWDrr, Isa::SSE41, 128, 1, 0, zeroExtend<128, 16, 32>},
      {X86::VPMOVZXWDrr, Isa::AVX, 128, 1, 0, zeroExtend<128, 16, 32>},
      {X86::VPMOVZXWDYrr, Isa::AVX2, 256, 1, 0, zeroExtend<256, 16, 32>},
      {X86::PMOVZXWQrr, Isa::SSE41, 128, 1, 0, zeroExtend<128, 16, 64>},
      {X86::VPMOVZXWQrr, Isa::AVX, 128, 1, 0, zeroExtend<128, 16, 64>},
      {X86::VPMOVZXWQYrr, Isa::AVX2, 256, 1, 0, zeroExtend<256, 16, 64>},
      {X86::PMOVZXDQrr, Isa::SSE41, 128, 1, 0, zeroExtend<128, 32, 64>},
      {X86::VPMOVZXDQrr, Isa::AVX, 128, 1, 0, zeroExtend<128, 32, 64>},
      {X86::VPMOVZXDQYrr, Isa::AVX2, 256, 1, 0, zeroExtend<256, 32, 64>},
      {X86::VPBROADCASTBrr, Isa::AVX2, 128, 1, 0, broadcast<128, 8>},
      {X86::VPBROADCASTBYrr, Isa::AVX2, 256, 1, 0, broadcast<256, 8>},
      {X86::VPBROADCASTWrr, Isa::AVX2, 128, 1, 0, broadcast<128, 16>},
      {X86::VPBROADCASTWYrr, Isa::AVX2, 256, 1, 0, broadcast<256, 16>},
      {X86::VPBROADCASTDrr, Isa::AVX2, 128, 1, 0, broadcast<128, 32>},
      {X86::VPBROADCASTDYrr, Isa::AVX2, 256, 1, 0, broadcast<256, 32>},
      {X86::VPBROADCASTQrr, Isa::AVX2, 128, 1, 0, broadcast<128, 64>},
      {X86::VPBROADCASTQYrr, Isa::AVX2, 256, 1, 0, broadcast<256, 64>},
      {X86::VPERMQYri, Isa::AVX2, 256, 1, 256, permute4x64<256>},
      {X86::VINSERTI128rri, Isa::AVX2, 256, 2, 2, insertHalf},
      {X86::VPERM2I128rri, Isa::AVX2, 256, 2, 256, permute2x128},
      {X86::VEXTRACTI128rri, Isa::AVX2, 128, 1, 2, extractHalf},
      {X86::VPSHUFDZri, Isa::AVX512, 512, 1, 256, permute<512, 32>},
      {X86::VPSHUFLWZri, Isa::AVX512, 512, 1, 256, shuffleLow<512>},
      {X86::VPSHUFHWZri, Isa::AVX512, 512, 1, 256, shuffleHigh<512>},
      {X86::VPUNPCKLBWZrr, Isa::AVX512, 512, 2, 0, unpackLow<512, 8>},
      {X86::VPUNPCKHBWZrr, Isa::AVX512, 512, 2, 0, unpackHigh<512, 8>},
      {X86::VPUNPCKLWDZrr, Isa::AVX512, 512, 2, 0, unpackLow<512, 16>},
      {X86::VPUNPCKHWDZrr, Isa::AVX512, 512, 2, 0, unpackHigh<512, 16>},
      {X86::VPUNPCKLDQZrr, Isa::AVX512, 512, 2, 0, unpackLow<512, 32>},
      {X86::VPUNPCKHDQZrr, Isa::AVX512, 512, 2, 0, unpackHigh<512, 32>},
      {X86::VPUNPCKLQDQZrr, Isa::AVX512, 512, 2, 0, unpackLow<512, 64>},
      {X86::VPUNPCKHQDQZrr, Isa::AVX512, 512, 2, 0, unpackHigh<512, 64>},
      {X86::VPSLLDQZri, Isa::AVX512, 512, 1, 16, shiftLeft<512>},
      {X86::VPSRLDQZri, Isa::AVX512, 512, 1, 16, shiftRight<512>},
      {X86::VPSLLWZri, Isa::AVX512, 512, 1, 2, shiftElementsLeft<512, 16>,
       false, 8},
      {X86::VPSRLWZri, Isa::AVX512, 512, 1, 2, shiftElementsRight<512, 16>,
       false, 8},
      {X86::VPSLLDZri, Isa::AVX512, 512, 1, 4, shiftElementsLeft<512, 32>,
       false, 8},
      {X86::VPSRLDZri, Isa::AVX512, 512, 1, 4, shiftElementsRight<512, 32>,
       false, 8},
      {X86::VPSLLQZri, Isa::AVX512, 512, 1, 8, shiftElementsLeft<512, 64>,
       false, 8},
      {X86::VPSRLQZri, Isa::AVX512, 512, 1, 8, shiftElementsRight<512, 64>,
       false, 8},
      {X86::VPALIGNRZrri, Isa::AVX512, 512, 2, 17, align<512>, true},
      {X86::VPMOVZXBWZrr, Isa::AVX512, 512, 1, 0, zeroExtend<512, 8, 16>},
      {X86::VPMOVZXBDZrr, Isa::AVX512, 512, 1, 0, zeroExtend<512, 8, 32>},
      {X86::VPMOVZXBQZrr, Isa::AVX512, 512, 1, 0, zeroExtend<512, 8, 64>},
      {X86::VPMOVZXWDZrr, Isa::AVX512, 512, 1, 0, zeroExtend<512, 16, 32>},
      {X86::VPMOVZXWQZrr, Isa::AVX512, 512, 1, 0, zeroExtend<512, 16, 64>},
      {X86::VPMOVZXDQZrr, Isa::AVX512, 512, 1, 0, zeroExtend<512, 32, 64>},
      {X86::VPBROADCASTBZrr, Isa::AVX512, 512, 1, 0, broadcast<512, 8>},
      {X86::VPBROADCASTWZrr, Isa::AVX512, 512, 1, 0, broadcast<512, 16>},
      {X86::VPBROADCASTDZrr, Isa::AVX512, 512, 1, 0, broadcast<512, 32>},
      {X86::VPBROADCASTQZrr, Isa::AVX512, 512, 1, 0, broadcast<512, 64>},
      {X86::VPERMQZri, Isa::AVX512, 512, 1, 256, permute4x64<512>},
      {X86::VSHUFI64X2Zrri, Isa::AVX512, 512, 2, 256, shuffleParts},
      {X86::VINSERTI64X4Zrri, Isa::AVX512, 512, 2, 2, insertPart<256>},
      {X86::VINSERTI32X4Zrri, Isa::AVX512, 512, 2, 4, insertPart<128>},
      {X86::VEXTRACTI64X4Zrri, Isa::AVX512, 256, 1, 2, extractPart<256>, false,
       1, true},
      {X86::VEXTRACTI32X4Zrri, Isa::AVX512, 128, 1, 4, extractPart<128>, false,
       1, true},
      {X86::VALIGNQZrri, Isa::AVX512, 512, 2, 8, alignWhole<64>, true},
      {X86::VALIGNDZrri, Isa::AVX512, 512, 2, 16, alignWhole<32>, true},
      {X86::VSHUFI32X4Zrri, Isa::AVX512, 512, 2, 256, shuffleParts},
      {X86::VINSERTI64X2Zrri, Isa::AVX512, 512, 2, 4, insertPart<128>},
      {X86::VEXTRACTI64X2Zrri, Isa::AVX512, 128, 1, 4, extractPart<128>, false,
       1, true},
      {X86::VPROLDZ128ri, Isa::AVX512, 128, 1, 4, rotateElements<128, 32>,
       false, 8},
      {X86::VPROLDZ256ri, Isa::AVX512, 256, 1, 4, rotateElements<256, 32>,
       false, 8},
      {X86::VPROLDZri, Isa::AVX512, 512, 1, 4, rotateElements<512, 32>, false,
       8},
      {X86::VPROLQZ128ri, Isa::AVX512, 128, 1, 8, rotateElements<128, 64>,
       false, 8},
      {X86::VPROLQZ256ri, Isa::AVX512, 256, 1, 8, rotateElements<256, 64>,
       false, 8},
      {X86::VPROLQZri, Isa::AVX512, 512, 1, 8, rotateElements<512, 64>, false,
       8},
      {X86::VPMOVWBZ128rr, Isa::AVX512, 128, 1, 0, truncate<128, 16, 8>},
      {X86::VPMOVWBZ256rr, Isa::AVX512, 128, 1, 0, truncate<256, 16, 8>},
      {X86::VPMOVWBZrr, Isa::AVX512, 256, 1, 0, truncate<512, 16, 8>, false, 1,
       true},
      {X86::VPMOVDBZ128rr, Isa::AVX512, 128, 1, 0, truncate<128, 32, 8>},
      {X86::VPMOVDBZ256rr, Isa::AVX512, 128, 1, 0, truncate<256, 32, 8>},
      {X86::VPMOVDBZrr, Isa::AVX512, 128, 1, 0, truncate<512, 32, 8>, false, 1,
       true},
      {X86::VPMOVDWZ128rr, Isa::AVX512, 128, 1, 0, truncate<128, 32, 16>},
      {X86::VPMOVDWZ256rr, Isa::AVX512, 128, 1, 0, truncate<256, 32, 16>},
      {X86::VPMOVDWZrr, Isa::AVX512, 256, 1, 0, truncate<512, 32, 16>, false, 1,
       true},
      {X86::VPMOVQBZ128rr, Isa::AVX512, 128, 1, 0, truncate<128, 64, 8>},
      {X86::VPMOVQBZ256rr, Isa::AVX512, 128, 1, 0, truncate<256, 64, 8>},
      {X86::VPMOVQBZrr, Isa::AVX512, 128, 1, 0, truncate<512, 64, 8>, false, 1,
       true},
      {X86::VPMOVQWZ128rr, Isa::AVX512, 128, 1, 0, truncate<128, 64, 16>},
      {X86::VPMOVQWZ256rr, Isa::AVX512, 128, 1, 0, truncate<256, 64, 16>},
      {X86::VPMOVQWZrr, Isa::AVX512, 128, 1, 0, truncate<512, 64, 16>, false, 1,
       true},
      {X86::VPMOVQDZ128rr, Isa::AVX512, 128, 1, 0, truncate<128, 64, 32>},
      {X86::VPMOVQDZ256rr, Isa::AVX512, 128, 1, 0, truncate<256, 64, 32>},
      {X86::VPMOVQDZrr, Isa::AVX512, 256, 1, 0, truncate<512, 64, 32>, false, 1,
       true},
      // Floating point forms.
      {X86::SHUFPSrri, Isa::SSE2, 128, 2, 256, shuffle2<128, 32>},
      {X86::VSHUFPSrri, Isa::AVX, 128, 2, 256, shuffle2<128, 32>},
      {X86::VSHUFPSYrri, Isa::AVX, 256, 2, 256, shuffle2<256, 32>},
      {X86::SHUFPDrri, Isa::SSE2, 128, 2, 4, shuffle2<128, 64>},
      {X86::VSHUFPDrri, Isa::AVX, 128, 2, 4, shuffle2<128, 64>},
      {X86::VSHUFPDYrri, Isa::AVX, 256, 2, 16, shuffle2<256, 64>},
      {X86::UNPCKLPSrr, Isa::SSE2, 128, 2, 0, unpackLow<128, 32>},
      {X86::VUNPCKLPSrr, Isa::AVX, 128, 2, 0, unpackLow<128, 32>},
      {X86::VUNPCKLPSYrr, Isa::AVX, 256, 2, 0, unpackLow<256, 32>},
      {X86::UNPCKHPSrr, Isa::SSE2, 128, 2, 0, unpackHigh<128, 32>},
      {X86::VUNPCKHPSrr, Isa::AVX, 128, 2, 0, unpackHigh<128, 32>},
      {X86::VUNPCKHPSYrr, Isa::AVX, 256, 2, 0, unpackHigh<256, 32>},
      {X86::UNPCKLPDrr, Isa::SSE2, 128, 2, 0, unpackLow<128, 64>},
      {X86::VUNPCKLPDrr, Isa::AVX, 128, 2, 0, unpackLow<128, 64>},
      {X86::VUNPCKLPDYrr, Isa::AVX, 256, 2, 0, unpackLow<256, 64>},
      {X86::UNPCKHPDrr, Isa::SSE2, 128, 2, 0, unpackHigh<128, 64>},
      {X86::VUNPCKHPDrr, Isa::AVX, 128, 2, 0, unpackHigh<128, 64>},
      {X86::VUNPCKHPDYrr, Isa::AVX, 256, 2, 0, unpackHigh<256, 64>},
      {X86::VPERMILPSri, Isa::AVX, 128, 1, 256, permute<128, 32>},
      {X86::VPERMILPSYri, Isa::AVX, 256, 1, 256, permute<256, 32>},
      {X86::VPERMILPDri, Isa::AVX, 128, 1, 4, permute<128, 64>},
      {X86::VPERMILPDYri, Isa::AVX, 256, 1, 16, permute<256, 64>},
      {X86::BLENDPSrri, Isa::SSE41, 128, 2, 16, blend<128, 32>},
      {X86::VBLENDPSrri, Isa::AVX, 128, 2, 16, blend<128, 32>},
      {X86::VBLENDPSYrri, Isa::AVX, 256, 2, 256, blend<256, 32>},
      {X86::BLENDPDrri, Isa::SSE41, 128, 2, 4, blend<128, 64>},
      {X86::VBLENDPDrri, Isa::AVX, 128, 2, 4, blend<128, 64>},
      {X86::VBLENDPDYrri, Isa::AVX, 256, 2, 16, blend<256, 64>},
      {X86::MOVSSrr, Isa::SSE2, 128, 2, 0, moveScalar<32>},
      {X86::VMOVSSrr, Isa::AVX, 128, 2, 0, moveScalar<32>},
      {X86::MOVSDrr, Isa::SSE2, 128, 2, 0, moveScalar<64>},
      {X86::VMOVSDrr, Isa::AVX, 128, 2, 0, moveScalar<64>},
      {X86::MOVLHPSrr, Isa::SSE2, 128, 2, 0, moveLowToHigh},
      {X86::VMOVLHPSrr, Isa::AVX, 128, 2, 0, moveLowToHigh},
      {X86::MOVHLPSrr, Isa::SSE2, 128, 2, 0, moveHighToLow},
      {X86::VMOVHLPSrr, Isa::AVX, 128, 2, 0, moveHighToLow},
      {X86::MOVDDUPrr, Isa::SSE3, 128, 1, 0, duplicateDouble<128>},
      {X86::VMOVDDUPrr, Isa::AVX, 128, 1, 0, duplicateDouble<128>},
      {X86::VMOVDDUPYrr, Isa::AVX, 256, 1, 0, duplicateDouble<256>},
      {X86::MOVSLDUPrr, Isa::SSE3, 128, 1, 0, duplicateEven<128>},
      {X86::VMOVSLDUPrr, Isa::AVX, 128, 1, 0, duplicateEven<128>},
      {X86::VMOVSLDUPYrr, Isa::AVX, 256, 1, 0, duplicateEven<256>},
      {X86::MOVSHDUPrr, Isa::SSE3, 128, 1, 0, duplicateOdd<128>},
      {X86::VMOVSHDUPrr, Isa::AVX, 128, 1, 0, duplicateOdd<128>},
      {X86::VMOVSHDUPYrr, Isa::AVX, 256, 1, 0, duplicateOdd<256>},
      {X86::INSERTPSrri, Isa::SSE41, 128, 2, 256, insertFloat},
      {X86::VINSERTPSrri, Isa::AVX, 128, 2, 256, insertFloat},
      {X86::VBROADCASTSSrr, Isa::AVX2, 128, 1, 0, broadcast<128, 32>},
      {X86::VBROADCASTSSYrr, Isa::AVX2, 256, 1, 0, broadcast<256, 32>},
      {X86::VBROADCASTSDYrr, Isa::AVX2, 256, 1, 0, broadcast<256, 64>},
      {X86::VPERMPDYri, Isa::AVX2, 256, 1, 256, permute4x64<256>},
      {X86::VINSERTF128rri, Isa::AVX, 256, 2, 2, insertHalf},
      {X86::VPERM2F128rri, Isa::AVX, 256, 2, 256, permute2x128},
      {X86::VEXTRACTF128rri, Isa::AVX, 128, 1, 2, extractHalf},
      {X86::VSHUFPSZrri, Isa::AVX512, 512, 2, 256, shuffle2<512, 32>},
      {X86::VSHUFPDZrri, Isa::AVX512, 512, 2, 256, shuffle2<512, 64>},
      {X86::VUNPCKLPSZrr, Isa::AVX512, 512, 2, 0, unpackLow<512, 32>},
      {X86::VUNPCKHPSZrr, Isa::AVX512, 512, 2, 0, unpackHigh<512, 32>},
      {X86::VPERMILPSZri, Isa::AVX512, 512, 1, 256, permute<512, 32>},
      {X86::VUNPCKLPDZrr, Isa::AVX512, 512, 2, 0, unpackLow<512, 64>},
      {X86::VUNPCKHPDZrr, Isa::AVX512, 512, 2, 0, unpackHigh<512, 64>},
      {X86::VPERMILPDZri, Isa::AVX512, 512, 1, 256, permute<512, 64>},
      {X86::VMOVDDUPZrr, Isa::AVX512, 512, 1, 0, duplicateDouble<512>},
      {X86::VMOVSLDUPZrr, Isa::AVX512, 512, 1, 0, duplicateEven<512>},
      {X86::VMOVSHDUPZrr, Isa::AVX512, 512, 1, 0, duplicateOdd<512>},
      {X86::VBROADCASTSSZrr, Isa::AVX512, 512, 1, 0, broadcast<512, 32>},
      {X86::VBROADCASTSDZrr, Isa::AVX512, 512, 1, 0, broadcast<512, 64>},
      {X86::VPERMPDZri, Isa::AVX512, 512, 1, 256, permute4x64<512>},
      {X86::VSHUFF64X2Zrri, Isa::AVX512, 512, 2, 256, shuffleParts},
      {X86::VSHUFF32X4Zrri, Isa::AVX512, 512, 2, 256, shuffleParts},
      {X86::VINSERTF64X4Zrri, Isa::AVX512, 512, 2, 2, insertPart<256>},
      {X86::VINSERTF32X4Zrri, Isa::AVX512, 512, 2, 4, insertPart<128>},
      {X86::VEXTRACTF64X4Zrri, Isa::AVX512, 256, 1, 2, extractPart<256>, false,
       1, true},
      {X86::VEXTRACTF32X4Zrri, Isa::AVX512, 128, 1, 4, extractPart<128>, false,
       1, true},
      {X86::VBROADCASTF32X2Zrr, Isa::AVX512, 512, 1, 0, broadcast<512, 64>},
      {X86::VBROADCASTI32X2Zrr, Isa::AVX512, 512, 1, 0, broadcast<512, 64>},
      {X86::VINSERTF64X2Zrri, Isa::AVX512, 512, 2, 4, insertPart<128>},
      {X86::VEXTRACTF64X2Zrri, Isa::AVX512, 128, 1, 4, extractPart<128>, false,
       1, true},
  };
  static_assert(std::size(Forms) <= 256, "ShuffleChoice::Form is too small");
  return Forms;
}

ArrayRef<ElementForm> elementForms() {
  static constexpr ElementForm Forms[] = {
      {Op::ShiftLeft, 2, X86::PSLLWri, X86::VPSLLWri, X86::VPSLLWYri},
      {Op::ShiftLeft, 4, X86::PSLLDri, X86::VPSLLDri, X86::VPSLLDYri},
      {Op::ShiftLeft, 8, X86::PSLLQri, X86::VPSLLQri, X86::VPSLLQYri},
      {Op::ShiftRight, 2, X86::PSRLWri, X86::VPSRLWri, X86::VPSRLWYri},
      {Op::ShiftRight, 4, X86::PSRLDri, X86::VPSRLDri, X86::VPSRLDYri},
      {Op::ShiftRight, 8, X86::PSRLQri, X86::VPSRLQri, X86::VPSRLQYri},
      {Op::ShiftRightSigned, 2, X86::PSRAWri, X86::VPSRAWri, X86::VPSRAWYri},
      {Op::ShiftRightSigned, 4, X86::PSRADri, X86::VPSRADri, X86::VPSRADYri},
      {Op::RotateLeft, 4, 0, X86::VPROLDZ128ri, X86::VPROLDZ256ri},
      {Op::RotateLeft, 8, 0, X86::VPROLQZ128ri, X86::VPROLQZ256ri},
      {Op::Add, 1, X86::PADDBrr, X86::VPADDBrr, X86::VPADDBYrr},
      {Op::Add, 2, X86::PADDWrr, X86::VPADDWrr, X86::VPADDWYrr},
      {Op::Add, 4, X86::PADDDrr, X86::VPADDDrr, X86::VPADDDYrr},
      {Op::Add, 8, X86::PADDQrr, X86::VPADDQrr, X86::VPADDQYrr},
      {Op::Subtract, 1, X86::PSUBBrr, X86::VPSUBBrr, X86::VPSUBBYrr},
      {Op::Subtract, 2, X86::PSUBWrr, X86::VPSUBWrr, X86::VPSUBWYrr},
      {Op::Subtract, 4, X86::PSUBDrr, X86::VPSUBDrr, X86::VPSUBDYrr},
      {Op::Subtract, 8, X86::PSUBQrr, X86::VPSUBQrr, X86::VPSUBQYrr},
      {Op::CompareEqual, 1, X86::PCMPEQBrr, X86::VPCMPEQBrr, X86::VPCMPEQBYrr},
      {Op::CompareEqual, 2, X86::PCMPEQWrr, X86::VPCMPEQWrr, X86::VPCMPEQWYrr},
      {Op::CompareEqual, 4, X86::PCMPEQDrr, X86::VPCMPEQDrr, X86::VPCMPEQDYrr},
      {Op::CompareEqual, 8, X86::PCMPEQQrr, X86::VPCMPEQQrr, X86::VPCMPEQQYrr},
      {Op::CompareGreater, 1, X86::PCMPGTBrr, X86::VPCMPGTBrr,
       X86::VPCMPGTBYrr},
      {Op::CompareGreater, 2, X86::PCMPGTWrr, X86::VPCMPGTWrr,
       X86::VPCMPGTWYrr},
      {Op::CompareGreater, 4, X86::PCMPGTDrr, X86::VPCMPGTDrr,
       X86::VPCMPGTDYrr},
      {Op::CompareGreater, 8, X86::PCMPGTQrr, X86::VPCMPGTQrr,
       X86::VPCMPGTQYrr},
      {Op::MultiplyLow, 2, X86::PMULLWrr, X86::VPMULLWrr, X86::VPMULLWYrr},
      {Op::MultiplyLow, 4, X86::PMULLDrr, X86::VPMULLDrr, X86::VPMULLDYrr},
      {Op::MultiplyHigh, 2, X86::PMULHUWrr, X86::VPMULHUWrr, X86::VPMULHUWYrr},
      {Op::MultiplyHighSigned, 2, X86::PMULHWrr, X86::VPMULHWrr,
       X86::VPMULHWYrr},
      {Op::MultiplyAddWords, 4, X86::PMADDWDrr, X86::VPMADDWDrr,
       X86::VPMADDWDYrr},
      {Op::MultiplyAddBytes, 2, X86::PMADDUBSWrr, X86::VPMADDUBSWrr,
       X86::VPMADDUBSWYrr},
      {Op::MultiplyHalves, 8, X86::PMULUDQrr, X86::VPMULUDQrr,
       X86::VPMULUDQYrr},
      {Op::MinUnsigned, 1, X86::PMINUBrr, X86::VPMINUBrr, X86::VPMINUBYrr},
      {Op::MinUnsigned, 2, X86::PMINUWrr, X86::VPMINUWrr, X86::VPMINUWYrr},
      {Op::MinUnsigned, 4, X86::PMINUDrr, X86::VPMINUDrr, X86::VPMINUDYrr},
      {Op::MaxUnsigned, 1, X86::PMAXUBrr, X86::VPMAXUBrr, X86::VPMAXUBYrr},
      {Op::MaxUnsigned, 2, X86::PMAXUWrr, X86::VPMAXUWrr, X86::VPMAXUWYrr},
      {Op::MaxUnsigned, 4, X86::PMAXUDrr, X86::VPMAXUDrr, X86::VPMAXUDYrr},
      {Op::MinSigned, 1, X86::PMINSBrr, X86::VPMINSBrr, X86::VPMINSBYrr},
      {Op::MinSigned, 2, X86::PMINSWrr, X86::VPMINSWrr, X86::VPMINSWYrr},
      {Op::MinSigned, 4, X86::PMINSDrr, X86::VPMINSDrr, X86::VPMINSDYrr},
      {Op::MaxSigned, 1, X86::PMAXSBrr, X86::VPMAXSBrr, X86::VPMAXSBYrr},
      {Op::MaxSigned, 2, X86::PMAXSWrr, X86::VPMAXSWrr, X86::VPMAXSWYrr},
      {Op::MaxSigned, 4, X86::PMAXSDrr, X86::VPMAXSDrr, X86::VPMAXSDYrr},
      {Op::Average, 1, X86::PAVGBrr, X86::VPAVGBrr, X86::VPAVGBYrr},
      {Op::Average, 2, X86::PAVGWrr, X86::VPAVGWrr, X86::VPAVGWYrr},
      {Op::AddSaturated, 1, X86::PADDUSBrr, X86::VPADDUSBrr, X86::VPADDUSBYrr},
      {Op::AddSaturated, 2, X86::PADDUSWrr, X86::VPADDUSWrr, X86::VPADDUSWYrr},
      {Op::SubtractSaturated, 1, X86::PSUBUSBrr, X86::VPSUBUSBrr,
       X86::VPSUBUSBYrr},
      {Op::SubtractSaturated, 2, X86::PSUBUSWrr, X86::VPSUBUSWrr,
       X86::VPSUBUSWYrr},
      {Op::AddSaturatedSigned, 1, X86::PADDSBrr, X86::VPADDSBrr,
       X86::VPADDSBYrr},
      {Op::AddSaturatedSigned, 2, X86::PADDSWrr, X86::VPADDSWrr,
       X86::VPADDSWYrr},
      {Op::SubtractSaturatedSigned, 1, X86::PSUBSBrr, X86::VPSUBSBrr,
       X86::VPSUBSBYrr},
      {Op::SubtractSaturatedSigned, 2, X86::PSUBSWrr, X86::VPSUBSWrr,
       X86::VPSUBSWYrr},
      {Op::Absolute, 1, X86::PABSBrr, X86::VPABSBrr, X86::VPABSBYrr},
      {Op::Absolute, 2, X86::PABSWrr, X86::VPABSWrr, X86::VPABSWYrr},
      {Op::Absolute, 4, X86::PABSDrr, X86::VPABSDrr, X86::VPABSDYrr},
      {Op::SumOfDifferences, 8, X86::PSADBWrr, X86::VPSADBWrr, X86::VPSADBWYrr},
      {Op::ShiftLeftVariable, 4, 0, X86::VPSLLVDrr, X86::VPSLLVDYrr},
      {Op::ShiftLeftVariable, 8, 0, X86::VPSLLVQrr, X86::VPSLLVQYrr},
      {Op::ShiftRightVariable, 4, 0, X86::VPSRLVDrr, X86::VPSRLVDYrr},
      {Op::ShiftRightVariable, 8, 0, X86::VPSRLVQrr, X86::VPSRLVQYrr},
      {Op::PackSigned, 2, X86::PACKSSWBrr, X86::VPACKSSWBrr, X86::VPACKSSWBYrr},
      {Op::PackSigned, 4, X86::PACKSSDWrr, X86::VPACKSSDWrr, X86::VPACKSSDWYrr},
      {Op::PackUnsigned, 2, X86::PACKUSWBrr, X86::VPACKUSWBrr,
       X86::VPACKUSWBYrr},
      {Op::PackUnsigned, 4, X86::PACKUSDWrr, X86::VPACKUSDWrr,
       X86::VPACKUSDWYrr},
  };
  return Forms;
}

ByteMask ShuffleForm::mask(unsigned Imm) const {
  SmallVector<int, MaxBytes> Elements;
  Decode(Imm, Elements);
  // Elements of the second source are counted from the end of a register as
  // wide as the first one.
  const unsigned Size = Width / 8 / Elements.size();
  const unsigned NumPerSource = NumSources == 2 ? Width / 8 / Size : MaxBytes;
  ByteMask Result = {};
  for (auto [I, Element] : enumerate(Elements)) {
    assert(Element != SM_SentinelUndef && "all bytes are defined");
    for (unsigned Byte = 0; Byte != Size; ++Byte) {
      uint8_t &Source = Result[I * Size + Byte];
      if (Element == SM_SentinelZero) {
        Source = ZeroByte;
        continue;
      }
      bool IsSecond = unsigned(Element) >= NumPerSource;
      Source = Element % NumPerSource * Size + Byte;
      if (IsSecond != SwapSources)
        Source += FromRhs;
    }
  }
  return Result;
}

ArrayRef<ExtendLoad> extendLoads() {
#define EXTEND_LOAD(NAME, BYTES)                                               \
  {X86::PMOVZX##NAME##rm, X86::PMOVZX##NAME##rr, BYTES},                       \
      {X86::VPMOVZX##NAME##rm, X86::VPMOVZX##NAME##rr, BYTES},                 \
      {X86::PMOVSX##NAME##rm, X86::PMOVSX##NAME##rr, BYTES},                   \
      {X86::VPMOVSX##NAME##rm, X86::VPMOVSX##NAME##rr, BYTES}
#define EXTEND_LOAD_256(NAME, BYTES)                                           \
  {X86::VPMOVZX##NAME##Yrm, X86::VPMOVZX##NAME##Yrr, BYTES},                   \
      {X86::VPMOVSX##NAME##Yrm, X86::VPMOVSX##NAME##Yrr, BYTES}
#define EXTEND_LOAD_512(NAME, BYTES)                                           \
  {X86::VPMOVZX##NAME##Zrm, X86::VPMOVZX##NAME##Zrr, BYTES}, {                 \
    X86::VPMOVSX##NAME##Zrm, X86::VPMOVSX##NAME##Zrr, BYTES                    \
  }
  static constexpr ExtendLoad Forms[] = {
      EXTEND_LOAD(BW, 8),      EXTEND_LOAD(BD, 4),      EXTEND_LOAD(WD, 8),
      EXTEND_LOAD(WQ, 4),      EXTEND_LOAD(DQ, 8),      EXTEND_LOAD_256(BW, 16),
      EXTEND_LOAD_256(BD, 8),  EXTEND_LOAD_256(BQ, 4),  EXTEND_LOAD_256(WD, 16),
      EXTEND_LOAD_256(WQ, 8),  EXTEND_LOAD_256(DQ, 16), EXTEND_LOAD_512(BW, 32),
      EXTEND_LOAD_512(BD, 16), EXTEND_LOAD_512(BQ, 8),  EXTEND_LOAD_512(WD, 32),
      EXTEND_LOAD_512(WQ, 16), EXTEND_LOAD_512(DQ, 32)};
#undef EXTEND_LOAD
#undef EXTEND_LOAD_256
#undef EXTEND_LOAD_512
  return Forms;
}

const ExtendLoad *findExtendLoad(unsigned Opcode) {
  const auto *Form = find_if(
      extendLoads(), [&](const ExtendLoad &F) { return F.Memory == Opcode; });
  return Form == extendLoads().end() ? nullptr : Form;
}

const ShuffleForm *findShuffleForm(unsigned Opcode) {
  static const DenseMap<unsigned, const ShuffleForm *> Map = [] {
    DenseMap<unsigned, const ShuffleForm *> Map;
    for (const ShuffleForm &Form : shuffleForms())
      Map[Form.Opcode] = &Form;
    return Map;
  }();
  return Map.lookup(Opcode);
}

bool isAvailable(const ShuffleForm &Form, const X86Subtarget &ST) {
  switch (Form.Needs) {
  case Isa::SSE2:
    return ST.hasSSE2() && !ST.hasAVX();
  case Isa::SSE3:
    return ST.hasSSE3() && !ST.hasAVX();
  case Isa::SSSE3:
    return ST.hasSSSE3() && !ST.hasAVX();
  case Isa::SSE41:
    return ST.hasSSE41() && !ST.hasAVX();
  case Isa::AVX:
    return ST.hasAVX();
  case Isa::AVX2:
    return ST.hasAVX2();
  case Isa::AVX512:
    return usesEvex(ST);
  }
  llvm_unreachable("unknown instruction set");
}

// Going through all immediates once is simpler than computing the immediate
// for a mask, which would be different code for every instruction.
using ShuffleTable = DenseMap<Node, SmallVector<ShuffleChoice, 2>, NodeInfo>;
static const ShuffleTable &shuffleTable() {
  static const ShuffleTable Choices = [] {
    ShuffleTable Choices;
    for (auto [Index, Form] : enumerate(shuffleForms())) {
      for (unsigned Imm = 0; Imm != std::max<unsigned>(Form.NumImms, 1);
           ++Imm) {
        const ByteMask Mask = Form.mask(Imm);
        // An instruction with two sources can also use one value for both.
        for (NodeId Rhs = 0; Rhs != Form.NumSources; ++Rhs) {
          Node Key{Op::Shuffle, Form.Width, /*Lhs=*/0, Rhs};
          Key.Mask = Mask;
          normalizeShuffle(Key);
          ShuffleChoice Choice{static_cast<uint8_t>(Index),
                               static_cast<uint8_t>(Imm),
                               {false, false}};
          if (Key.Lhs != Key.Rhs) {
            Choice.UsesRhs[0] = Key.Rhs == 0;
            Choice.UsesRhs[1] = Key.Rhs == 1;
          }
          Key.Lhs = Key.Rhs = 0;
          SmallVectorImpl<ShuffleChoice> &Same = Choices[Key];
          if (Same.empty() || Same.back().Form != Index)
            Same.push_back(Choice);
        }
      }
    }
    return Choices;
  }();
  return Choices;
}

ArrayRef<ShuffleChoice> shuffleChoices(const Node &N) {
  Node Key{Op::Shuffle, N.Width, 0, 0};
  Key.Mask = N.Mask;
  const ShuffleTable &Choices = shuffleTable();
  auto It = Choices.find(Key);
  return It == Choices.end() ? ArrayRef<ShuffleChoice>() : It->second;
}

SmallVector<Node, 0> allShuffles() {
  SmallVector<Node, 0> Result;
  for (const auto &Entry : shuffleTable())
    Result.push_back(Entry.first);
  // The order of the table depends on hashes.
  sort(Result, [](const Node &A, const Node &B) {
    return std::tie(A.Width, A.Mask) < std::tie(B.Width, B.Mask);
  });
  return Result;
}

} // namespace superopt
