#include <macros/compiler.h>

#include <macros/ktest.hpp>

import std;
import erebus.crypto;
import erebus.ktest;

#include "hex.hpp"

namespace ktest::crypto {
namespace {
namespace chacha20 = KLIB_NAMESPACE::crypto::chacha20;
namespace poly1305 = KLIB_NAMESPACE::crypto::poly1305;
namespace aead = KLIB_NAMESPACE::crypto::chacha20_poly1305;
namespace xaead = KLIB_NAMESPACE::crypto::xchacha20_poly1305;

[[nodiscard]] constexpr std::byte hex_val(char c) noexcept {
  if (c >= '0' && c <= '9') {
    return static_cast<std::byte>(c - '0');
  }

  return static_cast<std::byte>(c - 'a' + 10);
}

template <std::size_t N>
[[nodiscard]] consteval std::array<std::byte, N> from_hex(const char (&s)[2 * N + 1]) noexcept {
  std::array<std::byte, N> out{};
  for (std::size_t i = 0; i < N; ++i) {
    out[i] = static_cast<std::byte>((std::to_integer<unsigned>(hex_val(s[2 * i])) << 4) |
                                    std::to_integer<unsigned>(hex_val(s[2 * i + 1])));
  }

  return out;
}

constexpr std::string_view SUNSCREEN =
    "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, "
    "sunscreen would be it.";
}  // namespace

// RFC 8439, 2.5.2.
KTEST(Poly1305, matches_rfc8439_vector) {
  constexpr auto key = from_hex<32>(
      "85d6be7857556d337f4452fe42d506a8"
      "0103808afb0db2fd4abff6af4149f51b");
  constexpr std::string_view msg = "Cryptographic Forum Research Group";

  poly1305::Mac mac{key};
  mac.update(bytes_of(msg));
  poly1305::Tag tag{};
  mac.finalize(tag);

  KEXPECT_STREQ(Hex{tag}, "a8061dc1305136c6c22b8baf0c0127a9");
}

// RFC 8439, 2.8.2.
KTEST(ChaCha20Poly1305, matches_rfc8439_vector_and_rejects_tampering) {
  constexpr auto key = from_hex<32>(
      "808182838485868788898a8b8c8d8e8f"
      "909192939495969798999a9b9c9d9e9f");
  constexpr auto nonce = from_hex<12>("070000004041424344454647");
  constexpr auto aad = from_hex<12>("50515253c0c1c2c3c4c5c6c7");

  std::array<std::byte, SUNSCREEN.size()> buf{};
  std::ranges::copy(bytes_of(SUNSCREEN), buf.begin());

  aead::Tag tag{};
  aead::seal_in_place(key, nonce, aad, buf, tag);

  KEXPECT_STREQ(Hex{buf},
                "d31a8d34648e60db7b86afbc53ef7ec2a4aded51296e08fea9e2b5a736ee62d6"
                "3dbea45e8ca9671282fafb69da92728b1a71de0a9e060b2905d6a5b67ecd3b36"
                "92ddbd7f2d778b8c9803aee328091b58fab324e4fad675945585808b4831d7bc"
                "3ff4def08e4b7a9de576d26586cec64b6116");
  KEXPECT_STREQ(Hex{tag}, "1ae10b594f09e26a7e902ecbd0600691");

  // Tampering with ciphertext, AAD, or tag must fail without modifying buf.
  auto orig = buf;
  buf[0] ^= std::byte{0x01};
  auto tampered = buf;
  KEXPECT(!aead::open_in_place(key, nonce, aad, buf, tag));
  KEXPECT_BYTES_EQ(std::span<const std::byte>{buf}, std::span<const std::byte>{tampered});
  buf = orig;

  auto bad_aad = aad;
  bad_aad[0] ^= std::byte{0x80};
  KEXPECT(!aead::open_in_place(key, nonce, bad_aad, buf, tag));
  KEXPECT_BYTES_EQ(std::span<const std::byte>{buf}, std::span<const std::byte>{orig});

  auto bad_tag = tag;
  bad_tag[15] ^= std::byte{0x01};
  KEXPECT(!aead::open_in_place(key, nonce, aad, buf, bad_tag));
  KEXPECT_BYTES_EQ(std::span<const std::byte>{buf}, std::span<const std::byte>{orig});

  KREQUIRE(aead::open_in_place(key, nonce, aad, buf, tag));
  KEXPECT_BYTES_EQ(std::span<const std::byte>{buf}, bytes_of(SUNSCREEN));
}

// draft-irtf-cfrg-xchacha, 2.2.1 & A.3.1.
KTEST(XChaCha20Poly1305, matches_rfc_draft_vectors_and_rejects_tampering) {
  constexpr auto hkey = from_hex<32>(
      "000102030405060708090a0b0c0d0e0f"
      "101112131415161718191a1b1c1d1e1f");
  constexpr auto hnonce = from_hex<16>("000000090000004a0000000031415927");
  chacha20::Key subkey{};
  chacha20::hchacha20(hkey, hnonce, subkey);
  KEXPECT_STREQ(Hex{subkey}, "82413b4227b27bfed30e42508a877d73a0f9e4d58a74a853c12ec41326d3ecdc");

  constexpr auto key = from_hex<32>(
      "808182838485868788898a8b8c8d8e8f"
      "909192939495969798999a9b9c9d9e9f");
  constexpr auto nonce = from_hex<24>("404142434445464748494a4b4c4d4e4f5051525354555657");
  constexpr auto aad = from_hex<12>("50515253c0c1c2c3c4c5c6c7");

  std::array<std::byte, SUNSCREEN.size()> buf{};
  std::ranges::copy(bytes_of(SUNSCREEN), buf.begin());

  xaead::Tag tag{};
  xaead::seal_in_place(key, nonce, aad, buf, tag);

  KEXPECT_STREQ(Hex{buf},
                "bd6d179d3e83d43b9576579493c0e939572a1700252bfaccbed2902c21396cbb"
                "731c7f1b0b4aa6440bf3a82f4eda7e39ae64c6708c54c216cb96b72e1213b452"
                "2f8c9ba40db5d945b11b69b982c1bb9e3f3fac2bc369488f76b2383565d3fff9"
                "21f9664c97637da9768812f615c68b13b52e");
  KEXPECT_STREQ(Hex{tag}, "c0875924c1c7987947deafd8780acf49");

  auto saved = buf;
  auto bad_aad = aad;
  bad_aad[3] ^= std::byte{0x04};
  KEXPECT(!xaead::open_in_place(key, nonce, bad_aad, buf, tag));
  KEXPECT_BYTES_EQ(std::span<const std::byte>{buf}, std::span<const std::byte>{saved});

  KREQUIRE(xaead::open_in_place(key, nonce, aad, buf, tag));
  KEXPECT_BYTES_EQ(std::span<const std::byte>{buf}, bytes_of(SUNSCREEN));
}
}  // namespace ktest::crypto
