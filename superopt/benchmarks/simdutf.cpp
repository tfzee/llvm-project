// Conversions between encodings for text of different scripts, and base64.

#include "simdutf.h"
#include "bench.h"
#include <string>
#include <vector>

namespace {

/// Text of about 64 KB. \p First to \p Last are the letters of the script, with
/// some ASCII in between as in real text.
std::u32string makeText(char32_t First, char32_t Last, unsigned PercentAscii) {
  std::u32string Text;
  uint64_t State = First + 1;
  while (Text.size() != 1 << 15) {
    const uint64_t Random = bench_random(&State) >> 16;
    if (Random % 100 < PercentAscii)
      Text.push_back(U' ' + Random / 100 % 95);
    else
      Text.push_back(First + Random / 100 % (Last - First + 1));
  }
  return Text;
}

template <typename Function>
void run(const std::string &Name, const void *Output, size_t OutputBytes,
         Function F) {
  const size_t Result = F();
  uint64_t Checksum = bench_hash(Result, Output, OutputBytes);
  bench_run(
      Name.c_str(),
      [](void *Context) {
        // Keeps the call even if the compiler can see the function.
        volatile size_t Sink = (*static_cast<Function *>(Context))();
        (void)Sink;
      },
      &F, Checksum);
}

void runText(const std::string &Script, const std::u32string &Utf32) {
  std::vector<char> Utf8(Utf32.size() * 4);
  Utf8.resize(
      simdutf::convert_utf32_to_utf8(Utf32.data(), Utf32.size(), Utf8.data()));
  std::vector<char16_t> Utf16(Utf32.size() * 2);
  Utf16.resize(simdutf::convert_utf32_to_utf16le(Utf32.data(), Utf32.size(),
                                                 Utf16.data()));
  // More than any conversion needs.
  std::vector<char> Out(Utf32.size() * 4 + 64);
  char *Bytes = Out.data();
  auto *Words = reinterpret_cast<char16_t *>(Bytes);
  auto *DWords = reinterpret_cast<char32_t *>(Bytes);

  run(Script + ", validate UTF-8", Bytes, 0,
      [&] { return simdutf::validate_utf8(Utf8.data(), Utf8.size()); });
  run(Script + ", validate UTF-16", Bytes, 0,
      [&] { return simdutf::validate_utf16le(Utf16.data(), Utf16.size()); });
  run(Script + ", UTF-8 to UTF-16", Bytes, Utf16.size() * 2, [&] {
    return simdutf::convert_utf8_to_utf16le(Utf8.data(), Utf8.size(), Words);
  });
  run(Script + ", UTF-8 to UTF-32", Bytes, Utf32.size() * 4, [&] {
    return simdutf::convert_utf8_to_utf32(Utf8.data(), Utf8.size(), DWords);
  });
  run(Script + ", UTF-16 to UTF-8", Bytes, Utf8.size(), [&] {
    return simdutf::convert_utf16le_to_utf8(Utf16.data(), Utf16.size(), Bytes);
  });
  run(Script + ", UTF-32 to UTF-8", Bytes, Utf8.size(), [&] {
    return simdutf::convert_utf32_to_utf8(Utf32.data(), Utf32.size(), Bytes);
  });
}

} // namespace

int main() {
  if (!simdutf::get_available_implementations()["haswell"]
           ->supported_by_runtime_system()) {
    fprintf(stderr, "this CPU has no AVX2\n");
    return 1;
  }
  runText("English", makeText(U'a', U'z', 100));
  runText("French", makeText(U'\u00e0', U'\u00ff', 85));
  runText("Russian", makeText(U'\u0430', U'\u044f', 20));
  runText("Chinese", makeText(U'\u4e00', U'\u9fff', 10));
  runText("Emoji", makeText(U'\U0001f600', U'\U0001f64f', 30));

  std::vector<char> Binary(48 * 1024);
  uint64_t State = 1;
  for (char &Byte : Binary)
    Byte = static_cast<char>(bench_random(&State) >> 32);
  std::vector<char> Text(simdutf::base64_length_from_binary(Binary.size()));
  std::vector<char> Out(Text.size() + 64);
  simdutf::binary_to_base64(Binary.data(), Binary.size(), Text.data());
  run("Base64 encode", Out.data(), Text.size(), [&] {
    return simdutf::binary_to_base64(Binary.data(), Binary.size(), Out.data());
  });
  run("Base64 decode", Out.data(), Binary.size(), [&] {
    return simdutf::base64_to_binary(Text.data(), Text.size(), Out.data())
        .count;
  });
}
