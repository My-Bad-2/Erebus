#include <macros/compiler.h>

#include <macros/ktest.hpp>

import std;
import erebus.crypto;
import erebus.ktest;
import erebus.libc;
import erebus.simd;

#include "hex.hpp"

namespace ktest::crypto {
namespace {
namespace aes128 = KLIB_NAMESPACE::crypto::aes128_gcm_siv;
namespace aes256 = KLIB_NAMESPACE::crypto::aes256_gcm_siv;
namespace chacha20 = KLIB_NAMESPACE::crypto::chacha20;
namespace poly1305 = KLIB_NAMESPACE::crypto::poly1305;
namespace cp = KLIB_NAMESPACE::crypto::chacha20_poly1305;
namespace xcp = KLIB_NAMESPACE::crypto::xchacha20_poly1305;
namespace isa = KLIB_NAMESPACE::simd::isa;
using KLIB_NAMESPACE::crypto::Blake2b;
using KLIB_NAMESPACE::crypto::Blake3;

struct Aes128Ops {
  using Key = aes128::Key;
  using KeyView = aes128::KeyView;
  using NonceView = aes128::NonceView;
  using Tag = aes128::Tag;
  using TagView = aes128::TagView;
  static constexpr std::size_t TAG_BYTES = aes128::TAG_BYTES;
  static void seal_in_place(KeyView k, NonceView n, std::span<const std::byte> a,
                            std::span<std::byte> d, std::span<std::byte, 16> t) noexcept {
    aes128::seal_in_place(k, n, a, d, t);
  }
  static bool verify_tag(KeyView k, NonceView n, std::span<const std::byte> a,
                         std::span<const std::byte> c, TagView t) noexcept {
    return aes128::verify_tag(k, n, a, c, t);
  }
  static bool open_in_place(KeyView k, NonceView n, std::span<const std::byte> a,
                            std::span<std::byte> d, TagView t) noexcept {
    return aes128::open_in_place(k, n, a, d, t);
  }
};

struct Aes256Ops {
  using Key = aes256::Key;
  using KeyView = aes256::KeyView;
  using NonceView = aes256::NonceView;
  using Tag = aes256::Tag;
  using TagView = aes256::TagView;
  static constexpr std::size_t TAG_BYTES = aes256::TAG_BYTES;
  static void seal_in_place(KeyView k, NonceView n, std::span<const std::byte> a,
                            std::span<std::byte> d, std::span<std::byte, 16> t) noexcept {
    aes256::seal_in_place(k, n, a, d, t);
  }
  static bool verify_tag(KeyView k, NonceView n, std::span<const std::byte> a,
                         std::span<const std::byte> c, TagView t) noexcept {
    return aes256::verify_tag(k, n, a, c, t);
  }
  static bool open_in_place(KeyView k, NonceView n, std::span<const std::byte> a,
                            std::span<std::byte> d, TagView t) noexcept {
    return aes256::open_in_place(k, n, a, d, t);
  }
};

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

template <typename Aead>
void check_vector(typename Aead::KeyView key, typename Aead::NonceView nonce,
                  std::span<const std::byte> aad, std::span<const std::byte> pt,
                  std::span<const std::byte> expected_ct_tag) noexcept {
  static std::array<std::byte, 512> buf{};
  KREQUIRE(pt.size() <= buf.size());
  KREQUIRE_EQ(expected_ct_tag.size(), pt.size() + Aead::TAG_BYTES);

  for (std::size_t i = 0; i < pt.size(); ++i) {
    buf[i] = pt[i];
  }

  typename Aead::Tag tag{};
  Aead::seal_in_place(key, nonce, aad, std::span{buf}.first(pt.size()), tag);
  if (!pt.empty()) {
    KEXPECT_BYTES_EQ(std::span{buf}.first(pt.size()), expected_ct_tag.first(pt.size()));
  }

  KEXPECT_BYTES_EQ(std::span<const std::byte>{tag}, expected_ct_tag.subspan(pt.size(), 16));
  KEXPECT(Aead::verify_tag(key, nonce, aad, std::span{buf}.first(pt.size()), tag));
  KREQUIRE(Aead::open_in_place(key, nonce, aad, std::span{buf}.first(pt.size()), tag));
  if (!pt.empty()) {
    KEXPECT_BYTES_EQ(std::span{buf}.first(pt.size()), pt);
  }
}

template <typename Aead>
void check_tamper_and_zeroize(typename Aead::KeyView key, typename Aead::NonceView nonce) noexcept {
  std::array<std::byte, 20> aad{};
  for (std::size_t i = 0; i < aad.size(); ++i) {
    aad[i] = static_cast<std::byte>(0x10u + i);
  }

  std::array<std::byte, 145> pt{};
  for (std::size_t i = 0; i < pt.size(); ++i) {
    pt[i] = static_cast<std::byte>(0xA5u ^ i);
  }

  std::array<std::byte, 145> ct = pt;
  typename Aead::Tag tag{};
  Aead::seal_in_place(key, nonce, aad, ct, tag);

  // Flipped tag must fail and zeroize data.
  {
    auto work = ct;
    auto bad_tag = tag;
    bad_tag[15] ^= std::byte{0x01};
    KEXPECT(!Aead::verify_tag(key, nonce, aad, ct, bad_tag));
    KEXPECT(!Aead::open_in_place(key, nonce, aad, work, bad_tag));
    for (std::byte b : work) {
      KEXPECT_EQ(b, std::byte{0});
    }
  }

  // Flipped ciphertext must fail and zeroize data.
  {
    auto work = ct;
    work[73] ^= std::byte{0x04};
    KEXPECT(!Aead::verify_tag(key, nonce, aad, work, tag));
    KEXPECT(!Aead::open_in_place(key, nonce, aad, work, tag));
    for (std::byte b : work) {
      KEXPECT_EQ(b, std::byte{0});
    }
  }

  // Flipped, truncated, or extended AAD must fail and zeroize data.
  {
    auto work = ct;
    auto bad_aad = aad;
    bad_aad[5] ^= std::byte{0x80};
    KEXPECT(!Aead::verify_tag(key, nonce, bad_aad, ct, tag));
    KEXPECT(!Aead::open_in_place(key, nonce, bad_aad, work, tag));
    for (std::byte b : work) {
      KEXPECT_EQ(b, std::byte{0});
    }

    work = ct;
    KEXPECT(!Aead::open_in_place(key, nonce, std::span{aad}.first(aad.size() - 1), work, tag));
    for (std::byte b : work) {
      KEXPECT_EQ(b, std::byte{0});
    }
  }

  // Flipped nonce and wrong key must fail and zeroize data.
  {
    auto work = ct;
    std::array<std::byte, 12> bad_nonce{};
    for (std::size_t i = 0; i < bad_nonce.size(); ++i) {
      bad_nonce[i] = nonce[i];
    }

    bad_nonce[11] ^= std::byte{0x01};
    KEXPECT(!Aead::open_in_place(key, bad_nonce, aad, work, tag));
    for (std::byte b : work) {
      KEXPECT_EQ(b, std::byte{0});
    }

    work = ct;
    typename Aead::Key wrong_key{};
    for (std::size_t i = 0; i < wrong_key.size(); ++i) {
      wrong_key[i] = key[i] ^ std::byte{0xFF};
    }

    KEXPECT(!Aead::open_in_place(wrong_key, nonce, aad, work, tag));
    for (std::byte b : work) {
      KEXPECT_EQ(b, std::byte{0});
    }
  }
}

// Static scratch buffers keep kernel/user test stacks small.
constexpr std::size_t kMaxDiffLen = 8200;
std::array<std::byte, kMaxDiffLen + 32> g_buf_a{};
std::array<std::byte, kMaxDiffLen + 32> g_buf_b{};
std::array<std::byte, kMaxDiffLen + 32> g_src{};
std::array<std::byte, 160> g_aad{};

void fill_patterns() noexcept {
  for (std::size_t i = 0; i < g_src.size(); ++i) {
    g_src[i] = static_cast<std::byte>((i * 29u + 3u) & 0xFFu);
  }

  for (std::size_t i = 0; i < g_aad.size(); ++i) {
    g_aad[i] = static_cast<std::byte>((i * 13u + 7u) & 0xFFu);
  }
}
}  // namespace

// RFC 8452 Appendix C.1 (AEAD_AES_128_GCM_SIV) + multi-block cross-check.
KTEST(AesGcmSiv, aes128_matches_rfc8452_vectors_and_rejects_tampering) {
  constexpr auto key = from_hex<16>("01000000000000000000000000000000");
  constexpr auto nonce = from_hex<12>("030000000000000000000000");

  check_vector<Aes128Ops>(key, nonce, {}, {}, from_hex<16>("dc20e2d83f25705bb49e439eca56de25"));
  check_vector<Aes128Ops>(key, nonce, {}, from_hex<8>("0100000000000000"),
                          from_hex<24>("b5d839330ac7b786578782fff6013b815b287c22493a364c"));
  check_vector<Aes128Ops>(key, nonce, {}, from_hex<12>("010000000000000000000000"),
                          from_hex<28>("7323ea61d05932260047d942a4978db357391a0bc4fdec8b0d106639"));
  check_vector<Aes128Ops>(
      key, nonce, {}, from_hex<16>("01000000000000000000000000000000"),
      from_hex<32>("743f7c8077ab25f8624e2e948579cf77303aaf90f6fe21199c6068577437a0c4"));
  check_vector<Aes128Ops>(key, nonce, from_hex<1>("01"), from_hex<12>("020000000000000000000000"),
                          from_hex<28>("296c7889fd99f41917f4462008299c5102745aaa3a0c469fad9e075a"));
  check_vector<Aes128Ops>(
      key, nonce, from_hex<18>("010000000000000000000000000000000200"),
      from_hex<20>("0300000000000000000000000000000004000000"),
      from_hex<36>("6bb0fecf5ded9b77f902c7d5da236a4391dd029724afc9805e976f451e6d87f6fe106514"));

  // Multi-block (260 B plaintext, 145 B AAD).
  constexpr auto mb_key = from_hex<16>("0102030405060708090a0b0c0d0e0f10");
  fill_patterns();
  check_vector<Aes128Ops>(
      mb_key, nonce, std::span{g_aad}.first(145), std::span{g_src}.first(260),
      from_hex<276>(
          "62c362464916f0b07a703de9bf235d39f5207a467f875b57f2b70a6650c3a57ea286399d9189195a0c63868b"
          "37d21d9ea9e96ececf131dc8b901494b29fa195f8b983ea3c1acd6643fca5611f6f499e52a25e8d88176d737"
          "a333932d1c3836c99407c3801caeb96a64cab67f5e0ce9a36b75e21a72f633b5669724c9b7fd1930b8b50ca3"
          "86420ed0353b21455c3715002509452570da2d46301bb9726c239a3112d96ec47653d98eda94bb268ecb2491"
          "2c49f2b58c597d256dbcbaa929bfe1258f927438db987720f616edbc1594ea0c5c79811afeea18b6b1917c8a"
          "d32a4552d858f8f360a8c2fd57955b577b9e84469f4c5fc148a74ce839306c9124e1983f5b3be41fe36dffe5"
          "e4a0bb55a9c7ecd37fa4ace8"));

  check_tamper_and_zeroize<Aes128Ops>(mb_key, nonce);
}

// RFC 8452 Appendix C.2 (AEAD_AES_256_GCM_SIV) + multi-block cross-check.
KTEST(AesGcmSiv, aes256_matches_rfc8452_vectors_and_rejects_tampering) {
  constexpr auto key = from_hex<32>(
      "01000000000000000000000000000000"
      "00000000000000000000000000000000");
  constexpr auto nonce = from_hex<12>("030000000000000000000000");

  check_vector<Aes256Ops>(key, nonce, {}, {}, from_hex<16>("07f5f4169bbf55a8400cd47ea6fd400f"));
  check_vector<Aes256Ops>(key, nonce, {}, from_hex<8>("0100000000000000"),
                          from_hex<24>("c2ef328e5c71c83b843122130f7364b761e0b97427e3df28"));
  check_vector<Aes256Ops>(
      key, nonce, {}, from_hex<16>("01000000000000000000000000000000"),
      from_hex<32>("85a01b63025ba19b7fd3ddfc033b3e76c9eac6fa700942702e90862383c6c366"));
  check_vector<Aes256Ops>(
      key, nonce, from_hex<18>("010000000000000000000000000000000200"),
      from_hex<20>("0300000000000000000000000000000004000000"),
      from_hex<36>("43dd0163cdb48f9fe3212bf61b201976067f342bb879ad976d8242acc188ab59cabfe307"));

  constexpr auto mb_key = from_hex<32>(
      "0102030405060708090a0b0c0d0e0f10"
      "1112131415161718191a1b1c1d1e1f20");
  fill_patterns();
  check_vector<Aes256Ops>(
      mb_key, nonce, std::span{g_aad}.first(145), std::span{g_src}.first(260),
      from_hex<276>(
          "54e5b89e190e85d7cd8491530b67bbd7cf746dace6fb38623d4e4fdcbc1965c59639db59ed8ec29623e52469"
          "fda4808af8336e5f3d2347f0ac81a93c4775883c6f56763c369c3bf51c46c08fee79217ef6c480c02ae3d2e9"
          "5735fdfa01a6de47d2fd3da96b077f20550f1173b58054755002ef395b32b108b48972c01ae36189d59d3b20"
          "f4387aa8122f8083bbb2b0a3386a7b471f19cf9631ab2d8cb513c513669e1588f172d7c4e1ae72c8520eda95"
          "5e18ee708c59f173e36c516c733acfc0c5ec9788befce04783a0ccce1bc6e9674fedcc314baa45ee30eb37dc"
          "713f1de53fa48f6b1581503ffad3421e30da1a2c09e58f736ef85eed9cb28478d034b981c032c4f4c42a346e"
          "c8d18f4b4eec7fbd5ec56ced"));

  check_tamper_and_zeroize<Aes256Ops>(mb_key, nonce);
}

// In-process differential test proving all available SIMD tiers == scalar fallback.
KTEST(CryptoSimd, simd_tiers_match_scalar_bit_for_bit) {
  if constexpr (!isa::kSimdCompiled) {
    return;
  }

  fill_patterns();
  constexpr auto key32 = from_hex<32>(
      "00112233445566778899aabbccddeeff"
      "102132435465768798a9bacbdcedfe0f");
  constexpr auto key16 = from_hex<16>("00112233445566778899aabbccddeeff");
  constexpr auto nonce12 = from_hex<12>("a0b1c2d3e4f5061728394a5b");
  constexpr auto nonce24 = from_hex<24>("a0b1c2d3e4f5061728394a5b6c7d8e9f0011223344556677");

  std::uint32_t hw = isa::hw_mask();
  const std::array<std::uint32_t, 3> tiers = {
      hw,
      isa::bit(isa::FeatureBit::Sse2) | isa::bit(isa::FeatureBit::Ssse3) |
          isa::bit(isa::FeatureBit::Sse41) | isa::bit(isa::FeatureBit::Aes) |
          isa::bit(isa::FeatureBit::Pclmul),
      isa::bit(isa::FeatureBit::Sse2) | isa::bit(isa::FeatureBit::Ssse3) |
          isa::bit(isa::FeatureBit::Sse41),
  };

  constexpr std::array<std::size_t, 12> kLengths = {0,  1,   15,  16,  17,   63,
                                                    64, 129, 256, 513, 4096, 8200};
  for (std::size_t len : kLengths) {
    std::size_t align_off = len % 15;
    auto aad = std::span{g_aad}.first(len % g_aad.size());
    auto src = std::span{g_src}.first(len);
    auto scal_buf = std::span{g_buf_a}.subspan(align_off, len);
    auto simd_buf = std::span{g_buf_b}.subspan(align_off, len);

    // AES-256-GCM-SIV differential.
    aes256::Tag a256_scal_tag{};
    {
      isa::ScopedRuntimeMask force_scalar{0};
      if (len > 0) std::memcpy(scal_buf.data(), src.data(), len);
      aes256::seal_in_place(key32, nonce12, aad, scal_buf, a256_scal_tag);
    }

    for (std::uint32_t mask : tiers) {
      isa::ScopedRuntimeMask tier{mask};
      if (len > 0) std::memcpy(simd_buf.data(), src.data(), len);
      aes256::Tag t{};
      aes256::seal_in_place(key32, nonce12, aad, simd_buf, t);
      KREQUIRE_BYTES_EQ(simd_buf, scal_buf);
      KREQUIRE_BYTES_EQ(std::span<const std::byte>{t}, std::span<const std::byte>{a256_scal_tag});
      KREQUIRE(aes256::verify_tag(key32, nonce12, aad, simd_buf, t));
      KREQUIRE(aes256::open_in_place(key32, nonce12, aad, simd_buf, t));
      if (len > 0) KREQUIRE_BYTES_EQ(simd_buf, src);
    }

    // AES-128-GCM-SIV differential (sample subset of lengths).
    if (len <= 513 || len == 4096) {
      aes128::Tag a128_scal_tag{};
      {
        isa::ScopedRuntimeMask force_scalar{0};
        if (len > 0) std::memcpy(scal_buf.data(), src.data(), len);
        aes128::seal_in_place(key16, nonce12, aad, scal_buf, a128_scal_tag);
      }

      for (std::uint32_t mask : tiers) {
        isa::ScopedRuntimeMask tier{mask};
        if (len > 0) std::memcpy(simd_buf.data(), src.data(), len);
        aes128::Tag t{};
        aes128::seal_in_place(key16, nonce12, aad, simd_buf, t);
        KREQUIRE_BYTES_EQ(simd_buf, scal_buf);
        KREQUIRE_BYTES_EQ(std::span<const std::byte>{t}, std::span<const std::byte>{a128_scal_tag});
        KREQUIRE(aes128::open_in_place(key16, nonce12, aad, simd_buf, t));
        if (len > 0) KREQUIRE_BYTES_EQ(simd_buf, src);
      }
    }

    // ChaCha20 + counter wraparound differential.
    constexpr std::uint32_t kCtr = 0xFFFFFFFCu;
    {
      isa::ScopedRuntimeMask force_scalar{0};
      chacha20::keystream(key32, kCtr, nonce12, scal_buf);
    }

    for (std::uint32_t mask : tiers) {
      isa::ScopedRuntimeMask tier{mask};
      chacha20::keystream(key32, kCtr, nonce12, simd_buf);
      KREQUIRE_BYTES_EQ(simd_buf, scal_buf);
    }

    // Poly1305 & XChaCha20-Poly1305 differential.
    poly1305::Tag p_scal{};
    {
      isa::ScopedRuntimeMask force_scalar{0};
      poly1305::Mac mac{key32};
      mac.update(src);
      mac.finalize(p_scal);
    }

    for (std::uint32_t mask : tiers) {
      isa::ScopedRuntimeMask tier{mask};
      poly1305::Tag p_simd{};
      poly1305::Mac mac{key32};
      mac.update(src);
      mac.finalize(p_simd);
      KREQUIRE_BYTES_EQ(std::span<const std::byte>{p_simd}, std::span<const std::byte>{p_scal});
    }

    xcp::Tag x_scal_tag{};
    {
      isa::ScopedRuntimeMask force_scalar{0};
      if (len > 0) std::memcpy(scal_buf.data(), src.data(), len);
      xcp::seal_in_place(key32, nonce24, aad, scal_buf, x_scal_tag);
    }

    for (std::uint32_t mask : tiers) {
      isa::ScopedRuntimeMask tier{mask};
      if (len > 0) std::memcpy(simd_buf.data(), src.data(), len);
      xcp::Tag t{};
      xcp::seal_in_place(key32, nonce24, aad, simd_buf, t);
      KREQUIRE_BYTES_EQ(simd_buf, scal_buf);
      KREQUIRE_BYTES_EQ(std::span<const std::byte>{t}, std::span<const std::byte>{x_scal_tag});
    }

    // BLAKE3 & BLAKE2b differential.
    std::array<std::byte, 32> b3_scal{};
    std::array<std::byte, 64> b2_scal{};
    {
      isa::ScopedRuntimeMask force_scalar{0};
      Blake3::hash(b3_scal, src);
      Blake2b::hash(b2_scal, src);
    }

    for (std::uint32_t mask : tiers) {
      isa::ScopedRuntimeMask tier{mask};
      std::array<std::byte, 32> b3_simd{};
      std::array<std::byte, 64> b2_simd{};
      Blake3::hash(b3_simd, src);
      Blake2b::hash(b2_simd, src);
      KREQUIRE_BYTES_EQ(std::span<const std::byte>{b3_simd}, std::span<const std::byte>{b3_scal});
      KREQUIRE_BYTES_EQ(std::span<const std::byte>{b2_simd}, std::span<const std::byte>{b2_scal});
    }
  }
}
}  // namespace ktest::crypto
