#include <cstdio>
#include <cstdlib>
#include <cstring>

import std;
import erebus.crypto;
import erebus.simd;

namespace {
namespace aes128 = ulib::crypto::aes128_gcm_siv;
namespace aes256 = ulib::crypto::aes256_gcm_siv;
namespace chacha20 = ulib::crypto::chacha20;
namespace poly1305 = ulib::crypto::poly1305;
namespace cp = ulib::crypto::chacha20_poly1305;
namespace xcp = ulib::crypto::xchacha20_poly1305;
namespace isa = ulib::simd::isa;
using ulib::crypto::Blake2b;
using ulib::crypto::Blake3;

struct Aes128Ops {
  using KeyView = aes128::KeyView;
  using NonceView = aes128::NonceView;
  using Tag = aes128::Tag;
  using TagView = aes128::TagView;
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
  using KeyView = aes256::KeyView;
  using NonceView = aes256::NonceView;
  using Tag = aes256::Tag;
  using TagView = aes256::TagView;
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

int g_checks = 0;

void fail(const char* msg, const char* file, int line) noexcept {
  std::fprintf(stderr, "FAIL %s:%d: %s\n", file, line, msg);
  std::exit(1);
}

#define CHECK(cond)                               \
  do {                                            \
    if (!(cond)) fail(#cond, __FILE__, __LINE__); \
    ++g_checks;                                   \
  } while (0)

constexpr std::byte hex_val(char c) noexcept {
  if (c >= '0' && c <= '9') return static_cast<std::byte>(c - '0');
  return static_cast<std::byte>(c - 'a' + 10);
}

template <std::size_t N>
consteval std::array<std::byte, N> from_hex(const char (&s)[2 * N + 1]) noexcept {
  std::array<std::byte, N> out{};
  for (std::size_t i = 0; i < N; ++i) {
    out[i] = static_cast<std::byte>((std::to_integer<unsigned>(hex_val(s[2 * i])) << 4) |
                                    std::to_integer<unsigned>(hex_val(s[2 * i + 1])));
  }

  return out;
}

bool bytes_eq(std::span<const std::byte> a, std::span<const std::byte> b) noexcept {
  return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size()) == 0);
}

template <typename Aead>
void check_kat(typename Aead::KeyView key, typename Aead::NonceView nonce,
               std::span<const std::byte> aad, std::span<const std::byte> pt,
               std::span<const std::byte> expected) noexcept {
  std::vector<std::byte> buf(pt.begin(), pt.end());
  typename Aead::Tag tag{};
  Aead::seal_in_place(key, nonce, aad, buf, tag);
  CHECK(bytes_eq(buf, expected.first(pt.size())));
  CHECK(bytes_eq(tag, expected.subspan(pt.size(), 16)));
  CHECK(Aead::verify_tag(key, nonce, aad, buf, tag));
  CHECK(Aead::open_in_place(key, nonce, aad, buf, tag));
  CHECK(bytes_eq(buf, pt));
}

template <typename Aead>
void check_tamper(typename Aead::KeyView key, typename Aead::NonceView nonce) noexcept {
  std::array<std::byte, 20> aad{};
  std::array<std::byte, 160> pt{};
  for (std::size_t i = 0; i < aad.size(); ++i) aad[i] = static_cast<std::byte>(i + 1);
  for (std::size_t i = 0; i < pt.size(); ++i) pt[i] = static_cast<std::byte>(0x5A ^ i);

  std::array<std::byte, 160> ct = pt;
  typename Aead::Tag tag{};
  Aead::seal_in_place(key, nonce, aad, ct, tag);

  auto is_zero = [](std::span<const std::byte> s) {
    for (std::byte b : s) {
      if (b != std::byte{0}) return false;
    }

    return true;
  };

  auto work = ct;
  auto bad_tag = tag;
  bad_tag[0] ^= std::byte{1};
  CHECK(!Aead::verify_tag(key, nonce, aad, ct, bad_tag));
  CHECK(!Aead::open_in_place(key, nonce, aad, work, bad_tag));
  CHECK(is_zero(work));

  work = ct;
  work[80] ^= std::byte{0x40};
  CHECK(!Aead::open_in_place(key, nonce, aad, work, tag));
  CHECK(is_zero(work));

  work = ct;
  auto bad_aad = aad;
  bad_aad[3] ^= std::byte{0x80};
  CHECK(!Aead::open_in_place(key, nonce, bad_aad, work, tag));
  CHECK(is_zero(work));

  work = ct;
  std::array<std::byte, 12> bad_nonce{};
  for (std::size_t i = 0; i < bad_nonce.size(); ++i) bad_nonce[i] = nonce[i];
  bad_nonce[11] ^= std::byte{1};
  CHECK(!Aead::open_in_place(key, bad_nonce, aad, work, tag));
  CHECK(is_zero(work));
}
}  // namespace

int main() {
  std::printf("host_crypto_tests: hw_mask=0x%x\n", isa::hw_mask());

  constexpr auto k128 = from_hex<16>("01000000000000000000000000000000");
  constexpr auto k256 = from_hex<32>(
      "01000000000000000000000000000000"
      "00000000000000000000000000000000");
  constexpr auto n12 = from_hex<12>("030000000000000000000000");
  constexpr auto n24 = from_hex<24>("a0b1c2d3e4f5061728394a5b6c7d8e9f0011223344556677");

  check_kat<Aes128Ops>(k128, n12, {}, {}, from_hex<16>("dc20e2d83f25705bb49e439eca56de25"));
  check_kat<Aes128Ops>(k128, n12, {}, from_hex<8>("0100000000000000"),
                       from_hex<24>("b5d839330ac7b786578782fff6013b815b287c22493a364c"));
  check_kat<Aes128Ops>(
      k128, n12, from_hex<18>("010000000000000000000000000000000200"),
      from_hex<20>("0300000000000000000000000000000004000000"),
      from_hex<36>("6bb0fecf5ded9b77f902c7d5da236a4391dd029724afc9805e976f451e6d87f6fe106514"));

  check_kat<Aes256Ops>(k256, n12, {}, {}, from_hex<16>("07f5f4169bbf55a8400cd47ea6fd400f"));
  check_kat<Aes256Ops>(k256, n12, {}, from_hex<8>("0100000000000000"),
                       from_hex<24>("c2ef328e5c71c83b843122130f7364b761e0b97427e3df28"));
  check_kat<Aes256Ops>(
      k256, n12, from_hex<18>("010000000000000000000000000000000200"),
      from_hex<20>("0300000000000000000000000000000004000000"),
      from_hex<36>("43dd0163cdb48f9fe3212bf61b201976067f342bb879ad976d8242acc188ab59cabfe307"));

  check_tamper<Aes128Ops>(k128, n12);
  check_tamper<Aes256Ops>(k256, n12);

  // Differential matrix: every available SIMD tier vs pure scalar across lengths & alignments.
  constexpr std::array<std::size_t, 24> kLengths = {
      0,  1,   7,   15,  16,  17,  31,  32,   47,   48,   63,   64,
      65, 127, 128, 129, 255, 256, 513, 1024, 1025, 4096, 4111, 8200,
  };
  constexpr std::array<std::size_t, 5> kAligns = {0, 1, 3, 7, 15};

  std::uint32_t hw = isa::hw_mask();
  const std::array<std::uint32_t, 3> tiers = {
      hw,
      isa::bit(isa::FeatureBit::Sse2) | isa::bit(isa::FeatureBit::Ssse3) |
          isa::bit(isa::FeatureBit::Sse41) | isa::bit(isa::FeatureBit::Aes) |
          isa::bit(isa::FeatureBit::Pclmul),
      isa::bit(isa::FeatureBit::Sse2) | isa::bit(isa::FeatureBit::Ssse3) |
          isa::bit(isa::FeatureBit::Sse41),
  };

  std::vector<std::byte> src(8200);
  std::vector<std::byte> aad(160);
  for (std::size_t i = 0; i < src.size(); ++i) src[i] = static_cast<std::byte>((i * 29 + 3) & 0xFF);
  for (std::size_t i = 0; i < aad.size(); ++i) aad[i] = static_cast<std::byte>((i * 13 + 7) & 0xFF);

  std::vector<std::byte> buf_scal(8200 + 32);
  std::vector<std::byte> buf_simd(8200 + 32);

  for (std::size_t len : kLengths) {
    std::size_t off = kAligns[len % kAligns.size()];
    const auto a = std::span{aad}.first(len % aad.size());
    const auto s = std::span{src}.first(len);
    auto b_scal = std::span{buf_scal}.subspan(off, len);
    auto b_simd = std::span{buf_simd}.subspan(off, len);

    // AES-256-GCM-SIV
    aes256::Tag t256_scal{};
    {
      isa::ScopedRuntimeMask m{0};
      if (len > 0) std::memcpy(b_scal.data(), s.data(), len);
      aes256::seal_in_place(k256, n12, a, b_scal, t256_scal);
    }

    for (std::uint32_t tm : tiers) {
      isa::ScopedRuntimeMask m{tm};
      if (len > 0) std::memcpy(b_simd.data(), s.data(), len);
      aes256::Tag t{};
      aes256::seal_in_place(k256, n12, a, b_simd, t);
      CHECK(bytes_eq(b_simd, b_scal));
      CHECK(bytes_eq(t, t256_scal));
      CHECK(aes256::verify_tag(k256, n12, a, b_simd, t));
      CHECK(aes256::open_in_place(k256, n12, a, b_simd, t));
      CHECK(bytes_eq(b_simd, s));
    }

    // AES-128-GCM-SIV
    aes128::Tag t128_scal{};
    {
      isa::ScopedRuntimeMask m{0};
      if (len > 0) std::memcpy(b_scal.data(), s.data(), len);
      aes128::seal_in_place(k128, n12, a, b_scal, t128_scal);
    }

    for (std::uint32_t tm : tiers) {
      isa::ScopedRuntimeMask m{tm};
      if (len > 0) std::memcpy(b_simd.data(), s.data(), len);
      aes128::Tag t{};
      aes128::seal_in_place(k128, n12, a, b_simd, t);
      CHECK(bytes_eq(b_simd, b_scal));
      CHECK(bytes_eq(t, t128_scal));
      CHECK(aes128::verify_tag(k128, n12, a, b_simd, t));
      CHECK(aes128::open_in_place(k128, n12, a, b_simd, t));
      CHECK(bytes_eq(b_simd, s));
    }

    // ChaCha20 keystream & xor_stream (counter wraparound at 0xFFFFFFFC)
    constexpr std::uint32_t kCtr = 0xFFFFFFFCu;
    {
      isa::ScopedRuntimeMask m{0};
      chacha20::keystream(k256, kCtr, n12, b_scal);
    }

    for (std::uint32_t tm : tiers) {
      isa::ScopedRuntimeMask m{tm};
      chacha20::keystream(k256, kCtr, n12, b_simd);
      CHECK(bytes_eq(b_simd, b_scal));
    }

    // HChaCha20
    chacha20::Key h_scal{};
    {
      isa::ScopedRuntimeMask m{0};
      chacha20::hchacha20(k256, std::span{n24}.first<16>(), h_scal);
    }

    for (std::uint32_t tm : tiers) {
      isa::ScopedRuntimeMask m{tm};
      chacha20::Key h_simd{};
      chacha20::hchacha20(k256, std::span{n24}.first<16>(), h_simd);
      CHECK(bytes_eq(h_simd, h_scal));
    }

    // Poly1305 & ChaCha20-Poly1305 & XChaCha20-Poly1305
    poly1305::Tag p_scal{};
    {
      isa::ScopedRuntimeMask m{0};
      poly1305::Mac mac{k256};
      mac.update(s);
      mac.finalize(p_scal);
    }

    for (std::uint32_t tm : tiers) {
      isa::ScopedRuntimeMask m{tm};
      poly1305::Tag p_simd{};
      poly1305::Mac mac{k256};
      mac.update(s);
      mac.finalize(p_simd);
      CHECK(bytes_eq(p_simd, p_scal));
    }

    cp::Tag c_scal{};
    {
      isa::ScopedRuntimeMask m{0};
      if (len > 0) std::memcpy(b_scal.data(), s.data(), len);
      cp::seal_in_place(k256, n12, a, b_scal, c_scal);
    }

    for (std::uint32_t tm : tiers) {
      isa::ScopedRuntimeMask m{tm};
      if (len > 0) std::memcpy(b_simd.data(), s.data(), len);
      cp::Tag t{};
      cp::seal_in_place(k256, n12, a, b_simd, t);
      CHECK(bytes_eq(b_simd, b_scal));
      CHECK(bytes_eq(t, c_scal));
    }

    xcp::Tag x_scal{};
    {
      isa::ScopedRuntimeMask m{0};
      if (len > 0) std::memcpy(b_scal.data(), s.data(), len);
      xcp::seal_in_place(k256, n24, a, b_scal, x_scal);
    }

    for (std::uint32_t tm : tiers) {
      isa::ScopedRuntimeMask m{tm};
      if (len > 0) std::memcpy(b_simd.data(), s.data(), len);
      xcp::Tag t{};
      xcp::seal_in_place(k256, n24, a, b_simd, t);
      CHECK(bytes_eq(b_simd, b_scal));
      CHECK(bytes_eq(t, x_scal));
    }

    // BLAKE3 & BLAKE2b
    std::array<std::byte, 32> b3_scal{};
    std::array<std::byte, 64> b2_scal{};
    {
      isa::ScopedRuntimeMask m{0};
      Blake3::hash(b3_scal, s);
      Blake2b::hash(b2_scal, s);
    }

    for (std::uint32_t tm : tiers) {
      isa::ScopedRuntimeMask m{tm};
      std::array<std::byte, 32> b3_simd{};
      std::array<std::byte, 64> b2_simd{};
      Blake3::hash(b3_simd, s);
      Blake2b::hash(b2_simd, s);
      CHECK(bytes_eq(b3_simd, b3_scal));
      CHECK(bytes_eq(b2_simd, b2_scal));
    }
  }

  std::printf("ALL HOST CRYPTO TESTS PASSED (%d checks)\n", g_checks);
  return 0;
}
