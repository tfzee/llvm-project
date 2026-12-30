#include "superopt/Dag.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringRef.h"

using namespace llvm;

namespace superopt {

namespace {

class DagParser {
public:
  DagParser(Dag &D, unsigned Width) : D(D), Width(Width) {}

  /// Returns nothing if \p Formula has something that this does not know.
  std::optional<NodeId> parse(StringRef Formula) {
    Text = Formula;
    IsValid = true;
    const NodeId Result = expression();
    skipSpace();
    if (!IsValid || !Text.empty())
      return std::nullopt;
    return Result;
  }

private:
  void skipSpace() { Text = Text.ltrim(); }
  bool consume(StringRef Prefix) {
    skipSpace();
    return Text.consume_front(Prefix);
  }
  void expect(StringRef Prefix) { IsValid &= consume(Prefix); }
  NodeId fail() {
    IsValid = false;
    return D.constant(Op::Zero, Width);
  }

  NodeId expression() {
    const NodeId Lhs = operand();
    if (consume("&"))
      return D.binary(Op::And, Lhs, operand());
    if (consume("|"))
      return D.binary(Op::Or, Lhs, operand());
    if (consume("^"))
      return D.binary(Op::Xor, Lhs, operand());
    return Lhs;
  }

  NodeId operand() {
    if (!IsValid)
      return fail();
    if (consume("~")) {
      const NodeId Lhs = operand();
      expect("&");
      return D.binary(Op::AndN, Lhs, operand());
    }
    if (consume("(")) {
      const NodeId Result = expression();
      expect(")");
      return Result;
    }
    skipSpace();
    const StringRef Name = Text.take_while([](char C) { return isAlnum(C); });
    Text = Text.drop_front(Name.size());
    if (Name == "0")
      return D.constant(Op::Zero, Width);
    if (Name == "ones")
      return D.constant(Op::Ones, Width);
    if (Name.size() == 1 && Name[0] >= 'a' && Name[0] <= 'z')
      return D.input(Name[0] - 'a', Width);
    return call(Name);
  }

  std::optional<unsigned> number() {
    skipSpace();
    unsigned Result;
    if (Text.consumeInteger(10, Result))
      return std::nullopt;
    return Result;
  }

  NodeId call(StringRef Name) {
    unsigned Bits = 0;
    const StringRef Base = Name.rtrim("0123456789");
    if (Name.drop_front(Base.size()).getAsInteger(10, Bits) &&
        Base.size() != Name.size())
      return fail();
    const unsigned Bytes = Bits / 8;
    if (Base == "splat")
      return constant(Bytes);
    if (Base == "shuffle")
      return shuffle(Bytes);

    expect("(");
    if (Name == "ternlog") {
      uint8_t Table = 0;
      expect("0x");
      const StringRef Digits = Text.take_while(isHexDigit);
      Text = Text.drop_front(Digits.size());
      if (Digits.size() != 2 || Digits.getAsInteger(16, Table))
        return fail();
      NodeId Operands[3];
      for (NodeId &Operand : Operands) {
        expect(",");
        Operand = expression();
      }
      expect(")");
      return IsValid ? D.ternary(Table, Operands[0], Operands[1], Operands[2])
                     : fail();
    }
    const NodeId Lhs = expression();
    if (Base == "movemask") {
      expect(")");
      return IsValid ? D.moveMask(Bytes, Lhs) : fail();
    }
    if (Base == "abs") {
      expect(")");
      return IsValid && (Bits == 8 || Bits == 16 || Bits == 32)
                 ? D.arithmetic(Op::Absolute, Bytes, Lhs, Lhs)
                 : fail();
    }
    for (unsigned From : {8, 16, 32})
      if (Base == ("sext" + Twine(From) + "to").str()) {
        expect(")");
        return IsValid && Width == 128 && Bits > From && Bits <= 64
                   ? D.signExtend(Width, Bytes, From, Lhs)
                   : fail();
      }
    expect(",");
    if (!IsValid)
      return fail();
    for (auto [Shift, Opcode] :
         {std::pair("shl", Op::ShiftLeft), std::pair("lshr", Op::ShiftRight),
          std::pair("ashr", Op::ShiftRightSigned),
          std::pair("rotl", Op::RotateLeft)}) {
      if (Base != Shift)
        continue;
      const std::optional<unsigned> Amount = number();
      expect(")");
      return Amount ? D.shift(Opcode, Bytes, *Amount, Lhs) : fail();
    }
    if (Base == "extract") {
      const std::optional<unsigned> Lane = number();
      expect(")");
      const bool IsElement =
          Bits == 8 || Bits == 16 || Bits == 32 || Bits == 64;
      return IsValid && Lane && IsElement && Width == 128 && *Lane < 16 / Bytes
                 ? D.extract(Bytes, *Lane, Lhs)
                 : fail();
    }
    const NodeId Rhs = expression();
    if (Base == "blend" || Base == "permtwo") {
      expect(",");
      const NodeId Third = expression();
      expect(")");
      if (!IsValid)
        return fail();
      return Base == "blend" ? D.blend(Bytes, Lhs, Rhs, Third)
                             : D.permuteTwo(Bytes, Lhs, Rhs, Third);
    }
    expect(")");
    if (!IsValid)
      return fail();
    if (Base == "packs" || Base == "packu")
      return Bits == 16 || Bits == 32
                 ? D.arithmetic(Base == "packs" ? Op::PackSigned
                                                : Op::PackUnsigned,
                                Bytes, Lhs, Rhs)
                 : fail();
    if (Name == "pshufb")
      return D.shuffleBytes(Lhs, Rhs);
    if (Name == "permd")
      return D.permuteElements(Lhs, Rhs);
    if (Base == "perm")
      return D.permuteElements(Lhs, Rhs, Bytes);
    if (Base == "testz" || Base == "testc")
      return D.test(Base == "testz" ? Op::TestZero : Op::TestCarry, Bytes, Lhs,
                    Rhs);
    if (Name == "maddwd")
      return D.arithmetic(Op::MultiplyAddWords, 4, Lhs, Rhs);
    if (Name == "muludq")
      return D.arithmetic(Op::MultiplyHalves, 8, Lhs, Rhs);
    if (Name == "maddubsw")
      return D.arithmetic(Op::MultiplyAddBytes, 2, Lhs, Rhs);
    if (Name == "psadbw")
      return D.arithmetic(Op::SumOfDifferences, 8, Lhs, Rhs);
    static constexpr std::pair<StringLiteral, Op> Names[] = {
        {"add", Op::Add},
        {"sub", Op::Subtract},
        {"eq", Op::CompareEqual},
        {"gt", Op::CompareGreater},
        {"ugt", Op::CompareGreaterUnsigned},
        {"mullo", Op::MultiplyLow},
        {"mulhi", Op::MultiplyHigh},
        {"mulhis", Op::MultiplyHighSigned},
        {"umin", Op::MinUnsigned},
        {"umax", Op::MaxUnsigned},
        {"uaddsat", Op::AddSaturated},
        {"usubsat", Op::SubtractSaturated},
        {"saddsat", Op::AddSaturatedSigned},
        {"ssubsat", Op::SubtractSaturatedSigned},
        {"smin", Op::MinSigned},
        {"smax", Op::MaxSigned},
        {"avg", Op::Average},
        {"shlv", Op::ShiftLeftVariable},
        {"lshrv", Op::ShiftRightVariable}};
    for (const auto &[Known, Opcode] : Names)
      if (Base == Known)
        return D.arithmetic(Opcode, Bytes, Lhs, Rhs);
    return fail();
  }

  /// The highest byte comes first.
  NodeId constant(unsigned Bytes) {
    expect("(0x");
    const StringRef Digits = Text.take_while(isHexDigit);
    Text = Text.drop_front(Digits.size());
    expect(")");
    if (!IsValid || Bytes == 0 || Digits.size() != 2 * Bytes)
      return fail();
    ByteValue Value = {};
    for (unsigned Byte = 0; Byte != Width / 8; ++Byte) {
      const size_t First = Digits.size() - 2 * (Byte % Bytes + 1);
      Value[Byte] = hexFromNibbles(Digits[First], Digits[First + 1]);
    }
    return D.constant(Width, Value);
  }

  NodeId shuffle(unsigned Bytes) {
    expect("<");
    ByteMask Mask = {};
    unsigned Byte = 0;
    while (IsValid && !consume(">")) {
      const bool IsZero = consume("z"), IsRhs = !IsZero && consume("r");
      const std::optional<unsigned> Element = IsZero ? 0 : number();
      if (!Element || Bytes == 0 || Byte + Bytes > Width / 8 ||
          (*Element + 1) * Bytes > Width / 8)
        return fail();
      for (unsigned I = 0; I != Bytes; ++I)
        Mask[Byte++] =
            IsZero ? ZeroByte : *Element * Bytes + I + (IsRhs ? FromRhs : 0);
    }
    expect("(");
    const NodeId Lhs = expression();
    const NodeId Rhs = consume(",") ? expression() : Lhs;
    expect(")");
    return IsValid && Byte == Width / 8 ? D.shuffle(Width, Mask, Lhs, Rhs)
                                        : fail();
  }

  Dag &D;
  const unsigned Width;
  StringRef Text;
  bool IsValid = true;
};

} // namespace

std::optional<NodeId> parse(Dag &D, StringRef Formula, unsigned Width) {
  return DagParser(D, Width).parse(Formula);
}

} // namespace superopt
