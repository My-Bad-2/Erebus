#include <macros/compiler.h>

#include <macros/ktest.hpp>

import std;
import erebus.crypto;
import erebus.ktest;

#include "hex.hpp"

// Official BLAKE3 test vectors (input[i] = i % 251).
namespace ktest::crypto {
namespace {
using KLIB_NAMESPACE::crypto::Blake3;

std::byte g_pattern[4096];

[[nodiscard]] std::span<const std::byte> pattern(std::size_t n) noexcept {
  for (std::size_t i = 0; i < n; ++i) {
    g_pattern[i] = static_cast<std::byte>(i % 251);
  }
  return std::span{g_pattern}.first(n);
}

[[nodiscard]] Blake3::Key ref_key() noexcept {
  auto seq = counting(Blake3::KEY_BYTES);
  Blake3::Key key{};
  for (std::size_t i = 0; i < key.size(); ++i) {
    key[i] = seq[i];
  }
  return key;
}

[[nodiscard]] Hex digest(std::span<const std::byte> in, std::size_t n = 32) noexcept {
  std::byte out[64]{};
  Blake3::hash(std::span{out}.first(n), in);
  return Hex{std::span{out}.first(n)};
}
}  // namespace

KTEST(Blake3, matches_official_vectors) {
  KEXPECT_STREQ(digest({}), "af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262");
  KEXPECT_STREQ(digest(bytes_of("abc")),
                "6437b3ac38465133ffb63b75273a8db548c558465d79db03fd359c6cd5bd9d85");
}

KTEST(Blake3, handles_chunk_boundaries) {
  KEXPECT_STREQ(digest(pattern(1024)),
                "42214739f095a406f3fc83deb889744ac00df831c10daa55189b5d121c855af7");
  KEXPECT_STREQ(digest(pattern(1025)),
                "d00278ae47eb27b34faecf67b4fe263f82d5412916c1ffd97c8cb7fb814b8444");
  KEXPECT_STREQ(digest(pattern(2048)),
                "e776b6028c7cd22a4d0ba182a8bf62205d2ef576467e838ed6f2529b85fba24a");
  KEXPECT_STREQ(digest(pattern(2049)),
                "5f4d72f40d7a5f82b15ca2b2e44b1de3c2ef86c426c95c1af0b6879522563030");
  KEXPECT_STREQ(digest(pattern(4096)),
                "015094013f57a5277b59d8475c0501042c0b642e531b0a1c8f58d2163229e969");
}

KTEST(Blake3, xof_and_seek_match) {
  auto data = pattern(4096);
  KEXPECT_STREQ(digest(data, 64),
                "015094013f57a5277b59d8475c0501042c0b642e531b0a1c8f58d2163229e969"
                "0289e9409ddb1b99768eafe1623da896faf7e1114bebeadc1be30829b6f8af70");

  Blake3 state;
  state.update(data);
  std::byte tail[32]{};
  state.finalize_seek(32, tail);
  KEXPECT_STREQ(Hex{tail}, "0289e9409ddb1b99768eafe1623da896faf7e1114bebeadc1be30829b6f8af70");
}

KTEST(Blake3, keyed_and_derive_key_modes) {
  auto key = ref_key();
  std::byte out[32]{};

  Blake3::hash_keyed(out, {}, key);
  KEXPECT_STREQ(Hex{out}, "73492b19995d71cdb1e9d74decc09809eb732f1b00bc95c27cb15f9dd4d6478f");

  Blake3::hash_keyed(out, pattern(1025), key);
  KEXPECT_STREQ(Hex{out}, "82223147a9b804a0c3f9a921b8d8aee250d1a51bb76be72152e6d5e8f27349b3");

  Blake3::hash_derive_key(out, "erebus test context", bytes_of("abc"));
  KEXPECT_STREQ(Hex{out}, "61ede2a14c7f258cfcc95fbd901fb4e436f48e4c7558eb16541e483b16a62fc3");
}

KTEST(Blake3, streaming_matches_one_shot_across_splits) {
  auto data = pattern(2500);
  Hex expected = digest(data);

  for (std::size_t split = 0; split <= data.size(); split += 97) {
    Blake3 state;
    state.update(data.first(split));
    state.update(data.subspan(split));
    std::byte out[32]{};
    state.finalize(out);
    KREQUIRE_STREQ(Hex{out}, expected);
  }
}

KTEST(Blake3, a_copy_finalizes_a_snapshot) {
  Blake3 running;
  running.update(bytes_of("ab"));
  Blake3 snapshot = running;
  running.update(bytes_of("c"));

  std::byte first[32]{};
  std::byte second[32]{};
  snapshot.finalize(first);
  running.finalize(second);

  KEXPECT_STREQ(Hex{first}, digest(bytes_of("ab")));
  KEXPECT_STREQ(Hex{second}, digest(bytes_of("abc")));
}
}  // namespace ktest::crypto
