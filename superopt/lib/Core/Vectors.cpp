#include "Vectors.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/MathExtras.h"
#include <cstring>

using namespace llvm;

namespace superopt {

namespace {

template <typename T> T load(const uint8_t *From) {
  T Result;
  std::memcpy(&Result, From, sizeof(T));
  return Result;
}
template <typename T> void store(uint8_t *To, T Value) {
  std::memcpy(To, &Value, sizeof(T));
}

template <typename T> constexpr unsigned NumBits = sizeof(T) * 8;
template <typename T> constexpr T AllOnes = T(~T(0));
template <typename T> constexpr T SignBit = T(T(1) << (NumBits<T> - 1));

/// Calls \p F with a zero of the unsigned type with \p ElementBytes bytes.
template <typename Function>
auto withElement(unsigned ElementBytes, Function F) {
  switch (ElementBytes) {
  case 1:
    return F(uint8_t(0));
  case 2:
    return F(uint16_t(0));
  case 4:
    return F(uint32_t(0));
  case 8:
    return F(uint64_t(0));
  }
  llvm_unreachable("no such element");
}

// These loops are simple enough for the compiler to use vectors.
template <typename T, typename Function>
void forEach(const uint8_t *L, const uint8_t *R, uint8_t *Out, unsigned Bytes,
             Function F) {
  for (unsigned I = 0; I != Bytes; I += sizeof(T))
    store<T>(Out + I, F(load<T>(L + I), load<T>(R + I)));
}

uint16_t maddBytes(uint16_t L, uint16_t R) {
  const int32_t Sum =
      int32_t(L & 0xff) * int8_t(R & 0xff) + int32_t(L >> 8) * int8_t(R >> 8);
  return uint16_t(std::clamp<int32_t>(Sum, INT16_MIN, INT16_MAX));
}
uint32_t maddWords(uint32_t L, uint32_t R) {
  return uint32_t(int32_t(int16_t(L)) * int16_t(R)) +
         uint32_t(int32_t(int16_t(L >> 16)) * int16_t(R >> 16));
}

bool isLeft(Op O) { return O == Op::ShiftLeft || O == Op::ShiftLeftVariable; }

template <typename T>
bool applyElements(const Node &N, const uint8_t *L, const uint8_t *R,
                   uint8_t *Out, unsigned Bytes) {
  using Signed = std::make_signed_t<T>;
  auto Run = [&](auto F) {
    forEach<T>(L, R, Out, Bytes, F);
    return true;
  };
  constexpr unsigned Bits = NumBits<T>;
  const unsigned Amount = N.Amount;
  switch (N.Opcode) {
  case Op::ShiftLeft:
    return Run([=](T A, T) { return T(A << Amount); });
  case Op::ShiftRight:
    return Run([=](T A, T) { return T(A >> Amount); });
  case Op::ShiftRightSigned:
    return Run([=](T A, T) { return T(Signed(A) >> Amount); });
  case Op::RotateLeft:
    return Run([=](T A, T) { return llvm::rotl(A, Amount); });
  case Op::Add:
    return Run([](T A, T B) { return T(A + B); });
  case Op::Subtract:
    return Run([](T A, T B) { return T(A - B); });
  case Op::CompareEqual:
    return Run([](T A, T B) { return A == B ? AllOnes<T> : T(0); });
  case Op::CompareGreater:
    return Run(
        [](T A, T B) { return Signed(A) > Signed(B) ? AllOnes<T> : T(0); });
  case Op::CompareGreaterUnsigned:
    return Run([](T A, T B) { return A > B ? AllOnes<T> : T(0); });
  case Op::MinUnsigned:
    return Run([](T A, T B) { return A < B ? A : B; });
  case Op::MaxUnsigned:
    return Run([](T A, T B) { return A < B ? B : A; });
  case Op::MinSigned:
    return Run([](T A, T B) { return Signed(A) < Signed(B) ? A : B; });
  case Op::MaxSigned:
    return Run([](T A, T B) { return Signed(A) < Signed(B) ? B : A; });
  case Op::Average: // without the carry: the sum of the halves, rounded up
    return Run([](T A, T B) { return T((A | B) - (T(A ^ B) >> 1)); });
  case Op::AddSaturated:
    return Run([](T A, T B) {
      const T Sum = T(A + B);
      return Sum < A ? AllOnes<T> : Sum;
    });
  case Op::SubtractSaturated:
    return Run([](T A, T B) { return A > B ? T(A - B) : T(0); });
  case Op::AddSaturatedSigned:
  case Op::SubtractSaturatedSigned:
    if constexpr (Bits <= 16) {
      using Limits = std::numeric_limits<Signed>;
      if (N.Opcode == Op::AddSaturatedSigned)
        return Run([](T A, T B) {
          return T(std::clamp<int>(Signed(A) + Signed(B), Limits::min(),
                                   Limits::max()));
        });
      return Run([](T A, T B) {
        return T(std::clamp<int>(Signed(A) - Signed(B), Limits::min(),
                                 Limits::max()));
      });
    }
    return false;
  case Op::Absolute:
    return Run([](T A, T) { return A & SignBit<T> ? T(T(0) - A) : A; });
  case Op::ShiftLeftVariable:
    return Run([](T A, T B) { return B < Bits ? T(A << (B % Bits)) : T(0); });
  case Op::ShiftRightVariable:
    return Run([](T A, T B) { return B < Bits ? T(A >> (B % Bits)) : T(0); });
  default:
    return false;
  }
}

/// Moves bytes within registers. \p Source says where from, as in a ByteMask.
template <typename Function>
void applyBytes(unsigned Register, const uint8_t *L, const uint8_t *R,
                uint8_t *Out, unsigned Bytes, Function Source) {
  for (unsigned First = 0; First != Bytes; First += Register)
    for (unsigned I = 0; I != Register; ++I) {
      const unsigned From = Source(First, I);
      Out[First + I] = From == ZeroByte ? 0
                       : From < FromRhs ? L[First + From]
                                        : R[First + From - FromRhs];
    }
}

/// Where byte \p I of a register with these \p Positions comes from.
unsigned positionSource(const Node &N, const uint8_t *Positions, unsigned I) {
  if (N.Opcode != Op::ShuffleBytes) {
    const unsigned Size = N.ElementBytes, Number = N.Width / 8 / Size;
    const unsigned Position = Positions[I / Size * Size];
    return Position % Number * Size + I % Size +
           (N.Opcode == Op::PermuteTwo && Position & Number ? FromRhs : 0);
  }
  return Positions[I] & 0x80 ? unsigned(ZeroByte)
                             : I / 16 * 16 + Positions[I] % 16;
}

/// Calls \p F with zeros of the unsigned types of the operands and the result
/// of the pack \p N.
template <typename Function> auto withPack(const Node &N, Function F) {
  return N.ElementBytes == 2 ? F(uint16_t(0), uint8_t(0))
                             : F(uint32_t(0), uint16_t(0));
}

/// The number \p X in half the size, as the pack \p N does it.
template <typename H, typename T> H saturate(const Node &N, T X) {
  using Limits = std::numeric_limits<std::make_signed_t<H>>;
  const bool IsSigned = N.Opcode == Op::PackSigned;
  const int64_t Low = IsSigned ? Limits::min() : 0;
  const int64_t High = IsSigned ? int64_t(Limits::max()) : AllOnes<H>;
  return H(std::clamp<int64_t>(std::make_signed_t<T>(X), Low, High));
}

} // namespace

void applyOperation(const Node &N, ArrayRef<const uint8_t *> Operands,
                    uint8_t *Out, unsigned Bytes) {
  const uint8_t *L = Operands[0], *R = Operands[Operands.size() > 1];
  const unsigned Register = N.Width / 8;
  switch (N.Opcode) {
  case Op::And:
    return forEach<uint64_t>(L, R, Out, Bytes,
                             [](uint64_t A, uint64_t B) { return A & B; });
  case Op::Or:
    return forEach<uint64_t>(L, R, Out, Bytes,
                             [](uint64_t A, uint64_t B) { return A | B; });
  case Op::Xor:
    return forEach<uint64_t>(L, R, Out, Bytes,
                             [](uint64_t A, uint64_t B) { return A ^ B; });
  case Op::AndN:
    return forEach<uint64_t>(L, R, Out, Bytes,
                             [](uint64_t A, uint64_t B) { return ~A & B; });
  case Op::SumOfDifferences:
    return forEach<uint64_t>(L, R, Out, Bytes, [](uint64_t A, uint64_t B) {
      uint64_t Sum = 0;
      for (unsigned I = 0; I != 64; I += 8)
        Sum += std::abs(int(A >> I & 0xff) - int(B >> I & 0xff));
      return Sum;
    });
  case Op::MultiplyLow:
    if (N.ElementBytes == 4)
      return forEach<uint32_t>(L, R, Out, Bytes,
                               [](uint32_t A, uint32_t B) { return A * B; });
    return forEach<uint16_t>(L, R, Out, Bytes, [](uint16_t A, uint16_t B) {
      return uint16_t(uint32_t(A) * B);
    });
  case Op::MultiplyHigh:
    return forEach<uint16_t>(L, R, Out, Bytes, [](uint16_t A, uint16_t B) {
      return uint16_t(uint32_t(A) * B >> 16);
    });
  case Op::MultiplyHighSigned:
    return forEach<uint16_t>(L, R, Out, Bytes, [](uint16_t A, uint16_t B) {
      return uint16_t(int32_t(int16_t(A)) * int16_t(B) >> 16);
    });
  case Op::MultiplyAddWords:
    return forEach<uint32_t>(L, R, Out, Bytes, maddWords);
  case Op::MultiplyAddBytes:
    return forEach<uint16_t>(L, R, Out, Bytes, maddBytes);
  case Op::MultiplyHalves:
    return forEach<uint64_t>(L, R, Out, Bytes, [](uint64_t A, uint64_t B) {
      return (A & 0xffffffff) * (B & 0xffffffff);
    });
  case Op::PackSigned:
  case Op::PackUnsigned:
    return withPack(N, [&](auto Whole, auto Half) {
      using T = decltype(Whole);
      using H = decltype(Half);
      for (unsigned First = 0; First != Bytes; First += Register)
        for (unsigned I = 0; I != Register / sizeof(H); ++I) {
          const PackedElement From = packedElement(N, I);
          const uint8_t *Operand = (From.IsRhs ? R : L) + First;
          store<H>(Out + First + I * sizeof(H),
                   saturate<H>(N, load<T>(Operand + From.Number * sizeof(T))));
        }
    });
  case Op::SignExtend: // only as a part of a window
    std::memset(Out, 0, Bytes);
    for (unsigned First = 0; First != Bytes; First += Register)
      for (unsigned I = 0; I != N.Width; ++I) {
        const unsigned From = signExtendSource(N, I);
        Out[First + I / 8] |= (L[First + From / 8] >> From % 8 & 1) << I % 8;
      }
    return;
  case Op::Blend:
    return withElement(N.ElementBytes, [&](auto Zero) {
      using T = decltype(Zero);
      for (unsigned I = 0; I != Bytes; I += sizeof(T))
        store<T>(Out + I, load<T>(Operands[2] + I) & SignBit<T>
                              ? load<T>(R + I)
                              : load<T>(L + I));
    });
  case Op::Shuffle:
    return applyBytes(Register, L, R, Out, Bytes,
                      [&](unsigned, unsigned I) { return N.Mask[I]; });
  case Op::Ternary:
    for (unsigned I = 0; I != Bytes; I += 8)
      store<uint64_t>(Out + I, evalTernary(N.Amount, load<uint64_t>(L + I),
                                           load<uint64_t>(R + I),
                                           load<uint64_t>(Operands[2] + I)));
    return;
  case Op::ShuffleBytes:
  case Op::PermuteElements:
  case Op::PermuteTwo:
    return applyBytes(Register, L, Operands.back(), Out, Bytes,
                      [&](unsigned First, unsigned I) {
                        return positionSource(N, R + First, I);
                      });
  default: {
    const bool IsDone = withElement(N.ElementBytes, [&](auto Zero) {
      return applyElements<decltype(Zero)>(N, L, R, Out, Bytes);
    });
    (void)IsDone;
    assert(IsDone && "not an operation on registers");
  }
  }
}

namespace {

/// What an operand has to be in one element.
template <typename T> struct Need {
  T Care = 0, Value = 0;
  bool IsImpossible = false;

  static Need known(T Value) { return {AllOnes<T>, Value, false}; }
  static Need impossible() { return {0, 0, true}; }
  static Need sign(bool IsSet) {
    return {SignBit<T>, IsSet ? SignBit<T> : T(0), false};
  }
};

/// The lowest bits of \p Care without a gap.
template <typename T> T lowBits(T Care) { return T(Care & ~T(Care + 1)); }

/// The inverse of an odd number.
uint64_t inverse(uint64_t Odd) {
  uint64_t Result = Odd; // right for 3 bits; every step doubles that
  for (unsigned I = 0; I != 5; ++I)
    Result *= 2 - Odd * Result;
  return Result;
}

/// The bits that all numbers from \p Low to \p High have in common.
template <typename T> Need<T> commonBits(uint64_t Low, uint64_t High) {
  if (Low > High || Low > AllOnes<T>)
    return Need<T>::impossible();
  High = std::min<uint64_t>(High, AllOnes<T>);
  const uint64_t Differ = Low ^ High;
  const T Care =
      Differ ? T(~maskTrailingOnes<uint64_t>(Log2_64(Differ) + 1)) : AllOnes<T>;
  return {Care, T(Low & Care), false};
}

/// How far \p From can be shifted to be \p Value where \p Care is set. Bit
/// NumBits is for all larger distances, which give zero.
template <typename T>
std::pair<uint64_t, bool> distances(bool IsLeftShift, T From, T Care, T Value) {
  uint64_t Result = 0;
  for (unsigned I = 0; I != NumBits<T>; ++I) {
    const T Shifted = IsLeftShift ? T(From << I) : T(From >> I);
    Result |= uint64_t(!((Shifted ^ Value) & Care)) << I;
  }
  return {Result, Value == 0};
}

/// Operand \p Slot of an operation on elements, if the other one is \p K. The
/// result has \p V where \p C is set.
template <typename T>
Need<T> invertElement(const Node &N, unsigned Slot, T K, T C, T V) {
  using Signed = std::make_signed_t<T>;
  using R = Need<T>;
  constexpr unsigned Bits = NumBits<T>;
  if (C == 0)
    return {};
  const bool IsLhs = Slot == 0, IsWhole = C == AllOnes<T>;
  switch (N.Opcode) {
  case Op::Add:
  case Op::Subtract: {
    // The other bits depend on carries.
    const T Low = lowBits(C);
    const T X = N.Opcode == Op::Add ? T(V - K) : IsLhs ? T(V + K) : T(K - V);
    return {Low, T(X & Low), false};
  }
  case Op::CompareEqual:
    if (V != 0 && V != C)
      return R::impossible();
    return V ? R::known(K) : R();
  case Op::CompareGreater: {
    if (V != 0 && V != C)
      return R::impossible();
    const Signed S = Signed(K), Min = Signed(SignBit<T>), Max = Signed(~Min);
    if (IsLhs) { // X > K
      if (V)
        return S == Max ? R::impossible() : S >= -1 ? R::sign(false) : R();
      return S == Min ? R::known(K) : S < 0 ? R::sign(true) : R();
    }
    if (V) // K > X
      return S == Min ? R::impossible() : S <= 0 ? R::sign(true) : R();
    return S == Max ? R::known(K) : S >= 0 ? R::sign(false) : R();
  }
  case Op::CompareGreaterUnsigned:
    if (V != 0 && V != C)
      return R::impossible();
    if (IsLhs) { // X > K
      if (V)
        return K == AllOnes<T>          ? R::impossible()
               : K >= T(SignBit<T> - 1) ? R::sign(true)
                                        : R();
      return K == 0 ? R::known(K) : K < SignBit<T> ? R::sign(false) : R();
    }
    if (V) // K > X
      return K == 0 ? R::impossible() : K <= SignBit<T> ? R::sign(false) : R();
    return K == AllOnes<T>   ? R::known(K)
           : K >= SignBit<T> ? R::sign(true)
                             : R();
  case Op::MinUnsigned:
    if (!IsWhole)
      return {};
    return V > K ? R::impossible() : V < K ? R::known(V) : R();
  case Op::MaxUnsigned:
    if (!IsWhole)
      return {};
    return V < K ? R::impossible() : V > K ? R::known(V) : R();
  case Op::MinSigned:
    if (!IsWhole)
      return {};
    return Signed(V) > Signed(K)   ? R::impossible()
           : Signed(V) < Signed(K) ? R::known(V)
                                   : R();
  case Op::MaxSigned:
    if (!IsWhole)
      return {};
    return Signed(V) < Signed(K)   ? R::impossible()
           : Signed(V) > Signed(K) ? R::known(V)
                                   : R();
  case Op::Average: {
    if (!IsWhole || Bits == 64)
      return {};
    // The sum is 2 * V or one less.
    const int64_t High = int64_t(2 * uint64_t(V)) - int64_t(K);
    if (High < 0)
      return R::impossible();
    return commonBits<T>(std::max<int64_t>(High - 1, 0), High);
  }
  case Op::AddSaturated:
    if (!IsWhole)
      return {};
    if (V < K)
      return R::impossible();
    return V != AllOnes<T> || K == 0 ? R::known(T(V - K)) : R();
  case Op::SubtractSaturated:
    if (!IsWhole)
      return {};
    if (IsLhs) {
      if (V == 0)
        return K == 0 ? R::known(0) : R();
      return T(V + K) < V ? R::impossible() : R::known(T(V + K));
    }
    if (V > K)
      return R::impossible();
    return V ? R::known(T(K - V)) : R();
  case Op::AddSaturatedSigned:
  case Op::SubtractSaturatedSigned: {
    if (!IsWhole || Bits > 16)
      return {};
    // The limits can come from any number behind them.
    const int64_t Low = Signed(SignBit<T>), High = -(Low + 1);
    const int64_t Result = Signed(V), Other = Signed(K);
    const int64_t X = N.Opcode == Op::AddSaturatedSigned ? Result - Other
                      : IsLhs                            ? Result + Other
                                                         : Other - Result;
    if (Result != Low && Result != High)
      return X < Low || X > High ? R::impossible() : R::known(T(X));
    const bool IsAbove =
        (Result == High) == (N.Opcode == Op::AddSaturatedSigned || IsLhs);
    if (IsAbove ? X > High : X < Low)
      return R::impossible();
    if (IsAbove ? X == High : X == Low)
      return R::known(T(X));
    return IsAbove ? (X >= 0 ? R::sign(false) : R())
                   : (X < 0 ? R::sign(true) : R());
  }
  case Op::Absolute: {
    if (IsWhole && V > SignBit<T>)
      return R::impossible();
    // x and -x are the same up to the lowest bit that is set.
    const T Low = lowBits(C), Known = V & Low;
    const T Same = Known ? T((Known ^ T(Known - 1)) & Low) : Low;
    return {Same, T(Known & Same), false};
  }
  case Op::ShiftLeft:
  case Op::ShiftRight:
  case Op::ShiftLeftVariable:
  case Op::ShiftRightVariable: {
    const bool Left = isLeft(N.Opcode);
    const T Distance = isShift(N.Opcode) ? T(N.Amount) : K;
    if (IsLhs) {
      if (Distance >= Bits)
        return V ? R::impossible() : R();
      const T Back = Left ? T(V >> Distance) : T(V << Distance);
      if ((Left ? T(Back << Distance) : T(Back >> Distance)) != V)
        return R::impossible();
      return {Left ? T(C >> Distance) : T(C << Distance), Back, false};
    }
    const auto [Possible, IsFar] = distances<T>(Left, K, C, V);
    if (!Possible && !IsFar)
      return R::impossible();
    if (IsFar || !isPowerOf2_64(Possible))
      return {};
    return R::known(T(Log2_64(Possible)));
  }
  case Op::RotateLeft:
    return {llvm::rotr(C, N.Amount), llvm::rotr(V, N.Amount), false};
  case Op::ShiftRightSigned: {
    // The sign is in the upper bits several times.
    const unsigned Distance = N.Amount;
    const T Upper = T(~T(AllOnes<T> >> Distance >> 1));
    const T Signs = V & Upper;
    if (Signs != 0 && Signs != (C & Upper))
      return R::impossible();
    const T Sign = C & Upper ? SignBit<T> : T(0);
    return {T((C << Distance) | Sign),
            T((V << Distance) | (Signs ? SignBit<T> : T(0))), false};
  }
  default:
    llvm_unreachable("not an operation on elements");
  }
}

/// The operand of a MultiplyLow.
template <typename T> Need<T> invertLow(T K, T C, T V) {
  if (C == 0)
    return {};
  if (K == 0)
    return V ? Need<T>::impossible() : Need<T>();
  const unsigned Zeros = countr_zero(K);
  if (V & maskTrailingOnes<uint64_t>(Zeros))
    return Need<T>::impossible();
  const T Low = lowBits(C) >> Zeros;
  return {Low, T((V >> Zeros) * inverse(K >> Zeros) & Low), false};
}

/// The operand of a SumOfDifferences.
Need<uint64_t> invertDifferences(uint64_t K, uint64_t C, uint64_t V) {
  if (V > 8 * 255)
    return Need<uint64_t>::impossible();
  return C == ~uint64_t(0) && V == 0 ? Need<uint64_t>::known(K)
                                     : Need<uint64_t>();
}

Need<uint16_t> invertProduct(Op O, uint16_t K, uint16_t C, uint16_t V) {
  using R = Need<uint16_t>;
  if (O == Op::MultiplyLow)
    return invertLow(K, C, V);
  if (C != 0xffff)
    return {};
  if (O == Op::MultiplyHigh) {
    if (K == 0)
      return V ? R::impossible() : R();
    return commonBits<uint16_t>(divideCeil(uint32_t(V) << 16, uint32_t(K)),
                                uint32_t(((uint64_t(V) + 1) * 65536 - 1) / K));
  }
  const int32_t Largest = (std::abs(int32_t(int16_t(K))) + 1) / 2;
  const int32_t Result = int16_t(V);
  return Result > Largest || Result < -Largest - 1 ? R::impossible() : R();
}

/// The operand of a MultiplyHalves. Its upper half never matters.
Need<uint64_t> invertHalves(uint64_t K, uint64_t C, uint64_t V) {
  using R = Need<uint64_t>;
  constexpr uint64_t Half = 0xffffffff;
  K &= Half;
  if (C == 0)
    return {};
  if (K == 0)
    return V ? R::impossible() : R();
  if (C == ~uint64_t(0))
    return V % K || V / K > Half ? R::impossible() : R{Half, V / K, false};
  const unsigned Zeros = countr_zero(K);
  if (V & maskTrailingOnes<uint64_t>(Zeros))
    return R::impossible();
  const uint64_t Low = lowBits(C) >> Zeros & Half;
  return {Low, (V >> Zeros) * inverse(K >> Zeros) & Low, false};
}

/// The operand of a sum of two products. It only is known if one of the other
/// factors is zero.
Need<uint32_t> invertSum(const Node &N, unsigned Slot, uint32_t K, uint32_t C,
                         uint32_t V) {
  using R = Need<uint32_t>;
  const bool IsWords = N.Opcode == Op::MultiplyAddWords;
  const unsigned Half = IsWords ? 16 : 8;
  if (C != (IsWords ? ~0u : 0xffffu))
    return {};
  const bool KnownIsUnsigned = !IsWords && Slot == 1;
  auto Factor = [&](unsigned I) -> int64_t {
    const uint32_t Bits = K >> I * Half & maskTrailingOnes<uint32_t>(Half);
    return KnownIsUnsigned ? int64_t(Bits) : SignExtend64(Bits, Half);
  };
  const int64_t Result = IsWords ? int64_t(int32_t(V)) : int64_t(int16_t(V));
  const int64_t K0 = Factor(0), K1 = Factor(1);
  const int64_t Largest = IsWords ? 32768 : 256;
  if (std::abs(Result) > (std::abs(K0) + std::abs(K1)) * Largest)
    return R::impossible();
  if ((K0 == 0) == (K1 == 0) || (!IsWords && std::abs(Result) >= 32767))
    return {};
  const int64_t Known = K0 ? K0 : K1;
  if (Result % Known)
    return R::impossible();
  const uint32_t Mask = maskTrailingOnes<uint32_t>(Half) << (K0 ? 0 : Half);
  return {Mask, uint32_t(Result / Known) << (K0 ? 0 : Half) & Mask, false};
}

/// Inverts one element after the other. Stops early if one is impossible.
template <typename T, typename Function>
bool invertAll(const uint8_t *Known, Wanted Result, uint8_t *Care,
               uint8_t *Value, unsigned Bytes, Function F) {
  for (unsigned I = 0; I != Bytes; I += sizeof(T)) {
    const Need<T> X = F(load<T>(Known + I), load<T>(Result.Care + I),
                        load<T>(Result.Value + I));
    if (X.IsImpossible)
      return false;
    store<T>(Care + I, X.Care);
    store<T>(Value + I, X.Value);
  }
  return true;
}

/// The same for bitwise operations, where nothing has to be looked at alone.
template <typename Function>
bool invertBits(const uint8_t *Known, Wanted Result, uint8_t *Care,
                uint8_t *Value, unsigned Bytes, Function F) {
  constexpr unsigned Step = 16;
  for (unsigned First = 0; First != Bytes; First += Step) {
    uint64_t Impossible = 0;
    for (unsigned I = First; I != First + Step; I += 8) {
      uint64_t C, V;
      Impossible |=
          F(load<uint64_t>(Known + I), load<uint64_t>(Result.Care + I),
            load<uint64_t>(Result.Value + I), C, V);
      store(Care + I, C);
      store(Value + I, V);
    }
    if (Impossible)
      return false;
  }
  return true;
}

/// Inverts an operation that moves bytes for the operand \p Slot.
template <typename Function>
bool invertBytes(unsigned Register, unsigned Slot, const uint8_t *Other,
                 Wanted Result, uint8_t *Care, uint8_t *Value, unsigned Bytes,
                 bool IsBoth, Function Source) {
  std::memset(Care, 0, Bytes);
  std::memset(Value, 0, Bytes);
  for (unsigned First = 0; First != Bytes; First += Register)
    for (unsigned I = 0; I != Register; ++I) {
      const uint8_t C = Result.Care[First + I], V = Result.Value[First + I];
      const unsigned From = Source(First, I);
      if (From == ZeroByte) {
        if (V)
          return false;
        continue;
      }
      if (!IsBoth && (From >= FromRhs) != (Slot == 1)) {
        if ((Other[First + From % FromRhs] ^ V) & C)
          return false;
        continue;
      }
      const unsigned To = First + From % FromRhs;
      if ((Value[To] ^ V) & Care[To] & C)
        return false;
      Care[To] |= C;
      Value[To] |= V;
    }
  return true;
}

/// The positions with which \p N takes \p Result from \p From, if there is only
/// one for an element.
bool invertPositions(const Node &N, const uint8_t *From, Wanted Result,
                     uint8_t *Care, uint8_t *Value, unsigned Bytes) {
  const unsigned Register = N.Width / 8;
  std::memset(Care, 0, Bytes);
  std::memset(Value, 0, Bytes);
  const bool IsPermute = N.Opcode == Op::PermuteElements;
  const unsigned Size = IsPermute ? 4 : 1, NumPositions = IsPermute ? 8 : 16;
  for (unsigned I = 0; I != Bytes; I += Size) {
    const unsigned Lane = IsPermute ? I / Register * Register : I / 16 * 16;
    uint32_t C = 0, V = 0;
    std::memcpy(&C, Result.Care + I, Size);
    std::memcpy(&V, Result.Value + I, Size);
    if (C == 0)
      continue;
    unsigned Possible = 0;
    for (unsigned Position = 0; Position != NumPositions; ++Position) {
      uint32_t X = 0;
      std::memcpy(&X, From + Lane + Position * Size, Size);
      Possible |= unsigned(!((X ^ V) & C)) << Position;
    }
    const bool CanBeZero = !IsPermute && V == 0;
    if (!Possible && !CanBeZero)
      return false;
    if (!Possible) {
      Care[I] = Value[I] = 0x80;
    } else if (!CanBeZero) {
      const bool IsKnown = isPowerOf2_32(Possible);
      Care[I] = (IsPermute ? 0 : 0x80) | (IsKnown ? NumPositions - 1 : 0);
      Value[I] = IsKnown ? Log2_32(Possible) : 0;
    }
  }
  return true;
}

/// Inverts a pack for the operand \p Slot.
bool invertPack(const Node &N, unsigned Slot, const uint8_t *Other,
                Wanted Result, uint8_t *Care, uint8_t *Value, unsigned Bytes) {
  const unsigned Register = N.Width / 8;
  const bool IsSigned = N.Opcode == Op::PackSigned;
  std::memset(Care, 0, Bytes);
  std::memset(Value, 0, Bytes);
  return withPack(N, [&](auto Whole, auto Half) {
    using T = decltype(Whole);
    using H = decltype(Half);
    using Signed = std::make_signed_t<H>;
    for (unsigned First = 0; First != Bytes; First += Register)
      for (unsigned I = 0; I != Register / sizeof(H); ++I) {
        const H C = load<H>(Result.Care + First + I * sizeof(H)),
                V = load<H>(Result.Value + First + I * sizeof(H));
        if (C == 0)
          continue;
        const PackedElement From = packedElement(N, I);
        const unsigned At = First + From.Number * sizeof(T);
        if (From.IsRhs != (Slot == 1)) {
          if ((saturate<H>(N, load<T>(Other + At)) ^ V) & C)
            return false;
          continue;
        }
        Need<T> X;
        if (IsSigned) {
          // The limits can come from any number behind them.
          const bool IsLimit = V == SignBit<H> || V == H(~SignBit<H>);
          if (C == AllOnes<H> && !IsLimit)
            X = Need<T>::known(T(Signed(V)));
          else if (C & SignBit<H>)
            X = Need<T>::sign(V & SignBit<H>);
        } else if (V != 0) { // zero can come from any negative number
          X = C == AllOnes<H> && V != AllOnes<H> ? Need<T>::known(T(V))
                                                 : Need<T>::sign(false);
        }
        store<T>(Care + At, X.Care);
        store<T>(Value + At, X.Value);
      }
    return true;
  });
}

} // namespace

bool invertOperation(const Node &N, unsigned Slot,
                     ArrayRef<const uint8_t *> Operands, Wanted Result,
                     uint8_t *Care, uint8_t *Value, unsigned Bytes) {
  const unsigned Register = N.Width / 8;
  // Operations with one operand ignore the other one.
  const uint8_t *Other = Operands[Slot == 0 && Operands.size() > 1];
  if (!Other)
    Other = Result.Value;
  switch (N.Opcode) {
  case Op::And:
    return invertBits(
        Other, Result, Care, Value, Bytes,
        [](uint64_t K, uint64_t C, uint64_t V, uint64_t &OutC, uint64_t &OutV) {
          OutC = C & K;
          OutV = V & K;
          return V & ~K;
        });
  case Op::Or:
    return invertBits(
        Other, Result, Care, Value, Bytes,
        [](uint64_t K, uint64_t C, uint64_t V, uint64_t &OutC, uint64_t &OutV) {
          OutC = C & ~K;
          OutV = V & ~K;
          return C & K & ~V;
        });
  case Op::Xor:
    return invertBits(
        Other, Result, Care, Value, Bytes,
        [](uint64_t K, uint64_t C, uint64_t V, uint64_t &OutC, uint64_t &OutV) {
          OutC = C;
          OutV = (V ^ K) & C;
          return uint64_t(0);
        });
  case Op::AndN:
    if (Slot == 0)
      return invertBits(Other, Result, Care, Value, Bytes,
                        [](uint64_t K, uint64_t C, uint64_t V, uint64_t &OutC,
                           uint64_t &OutV) {
                          OutC = C & K;
                          OutV = ~V & C & K;
                          return V & ~K;
                        });
    return invertBits(
        Other, Result, Care, Value, Bytes,
        [](uint64_t K, uint64_t C, uint64_t V, uint64_t &OutC, uint64_t &OutV) {
          OutC = C & ~K;
          OutV = V & ~K;
          return V & K;
        });
  case Op::SumOfDifferences:
    return invertAll<uint64_t>(Other, Result, Care, Value, Bytes,
                               invertDifferences);
  case Op::MultiplyLow:
    if (N.ElementBytes == 4)
      return invertAll<uint32_t>(Other, Result, Care, Value, Bytes,
                                 invertLow<uint32_t>);
    [[fallthrough]];
  case Op::MultiplyHigh:
  case Op::MultiplyHighSigned:
    return invertAll<uint16_t>(Other, Result, Care, Value, Bytes,
                               [&](uint16_t K, uint16_t C, uint16_t V) {
                                 return invertProduct(N.Opcode, K, C, V);
                               });
  case Op::MultiplyHalves:
    return invertAll<uint64_t>(Other, Result, Care, Value, Bytes, invertHalves);
  case Op::MultiplyAddWords:
    return invertAll<uint32_t>(Other, Result, Care, Value, Bytes,
                               [&](uint32_t K, uint32_t C, uint32_t V) {
                                 return invertSum(N, Slot, K, C, V);
                               });
  case Op::MultiplyAddBytes:
    return invertAll<uint16_t>(
        Other, Result, Care, Value, Bytes,
        [&](uint16_t K, uint16_t C, uint16_t V) -> Need<uint16_t> {
          const Need<uint32_t> X = invertSum(N, Slot, K, C, V);
          return {uint16_t(X.Care), uint16_t(X.Value), X.IsImpossible};
        });
  case Op::PackSigned:
  case Op::PackUnsigned:
    return invertPack(N, Slot, Other, Result, Care, Value, Bytes);
  case Op::Blend:
    return withElement(N.ElementBytes, [&](auto Zero) {
      using T = decltype(Zero);
      for (unsigned I = 0; I != Bytes; I += sizeof(T)) {
        const T C = load<T>(Result.Care + I), V = load<T>(Result.Value + I);
        auto Fits = [&](unsigned Operand) {
          return !((load<T>(Operands[Operand] + I) ^ V) & C);
        };
        Need<T> X;
        if (Slot == 2) {
          const bool IfClear = Fits(0), IfSet = Fits(1);
          if (!IfClear && !IfSet)
            return false;
          if (IfClear != IfSet)
            X = Need<T>::sign(IfSet);
        } else if (bool(load<T>(Operands[2] + I) & SignBit<T>) == (Slot == 1)) {
          X = {C, V, false};
        } else if (!Fits(1 - Slot)) {
          return false;
        }
        store<T>(Care + I, X.Care);
        store<T>(Value + I, X.Value);
      }
      return true;
    });
  case Op::Shuffle:
    return invertBytes(Register, Slot, Other, Result, Care, Value, Bytes,
                       /*IsBoth=*/N.Lhs == N.Rhs,
                       [&](unsigned, unsigned I) { return N.Mask[I]; });
  case Op::ShuffleBytes:
  case Op::PermuteElements:
    if (Slot == 1)
      return invertPositions(N, Other, Result, Care, Value, Bytes);
    return invertBytes(Register, Slot, Other, Result, Care, Value, Bytes,
                       /*IsBoth=*/true, [&](unsigned First, unsigned I) {
                         return positionSource(N, Other + First, I);
                       });
  default:
    return withElement(N.ElementBytes, [&](auto Zero) {
      using T = decltype(Zero);
      return invertAll<T>(
          Other, Result, Care, Value, Bytes,
          [&](T K, T C, T V) { return invertElement<T>(N, Slot, K, C, V); });
    });
  }
}

// Constants.

namespace {

/// What an operation does with one element that we know, if the other one is an
/// unknown constant.
struct Observation {
  uint64_t Known, Care, Value;
};

/// Powers of two that make a product move bits, if nothing else is known.
void guessPowers(SmallVectorImpl<uint64_t> &Out) {
  for (unsigned I = 0; I != 16; ++I)
    Out.push_back(uint64_t(1) << I);
}

/// Adds a few numbers from \p Low to \p High, powers of two first.
void guessBetween(int64_t Low, int64_t High, SmallVectorImpl<uint64_t> &Out) {
  if (Low > High)
    return;
  if (High > 0 && PowerOf2Ceil(std::max<int64_t>(Low, 1)) <= uint64_t(High))
    Out.push_back(PowerOf2Ceil(std::max<int64_t>(Low, 1)));
  Out.push_back(Low);
  if (High != Low)
    Out.push_back(High);
}

/// A factor for the low half of a product.
template <typename T>
void guessLowFactor(ArrayRef<Observation> Seen,
                    SmallVectorImpl<uint64_t> &Out) {
  // The factor that says most about the other one has the fewest zeros.
  const Observation *Best = nullptr;
  unsigned Known = 0;
  for (const Observation &S : Seen) {
    if (S.Known == 0)
      continue;
    const unsigned Zeros = countr_zero(S.Known), Low = countr_one(T(S.Care));
    if (Low > Zeros && Low - Zeros > Known) {
      Known = Low - Zeros;
      Best = &S;
    }
  }
  if (!Best)
    return guessPowers(Out);
  const Need<T> X = invertLow<T>(Best->Known, Best->Care, Best->Value);
  if (X.IsImpossible)
    return;
  Out.push_back(X.Value);
  if (Known != NumBits<T>) // a sign, if there is one
    Out.push_back(T(X.Value | ~X.Care));
}

/// The other operand of a saturated sum or difference of signed numbers.
void guessSignedLimit(const Node &N, bool KnownIsLhs,
                      ArrayRef<Observation> Seen,
                      SmallVectorImpl<uint64_t> &Out) {
  const unsigned Size = N.ElementBytes * 8;
  const int64_t Min = minIntN(Size), Max = maxIntN(Size);
  const bool IsSum = N.Opcode == Op::AddSaturatedSigned;
  const bool IsSubtracted = !IsSum && KnownIsLhs; // the constant
  int64_t Low = Min, High = Max;
  for (const Observation &O : Seen) {
    const int64_t X = SignExtend64(O.Known, Size);
    // For which constant the result is exactly this number.
    auto For = [&](int64_t Result) {
      return IsSubtracted ? X - Result : IsSum ? Result - X : Result + X;
    };
    auto AtLeast = [&](int64_t Result) {
      if (IsSubtracted)
        High = std::min(High, For(Result));
      else
        Low = std::max(Low, For(Result));
    };
    auto AtMost = [&](int64_t Result) {
      if (IsSubtracted)
        Low = std::max(Low, For(Result));
      else
        High = std::min(High, For(Result));
    };
    if (O.Care == maskTrailingOnes<uint64_t>(Size)) {
      const int64_t Result = SignExtend64(O.Value, Size);
      if (Result != Min)
        AtLeast(Result);
      if (Result != Max)
        AtMost(Result);
    } else if (O.Care >> (Size - 1) & 1) {
      if (O.Value >> (Size - 1) & 1)
        AtMost(-1);
      else
        AtLeast(0);
    }
  }
  guessBetween(Low, High, Out);
}

void guessFactor(Op O, ArrayRef<Observation> Seen,
                 SmallVectorImpl<uint64_t> &Out) {
  if (O == Op::MultiplyLow)
    return guessLowFactor<uint16_t>(Seen, Out);
  const bool IsSigned = O == Op::MultiplyHighSigned;
  int64_t Low = IsSigned ? INT16_MIN : 0, High = IsSigned ? INT16_MAX : 65535;
  bool IsAny = true;
  for (const Observation &S : Seen) {
    if (S.Care != 0xffff)
      continue;
    const int64_t X = IsSigned ? int16_t(S.Known) : int64_t(S.Known);
    const int64_t V = IsSigned ? int16_t(S.Value) : int64_t(S.Value);
    if (X == 0) {
      if (V)
        return;
      continue;
    }
    // V * 65536 <= X * Factor <= V * 65536 + 65535
    int64_t First = V * 65536, Last = First + 65535;
    if (X < 0)
      std::swap(First, Last);
    Low = std::max(Low, divideCeilSigned(First, X));
    High = std::min(High, divideFloorSigned(Last, X));
    IsAny = false;
    if (Low > High)
      return;
  }
  return IsAny ? guessPowers(Out) : guessBetween(Low, High, Out);
}

/// Two factors for a sum of two products.
void guessFactors(Op O, bool KnownIsLhs, ArrayRef<Observation> Seen,
                  SmallVectorImpl<uint64_t> &Out) {
  const bool IsWords = O == Op::MultiplyAddWords;
  const unsigned Half = IsWords ? 16 : 8;
  const uint64_t Mask = maskTrailingOnes<uint64_t>(Half);
  struct Equation {
    int64_t X0, X1, V;
  };
  SmallVector<Equation, 8> Equations;
  for (const Observation &S : Seen) {
    if (S.Care != maskTrailingOnes<uint64_t>(2 * Half))
      continue;
    auto Part = [&](unsigned I) -> int64_t {
      const uint64_t Bits = S.Known >> I * Half & Mask;
      return !IsWords && KnownIsLhs ? int64_t(Bits) : SignExtend64(Bits, Half);
    };
    const int64_t V = SignExtend64(S.Value, 2 * Half);
    if (!IsWords && (V == INT16_MAX || V == INT16_MIN))
      continue;
    if (Part(0) == 0 && Part(1) == 0) {
      if (V)
        return;
      continue;
    }
    Equations.push_back({Part(0), Part(1), V});
    if (Equations.size() == 8)
      break;
  }
  auto Add = [&](int64_t K0, int64_t K1) {
    Out.push_back((uint64_t(K0) & Mask) | (uint64_t(K1) & Mask) << Half);
  };
  for (unsigned I = 1; I < Equations.size(); ++I) {
    const Equation &A = Equations[0], &B = Equations[I];
    const int64_t Determinant = A.X0 * B.X1 - A.X1 * B.X0;
    if (Determinant == 0)
      continue;
    const int64_t K0 = A.V * B.X1 - A.X1 * B.V, K1 = A.X0 * B.V - A.V * B.X0;
    if (K0 % Determinant == 0 && K1 % Determinant == 0)
      Add(K0 / Determinant, K1 / Determinant);
    return;
  }
  // Both parts depend on each other, or one of them is always zero.
  if (Equations.empty())
    return;
  const Equation &A = Equations[0];
  if (A.X0 && A.V % A.X0 == 0)
    Add(A.V / A.X0, 0);
  if (A.X1 && A.V % A.X1 == 0)
    Add(0, A.V / A.X1);
}

/// Constants for one element that may explain what we have seen. Wrong ones
/// cost little, because they are tried on all samples.
void guess(const Node &N, bool IsLhs, ArrayRef<Observation> Seen,
           SmallVectorImpl<uint64_t> &Out) {
  if (N.Opcode == Op::MultiplyAddWords || N.Opcode == Op::MultiplyAddBytes)
    return guessFactors(N.Opcode, IsLhs, Seen, Out);
  if (isSignedSaturated(N.Opcode))
    return guessSignedLimit(N, IsLhs, Seen, Out);
  if (N.Opcode == Op::MultiplyLow && N.ElementBytes == 4)
    return guessLowFactor<uint32_t>(Seen, Out);
  if (N.Opcode == Op::SumOfDifferences)
    return Out.push_back(0); // the sum of the bytes
  if (N.Opcode == Op::MultiplyHalves) {
    Need<uint64_t> Best; // what says most about the constant
    for (const Observation &S : Seen) {
      const Need<uint64_t> X = invertHalves(S.Known, S.Care, S.Value);
      if (X.IsImpossible)
        return;
      if (X.Care > Best.Care)
        Best = X;
    }
    Out.push_back(Best.Value);
    return;
  }
  if (isMultiply(N.Opcode))
    return guessFactor(N.Opcode, Seen, Out);

  const unsigned Size = N.ElementBytes * 8;
  const uint64_t Mask = maskTrailingOnes<uint64_t>(Size);
  const uint64_t Half = uint64_t(1) << (Size - 1);
  if (isShift(N.Opcode) || isVariableShift(N.Opcode)) {
    const bool Left = isLeft(N.Opcode);
    if (IsLhs) {
      uint64_t Possible = Mask; // one bit for every distance
      bool CanBeFar = isVariableShift(N.Opcode), IsAny = true;
      for (const Observation &S : Seen) {
        if (!S.Care)
          continue;
        IsAny = false;
        uint64_t Now = 0;
        for (uint64_t Rest = Possible; Rest; Rest &= Rest - 1) {
          const unsigned I = countr_zero(Rest);
          const uint64_t X = N.Opcode == Op::ShiftRightSigned
                                 ? uint64_t(SignExtend64(S.Known, Size) >> I)
                             : Left ? S.Known << I
                                    : S.Known >> I;
          Now |= uint64_t(!((X ^ S.Value) & S.Care)) << I;
        }
        Possible = Now;
        CanBeFar &= S.Value == 0;
        if (!Possible && !CanBeFar)
          return;
      }
      if (Possible && !IsAny)
        Out.push_back(countr_zero(Possible));
      else if (CanBeFar && !IsAny)
        Out.push_back(Mask);
      return;
    }
    uint64_t Result = 0; // bits that have to be set
    for (const Observation &S : Seen)
      if (S.Known < Size)
        Result |= (Left ? S.Value >> S.Known : S.Value << S.Known) & Mask;
    Out.push_back(Result);
    return;
  }

  const bool Compares = isCompare(N.Opcode);
  // Signed numbers in the order of unsigned ones.
  const uint64_t Flip =
      N.Opcode == Op::CompareGreater || isSignedMinMax(N.Opcode) ? Half : 0;

  // The smallest and largest known element, by whether the sign of the result
  // is set. If the sign depends on a limit, the constant follows from them.
  struct {
    uint64_t Min = ~uint64_t(0), Max = 0;
    bool IsEmpty = true;
  } Range[2], Whole;
  auto Extend = [](auto &R, uint64_t Element) {
    R.Min = std::min(R.Min, Element);
    R.Max = std::max(R.Max, Element);
    R.IsEmpty = false;
  };
  const Observation *Inexact = nullptr; // where the result is not extreme
  for (const Observation &O : Seen) {
    // All bits of a comparison are the same.
    const uint64_t Deciding = Compares ? O.Care : O.Care & Half;
    if (Deciding)
      Extend(Range[(O.Value & Deciding) != 0], O.Known ^ Flip);
    if (O.Care != Mask)
      continue;
    Extend(Whole, O.Known ^ Flip);
    const uint64_t Limit = N.Opcode == Op::AddSaturated        ? Mask
                           : N.Opcode == Op::SubtractSaturated ? 0
                                                               : O.Known;
    if (O.Value != Limit || isArithmetic(N.Opcode))
      Inexact = &O;
  }
  const auto &[IfClear, IfSet] = Range;
  // One guess for each side of the limit: the exact one is in between.
  auto Limits = [&](const auto &Below, uint64_t FromBelow, const auto &Above,
                    uint64_t FromAbove) {
    if (!Above.IsEmpty)
      Out.push_back(FromAbove);
    if (!Below.IsEmpty)
      Out.push_back(FromBelow);
  };

  switch (N.Opcode) {
  case Op::Add:
    if (Inexact)
      return Out.push_back(Inexact->Value - Inexact->Known);
    Limits(IfClear, Half - IfClear.Max - 1, IfSet, Half - IfSet.Min);
    Limits(IfSet, -IfSet.Max - 1, IfClear, -IfClear.Min);
    return;
  case Op::Subtract:
    if (Inexact)
      return Out.push_back(IsLhs ? Inexact->Known - Inexact->Value
                                 : Inexact->Value + Inexact->Known);
    if (IsLhs) {
      Limits(IfClear, IfClear.Max + 1 - Half, IfSet, IfSet.Min - Half);
      Limits(IfSet, IfSet.Max + 1, IfClear, IfClear.Min);
    } else {
      Limits(IfSet, IfSet.Max + Half, IfClear, IfClear.Min + Half - 1);
      Limits(IfClear, IfClear.Max, IfSet, IfSet.Min - 1);
    }
    return;
  case Op::CompareEqual:
    if (!IfSet.IsEmpty)
      return Out.push_back(IfSet.Min);
    // It is never true, so take a number that did not show up.
    for (uint64_t Number = 0; Number <= std::min<uint64_t>(Mask, 64); ++Number)
      if (none_of(Seen, [&](const Observation &O) {
            return O.Care && O.Known == Number;
          }))
        return Out.push_back(Number);
    return;
  case Op::CompareGreater:
  case Op::CompareGreaterUnsigned:
    // If it is never true, the limit is probably as far away as possible.
    if (IfSet.IsEmpty && !IfClear.IsEmpty)
      Out.push_back((IsLhs ? Mask : 0) ^ Flip);
    if (IsLhs)
      Limits(IfClear, IfClear.Max ^ Flip, IfSet, (IfSet.Min - 1) ^ Flip);
    else
      Limits(IfSet, (IfSet.Max + 1) ^ Flip, IfClear, IfClear.Min ^ Flip);
    return;
  case Op::MinUnsigned:
  case Op::MaxUnsigned:
  case Op::MinSigned:
  case Op::MaxSigned: {
    const bool IsMin = N.Opcode == Op::MinUnsigned || N.Opcode == Op::MinSigned;
    if (Inexact)
      Out.push_back(Inexact->Value);
    else if (!Whole.IsEmpty)
      Out.push_back((IsMin ? Whole.Max : Whole.Min) ^ Flip);
    return;
  }
  case Op::Average: {
    // Every result leaves two numbers.
    int64_t Low = 0, High = Mask;
    for (const Observation &O : Seen)
      if (O.Care == Mask) {
        const int64_t Last = int64_t(2 * O.Value) - int64_t(O.Known);
        Low = std::max(Low, Last - 1);
        High = std::min(High, Last);
      }
    if (Whole.IsEmpty)
      return Limits(IfClear, Mask - 1 - IfClear.Max, IfSet, Mask - IfSet.Min);
    for (int64_t Number = Low; Number <= High && Number <= Low + 1; ++Number)
      Out.push_back(Number);
    return;
  }
  case Op::AddSaturated:
    if (Inexact)
      return Out.push_back(Inexact->Value - Inexact->Known);
    if (!Whole.IsEmpty)
      return Out.push_back(Mask - Whole.Min);
    return Limits(IfClear, Half - IfClear.Max - 1, IfSet, Half - IfSet.Min);
  case Op::SubtractSaturated:
    if (Inexact)
      return Out.push_back(IsLhs ? Inexact->Known - Inexact->Value
                                 : Inexact->Value + Inexact->Known);
    if (!Whole.IsEmpty)
      return Out.push_back(IsLhs ? Whole.Max : Whole.Min);
    if (IsLhs)
      return Limits(IfClear, IfClear.Max + 1 - Half, IfSet, IfSet.Min - Half);
    return Limits(IfSet, IfSet.Max + Half, IfClear, IfClear.Min + Half - 1);
  default:
    return;
  }
}

/// Sets only the bits that have to be set. Returns false if none can be right.
bool solveBits(Op O, bool KnownIsLhs, const uint8_t *Known, Wanted Result,
               unsigned Register, unsigned Bytes, ByteValue &Constant) {
  std::array<uint64_t, MaxBytes / 8> Set = {}, Clear = {};
  for (unsigned First = 0; First != Bytes; First += Register) {
    uint64_t Conflict = 0;
    for (unsigned I = 0; I != Register / 8; ++I) {
      const uint64_t X = load<uint64_t>(Known + First + I * 8),
                     C = load<uint64_t>(Result.Care + First + I * 8),
                     V = load<uint64_t>(Result.Value + First + I * 8);
      switch (O) {
      case Op::And:
        Set[I] |= V;
        Clear[I] |= C & ~V & X;
        Conflict |= V & ~X;
        break;
      case Op::Or:
        Set[I] |= V & ~X;
        Clear[I] |= C & ~V;
        Conflict |= C & ~V & X;
        break;
      case Op::Xor:
        Set[I] |= (V ^ X) & C;
        Clear[I] |= ~(V ^ X) & C;
        break;
      case Op::AndN:
        if (KnownIsLhs) {
          Set[I] |= V;
          Clear[I] |= C & ~V & ~X;
          Conflict |= V & X;
        } else {
          Set[I] |= C & ~V & X;
          Clear[I] |= V;
          Conflict |= V & ~X;
        }
        break;
      default:
        llvm_unreachable("not a bitwise operation");
      }
      Conflict |= Set[I] & Clear[I];
    }
    if (Conflict)
      return false;
  }
  Constant = {};
  std::memcpy(Constant.data(), Set.data(), Register);
  return true;
}

/// Positions of an operation that hasPositions(), for a known Lhs.
bool solvePositions(const Node &N, const uint8_t *Known, Wanted Result,
                    unsigned Bytes, ByteValue &Constant) {
  const unsigned Register = N.Width / 8;
  const bool IsPermute = N.Opcode == Op::PermuteElements;
  const unsigned Size = IsPermute ? 4 : 1, NumPositions = IsPermute ? 8 : 16;
  Constant = {};
  for (unsigned I = 0; I != Register; I += Size) {
    const unsigned Lane = IsPermute ? 0 : I / 16 * 16;
    unsigned Possible = maskTrailingOnes<unsigned>(NumPositions);
    bool CanBeZero = !IsPermute;
    for (unsigned First = 0; First != Bytes; First += Register) {
      uint32_t C = 0, V = 0;
      std::memcpy(&C, Result.Care + First + I, Size);
      std::memcpy(&V, Result.Value + First + I, Size);
      CanBeZero &= V == 0;
      for (unsigned Rest = Possible; Rest; Rest &= Rest - 1) {
        const unsigned Position = countr_zero(Rest);
        uint32_t X = 0;
        std::memcpy(&X, Known + First + Lane + Position * Size, Size);
        if ((X ^ V) & C)
          Possible &= ~(1u << Position);
      }
      if (!Possible && !CanBeZero)
        return false;
    }
    // Zero does not depend on a byte that may be different in another sample.
    Constant[I] = CanBeZero ? 0x80 : countr_zero(Possible);
  }
  return true;
}

/// An operand of a pack. Of the numbers with the same result, it is the one
/// that fits.
bool solvePack(const Node &N, bool KnownIsLhs, const uint8_t *Known,
               Wanted Result, unsigned Bytes, ByteValue &Constant) {
  const unsigned Register = N.Width / 8;
  Constant = {};
  return withPack(N, [&](auto Whole, auto Half) {
    using T = decltype(Whole);
    using H = decltype(Half);
    for (unsigned I = 0; I != Register / sizeof(H); ++I) {
      const PackedElement From = packedElement(N, I);
      const unsigned At = From.Number * sizeof(T);
      H Care = 0, Value = 0;
      for (unsigned First = 0; First != Bytes; First += Register) {
        const H C = load<H>(Result.Care + First + I * sizeof(H)),
                V = load<H>(Result.Value + First + I * sizeof(H));
        if (From.IsRhs != KnownIsLhs) {
          if ((saturate<H>(N, load<T>(Known + First + At)) ^ V) & C)
            return false;
          continue;
        }
        if ((Value ^ V) & Care & C)
          return false;
        Care |= C;
        Value |= V;
      }
      if (From.IsRhs == KnownIsLhs)
        store<T>(&Constant[At], N.Opcode == Op::PackSigned
                                    ? T(std::make_signed_t<H>(Value))
                                    : T(Value));
    }
    return true;
  });
}

/// What to take the bytes from, for known positions.
bool solveTable(const Node &N, const uint8_t *Positions, Wanted Result,
                unsigned Bytes, ByteValue &Constant) {
  const unsigned Register = N.Width / 8;
  ByteValue Care = {};
  Constant = {};
  for (unsigned First = 0; First != Bytes; First += Register)
    for (unsigned I = 0; I != Register; ++I) {
      const uint8_t C = Result.Care[First + I], V = Result.Value[First + I];
      const unsigned From = positionSource(N, Positions + First, I);
      if (From == ZeroByte) {
        if (V)
          return false;
        continue;
      }
      if ((Constant[From] ^ V) & Care[From] & C)
        return false;
      Constant[From] |= V;
      Care[From] |= C;
    }
  return true;
}

/// Whether the first two samples already show that no constant works: what it
/// has to be for each of them is impossible or different.
bool isHopeless(const Node &N, bool KnownIsLhs, const uint8_t *Known,
                Wanted Result, unsigned Register) {
  constexpr unsigned Bytes = 16; // enough for nearly all
  uint8_t Care[2][Bytes], Value[2][Bytes];
  for (unsigned Sample : {0, 1}) {
    const unsigned First = Sample * Register;
    const uint8_t *Operands[] = {Known + First, Known + First};
    if (!invertOperation(N, KnownIsLhs, Operands,
                         {Result.Care + First, Result.Value + First},
                         Care[Sample], Value[Sample], Bytes))
      return true;
  }
  uint64_t Differ = 0;
  for (unsigned I = 0; I != Bytes; I += 8)
    Differ |= (load<uint64_t>(Value[0] + I) ^ load<uint64_t>(Value[1] + I)) &
              load<uint64_t>(Care[0] + I) & load<uint64_t>(Care[1] + I);
  return Differ != 0;
}

/// Whether some amount explains a few elements.
template <typename T>
bool mayBeShift(const Node &N, const uint8_t *Known, Wanted Result,
                unsigned Bytes) {
  using Signed = std::make_signed_t<T>;
  uint64_t Possible = maskTrailingOnes<uint64_t>(NumBits<T>);
  for (unsigned I = 0; I != Bytes; I += sizeof(T)) {
    const T X = load<T>(Known + I), C = load<T>(Result.Care + I),
            V = load<T>(Result.Value + I);
    uint64_t Now = 0;
    if (N.Opcode == Op::ShiftRightSigned) {
      if ((X ^ V) & C & SignBit<T>)
        return false;
      for (unsigned Amount = 0; Amount != NumBits<T>; ++Amount)
        Now |= uint64_t(!((T(Signed(X) >> Amount) ^ V) & C)) << Amount;
    } else {
      Now = distances<T>(isLeft(N.Opcode), X, C, V).first;
    }
    Possible &= Now;
    if (!Possible)
      return false;
  }
  return true;
}

} // namespace

void solveConstant(const Node &N, bool KnownIsLhs, const uint8_t *Known,
                   Wanted Result, unsigned Bytes,
                   SmallVectorImpl<ByteValue> &Constants) {
  const unsigned Register = N.Width / 8;
  ByteValue Constant;
  if (isBitwise(N.Opcode)) {
    if (solveBits(N.Opcode, KnownIsLhs, Known, Result, Register, Bytes,
                  Constant))
      Constants.push_back(Constant);
    return;
  }
  if (hasPositions(N.Opcode)) {
    if (KnownIsLhs ? solvePositions(N, Known, Result, Bytes, Constant)
                   : solveTable(N, Known, Result, Bytes, Constant))
      Constants.push_back(Constant);
    return;
  }
  if (isPack(N.Opcode)) {
    if (solvePack(N, KnownIsLhs, Known, Result, Bytes, Constant))
      Constants.push_back(Constant);
    return;
  }
  const unsigned Size = N.ElementBytes;
  if (isShift(N.Opcode)) {
    if (!withElement(Size, [&](auto Zero) {
          return mayBeShift<decltype(Zero)>(N, Known, Result, Register);
        }))
      return;
  } else if (Bytes >= 2 * Register &&
             isHopeless(N, KnownIsLhs, Known, Result, Register)) {
    return;
  }

  const unsigned NumElements = Register / Size;
  SmallVector<Observation, 0> Seen;
  auto Observe = [&](unsigned Element) {
    for (unsigned I = Element * Size; I < Bytes; I += Register) {
      Observation O = {0, 0, 0};
      std::memcpy(&O.Care, Result.Care + I, Size);
      if (!O.Care)
        continue;
      std::memcpy(&O.Known, Known + I, Size);
      std::memcpy(&O.Value, Result.Value + I, Size);
      Seen.push_back(O);
    }
  };
  auto Add = [&](function_ref<uint64_t(unsigned Element)> Get) {
    ByteValue Value = {};
    for (unsigned Element = 0; Element != NumElements; ++Element) {
      const uint64_t Number = Get(Element);
      std::memcpy(&Value[Element * Size], &Number, Size);
    }
    if (!is_contained(Constants, Value))
      Constants.push_back(Value);
  };

  // Usually all elements are the same. That needs fewer samples.
  for (unsigned Element = 0; Element != NumElements; ++Element)
    Observe(Element);
  SmallVector<uint64_t, 4> Same;
  guess(N, KnownIsLhs, Seen, Same);
  for (uint64_t Number : Same)
    Add([&](unsigned) { return Number; });
  if (NumElements == 1 || isShift(N.Opcode))
    return;

  SmallVector<SmallVector<uint64_t, 4>, 32> Parts(NumElements);
  size_t NumGuesses = 0;
  uint64_t Unseen = 0; // for elements that do not matter
  for (unsigned Element = NumElements; Element-- != 0;) {
    Seen.clear();
    Observe(Element);
    if (Seen.empty())
      continue;
    guess(N, KnownIsLhs, Seen, Parts[Element]);
    if (Parts[Element].empty())
      return;
    Unseen = Parts[Element].front();
    NumGuesses = std::max(NumGuesses, Parts[Element].size());
  }
  constexpr size_t MaxGuesses = 4;
  for (size_t I = 0; I != std::min(NumGuesses, MaxGuesses); ++I)
    Add([&](unsigned Element) {
      const auto &Part = Parts[Element];
      return Part.empty() ? Unseen : Part[std::min(I, Part.size() - 1)];
    });
}

} // namespace superopt
