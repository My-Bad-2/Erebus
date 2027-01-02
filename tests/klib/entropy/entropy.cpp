#include <macros/compiler.h>

#include <macros/ktest.hpp>

import std;
import erebus.entropy;
import erebus.ktest;
import erebus.libc;
import erebus.simd;

namespace ktest::entropy_tests {
namespace {
namespace ent = KLIB_NAMESPACE::entropy;
namespace isa = KLIB_NAMESPACE::simd::isa;

constexpr std::size_t kMaxBuf = 2048;
alignas(64) std::byte g_src[kMaxBuf + 64];
alignas(64) std::byte g_comp[kMaxBuf * 2 + 256];
alignas(64) std::byte g_out[kMaxBuf + 64];
ent::fse::DecodeTable<9> g_fse_dec{};
ent::huffman::DecodeTable g_huff_dec{};
ent::huffman::EncodeTable g_huff_enc{};

std::uint32_t next_rng(std::uint32_t& s) noexcept {
  s ^= s << 13;
  s ^= s >> 17;
  s ^= s << 5;
  return s;
}

void fill_skewed_256(std::span<std::byte> buf) noexcept {
  std::uint32_t rng = 0x13579BDFu;
  for (std::size_t i = 0; i < buf.size(); ++i) {
    // Emit all 256 byte values while heavily biasing low/high buckets so Huffman+FSE compresses.
    if ((i & 7u) == 0) {
      buf[i] = static_cast<std::byte>(i / 8u);
    } else {
      std::uint32_t r = next_rng(rng) & 15u;
      std::uint8_t sym =
          (r < 6u) ? static_cast<std::uint8_t>(r) : static_cast<std::uint8_t>(240u + (r - 6u));
      buf[i] = static_cast<std::byte>(sym);
    }
  }
}
}  // namespace

KTEST(Entropy, bitstream_roundtrip_and_bounds) {
  std::array<std::byte, 64> buf{};
  ent::bitstream::ForwardBitWriter bw{buf};

  constexpr std::array<std::pair<std::uint32_t, std::uint8_t>, 8> kItems = {{
      {0u, 0},
      {1u, 1},
      {0x5u, 3},
      {0xABCu, 12},
      {0x12345u, 17},
      {0xDEADBEEFu, 32},
      {0x7u, 4},
      {0u, 5},
  }};

  for (auto [val, bits] : kItems) {
    KREQUIRE(bw.write_bits(val, bits));
  }

  auto written = bw.finish_with_sentinel();
  KREQUIRE(written.has_value());

  ent::bitstream::ReverseBitReader br{};
  KREQUIRE(br.init(std::span<const std::byte>{buf.data(), *written}));
  for (std::size_t i = kItems.size(); i > 0; --i) {
    auto [expected, bits] = kItems[i - 1];
    std::uint32_t got = 0;
    KREQUIRE(br.read_bits(bits, got));
    KREQUIRE_EQ(got, expected);
  }

  KREQUIRE_EQ(br.bits_left(), std::size_t{0});

  // Empty and zero-last-byte streams must be rejected.
  KEXPECT(!br.init(std::span<const std::byte>{}));
  std::array<std::byte, 2> zero_end = {std::byte{0xFF}, std::byte{0x00}};
  KEXPECT(!br.init(zero_end));

  // ForwardBitWriter zero-padded + ForwardBitReader roundtrip.
  buf.fill(std::byte{0});
  ent::bitstream::ForwardBitWriter fbw{buf};
  KREQUIRE(fbw.write_bits(0x3u, 2));
  KREQUIRE(fbw.write_bits(0x1F5u, 9));
  KREQUIRE(fbw.write_bits(0xCAFEBABEu, 32));
  auto fbytes = fbw.finish_zero_padded();
  KREQUIRE(fbytes.has_value());

  ent::bitstream::ForwardBitReader fbr{std::span<const std::byte>{buf.data(), *fbytes}};
  std::uint32_t v = 0;
  KREQUIRE(fbr.read_bits(2, v) && v == 0x3u);
  KREQUIRE(fbr.read_bits(9, v) && v == 0x1F5u);
  KREQUIRE(fbr.read_bits(32, v) && v == 0xCAFEBABEu);
}

KTEST(Entropy, histogram_and_uniform_simd_differential) {
  constexpr std::array<std::size_t, 12> kLens = {
      0, 1, 7, 15, 16, 31, 32, 63, 64, 127, 255, 1024,
  };

  for (std::size_t len : kLens) {
    std::span<std::byte> s{g_src, len};
    for (std::size_t i = 0; i < len; ++i) {
      s[i] = static_cast<std::byte>(0x5Au);
    }

    KREQUIRE(ent::histogram::is_uniform_bytes(s));
    auto h_ref = [&]() {
      isa::ScopedRuntimeMask m{0};
      return ent::histogram::count_bytes(s);
    }();
    KREQUIRE_EQ(h_ref.total, len);
    KREQUIRE(h_ref.is_uniform);

    if (len >= 2) {
      s[len - 1] = static_cast<std::byte>(0x5Bu);
      KREQUIRE(!ent::histogram::is_uniform_bytes(s));
      s[len - 1] = static_cast<std::byte>(0x5Au);
      s[0] = static_cast<std::byte>(0x5Cu);
      KREQUIRE(!ent::histogram::is_uniform_bytes(s));
      s[len / 2] = static_cast<std::byte>(0x5Du);
    }

    fill_skewed_256(s);
    ent::histogram::HistogramStats ref{};
    bool u_ref = false;
    {
      isa::ScopedRuntimeMask m{0};
      ref = ent::histogram::count_bytes(s);
      u_ref = ent::histogram::is_uniform_bytes(s);
    }

    const std::array<std::uint32_t, 2> tiers = {
        isa::bit(isa::FeatureBit::Sse2),
        isa::bit(isa::FeatureBit::Sse2) | isa::bit(isa::FeatureBit::Avx2),
    };
    for (std::uint32_t tm : tiers) {
      isa::ScopedRuntimeMask m{tm};
      auto got = ent::histogram::count_bytes(s);
      KREQUIRE_EQ(got.total, ref.total);
      KREQUIRE_EQ(got.unique_symbols, ref.unique_symbols);
      KREQUIRE_EQ(got.max_symbol, ref.max_symbol);
      KREQUIRE_EQ(got.max_count, ref.max_count);
      KREQUIRE_EQ(got.is_uniform, ref.is_uniform);
      KREQUIRE(got.counts == ref.counts);
      KREQUIRE_EQ(ent::histogram::is_uniform_bytes(s), u_ref);
    }
  }
}

KTEST(Entropy, fse_normalize_ncount_and_1x_2x_roundtrip) {
  constexpr std::array<std::size_t, 7> kLens = {2, 3, 4, 5, 17, 64, 512};
  for (std::size_t len : kLens) {
    std::span<std::byte> src{g_src, len};
    std::uint32_t rng = static_cast<std::uint32_t>(0x9E3779B9u + len);
    for (std::size_t i = 0; i < len; ++i) {
      std::uint32_t r = next_rng(rng) & 7u;
      src[i] = static_cast<std::byte>((r < 4u) ? 0u : (r < 6u ? 1u : (r == 6u ? 2u : 12u)));
    }

    if (len >= 2) {
      src[0] = std::byte{0};
      src[1] = std::byte{12};
    }

    auto stats = ent::histogram::count_bytes(src);
    std::uint8_t log = ent::fse::optimal_table_log(len, stats.max_symbol, 9);
    std::array<std::int16_t, 256> norm{};
    KREQUIRE(ent::fse::normalize_counts(stats.counts, len, stats.max_symbol, log, norm));

    std::uint32_t sum = 0;
    for (std::size_t s = 0; s <= stats.max_symbol; ++s) {
      sum += (norm[s] == -1) ? 1u : static_cast<std::uint32_t>(norm[s]);
    }

    KREQUIRE_EQ(sum, std::uint32_t{1} << log);

    std::array<std::byte, 128> hdr{};
    auto hlen = ent::fse::write_ncount_header(norm, stats.max_symbol, log, hdr);
    KREQUIRE(hlen.has_value());

    auto rlen = ent::fse::read_ncount_header<9>(std::span<const std::byte>{hdr.data(), *hlen},
                                                stats.max_symbol, g_fse_dec);
    KREQUIRE(rlen.has_value() && *rlen == *hlen && g_fse_dec.valid);

    // 1x roundtrip
    auto c1 = ent::fse::compress_1x(src, std::span<std::byte>{g_comp, sizeof(g_comp)}, 9);
    KREQUIRE(c1.has_value());
    auto d1 = ent::fse::decompress_1x(std::span<const std::byte>{g_comp, *c1},
                                      std::span<std::byte>{g_out, len}, 9);
    KREQUIRE(d1.has_value() && *d1 == len);
    KREQUIRE(std::memcmp(src.data(), g_out, len) == 0);

    // 2x interleaved roundtrip (even & odd lengths)
    auto c2 = ent::fse::compress_2x(src, std::span<std::byte>{g_comp, sizeof(g_comp)}, 9);
    KREQUIRE(c2.has_value());
    auto d2 = ent::fse::decompress_2x(std::span<const std::byte>{g_comp, *c2},
                                      std::span<std::byte>{g_out, len}, 9);
    KREQUIRE(d2.has_value() && *d2 == len);
    KREQUIRE(std::memcmp(src.data(), g_out, len) == 0);
  }

  // Adversarial truncated NCount header must fail cleanly.
  std::array<std::byte, 1> trunc = {std::byte{0x04}};
  KEXPECT(!ent::fse::read_ncount_header<9>(trunc, 50, g_fse_dec).has_value());
}

KTEST(Entropy, huffman_full_256_kraft_limit_and_simd_differential) {
  std::span<std::byte> src{g_src, 2048};
  fill_skewed_256(src);

  KREQUIRE(g_huff_enc.build_from_data(src));
  KREQUIRE(g_huff_enc.max_sym > 128u);

  std::array<std::byte, 256> hdr{};
  auto hlen = g_huff_enc.write_header(hdr);
  KREQUIRE(hlen.has_value());
  // max_sym > 127 must emit FSE-compressed Huffman weights (header byte < 128).
  KREQUIRE(std::to_integer<std::uint8_t>(hdr[0]) < 128u);

  auto c1 = g_huff_enc.encode_1x(src, std::span<std::byte>{g_comp, sizeof(g_comp)});
  KREQUIRE(c1.has_value());

  auto rlen = g_huff_dec.read_header(std::span<const std::byte>{hdr.data(), *hlen});
  KREQUIRE(rlen.has_value() && *rlen == *hlen);
  KREQUIRE(g_huff_dec.decode_1x(std::span<const std::byte>{g_comp, *c1},
                                std::span<std::byte>{g_out, src.size()}));
  KREQUIRE(std::memcmp(src.data(), g_out, src.size()) == 0);

  auto c4 = g_huff_enc.encode_4x(src, std::span<std::byte>{g_comp, sizeof(g_comp)});
  KREQUIRE(c4.has_value());

  const std::array<std::uint32_t, 3> tiers = {
      0u,
      isa::bit(isa::FeatureBit::Sse2),
      isa::bit(isa::FeatureBit::Sse2) | isa::bit(isa::FeatureBit::Avx2) |
          isa::bit(isa::FeatureBit::Bmi2),
  };
  for (std::uint32_t tm : tiers) {
    isa::ScopedRuntimeMask m{tm};
    std::memset(g_out, 0xCC, src.size());
    auto tr = g_huff_dec.read_header(std::span<const std::byte>{hdr.data(), *hlen});
    KREQUIRE(tr.has_value() && *tr == *hlen);
    KREQUIRE(g_huff_dec.decode_4x(std::span<const std::byte>{g_comp, *c4},
                                  std::span<std::byte>{g_out, src.size()}));
    KREQUIRE(std::memcmp(src.data(), g_out, src.size()) == 0);
  }

  // Forced Kraft depth limiting (> 11 bits with Fibonacci-like counts).
  std::array<std::uint32_t, 256> fib{};
  fib[0] = 1;
  fib[1] = 1;
  for (std::size_t i = 2; i < 20; ++i) {
    fib[i] = fib[i - 1] + fib[i - 2];
  }

  KREQUIRE(g_huff_enc.build_from_counts(fib));
  KREQUIRE(g_huff_enc.max_bits <= ent::huffman::MAX_BITS);
  auto fh = g_huff_enc.write_header(hdr);
  KREQUIRE(fh.has_value());
  KREQUIRE(g_huff_dec.read_header(std::span<const std::byte>{hdr.data(), *fh}).has_value());
}
}  // namespace ktest::entropy_tests
