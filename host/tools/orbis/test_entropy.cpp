#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <vector>

import std;
import erebus.entropy;
import erebus.simd;

namespace {
namespace ent = ulib::entropy;
namespace isa = ulib::simd::isa;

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

std::uint32_t rng_next(std::uint32_t& s) noexcept {
  s ^= s << 13;
  s ^= s >> 17;
  s ^= s << 5;
  return s;
}

void test_histogram_and_uniform() {
  const std::vector<std::size_t> lens = {
      0, 1, 2, 7, 8, 15, 16, 17, 31, 32, 33, 63, 64, 65, 127, 255, 256, 1024, 4096, 16384,
  };
  const std::array<std::uint32_t, 4> tiers = {
      0u,
      isa::bit(isa::FeatureBit::Sse2),
      isa::bit(isa::FeatureBit::Sse2) | isa::bit(isa::FeatureBit::Avx2),
      isa::bit(isa::FeatureBit::Sse2) | isa::bit(isa::FeatureBit::Avx2) |
          isa::bit(isa::FeatureBit::Bmi2),
  };

  for (std::size_t len : lens) {
    std::vector<std::byte> buf(len, std::byte{0x42});
    for (std::uint32_t tm : tiers) {
      isa::ScopedRuntimeMask m{tm};
      CHECK(ent::histogram::is_uniform_bytes(buf));
    }

    if (len >= 2) {
      buf[len / 2] = std::byte{0x43};
      for (std::uint32_t tm : tiers) {
        isa::ScopedRuntimeMask m{tm};
        CHECK(!ent::histogram::is_uniform_bytes(buf));
      }
    }

    std::uint32_t rng = static_cast<std::uint32_t>(0xABCDEF01u ^ len);
    for (std::size_t i = 0; i < len; ++i) {
      buf[i] = static_cast<std::byte>(rng_next(rng) & 0xFFu);
    }

    ent::histogram::HistogramStats ref{};
    {
      isa::ScopedRuntimeMask m{0};
      ref = ent::histogram::count_bytes(buf);
    }

    for (std::uint32_t tm : tiers) {
      isa::ScopedRuntimeMask m{tm};
      auto got = ent::histogram::count_bytes(buf);
      CHECK(got.total == ref.total);
      CHECK(got.unique_symbols == ref.unique_symbols);
      CHECK(got.max_symbol == ref.max_symbol);
      CHECK(got.max_count == ref.max_count);
      CHECK(got.is_uniform == ref.is_uniform);
      CHECK(got.counts == ref.counts);
    }
  }
}

void test_fse_stress() {
  std::uint32_t rng = 0x55AA1234u;
  for (std::size_t len :
       {std::size_t{2}, std::size_t{3}, std::size_t{4}, std::size_t{5}, std::size_t{19},
        std::size_t{63}, std::size_t{255}, std::size_t{1024}, std::size_t{4096}}) {
    std::vector<std::byte> src(len);
    for (std::size_t i = 0; i < len; ++i) {
      std::uint32_t r = rng_next(rng) % 100u;
      std::uint8_t s =
          (r < 45u) ? 0u : (r < 75u ? 1u : (r < 90u ? 2u : static_cast<std::uint8_t>(r)));
      src[i] = static_cast<std::byte>(s);
    }

    src[0] = std::byte{0};
    src[1] = std::byte{99};

    std::vector<std::byte> comp(len * 2 + 512);
    std::vector<std::byte> out(len);

    auto c1 = ent::fse::compress_1x(src, comp, 11);
    CHECK(c1.has_value());
    auto d1 = ent::fse::decompress_1x(std::span<const std::byte>{comp.data(), *c1}, out, 11);
    CHECK(d1.has_value() && *d1 == len);
    CHECK(std::memcmp(src.data(), out.data(), len) == 0);

    std::fill(out.begin(), out.end(), std::byte{0});
    auto c2 = ent::fse::compress_2x(src, comp, 11);
    CHECK(c2.has_value());
    auto d2 = ent::fse::decompress_2x(std::span<const std::byte>{comp.data(), *c2}, out, 11);
    CHECK(d2.has_value() && *d2 == len);
    CHECK(std::memcmp(src.data(), out.data(), len) == 0);

    // Reject single-byte or empty inputs.
    CHECK(!ent::fse::compress_1x(std::span<const std::byte>{src.data(), 1}, comp).has_value());
    CHECK(!ent::fse::compress_2x(std::span<const std::byte>{src.data(), 1}, comp).has_value());
    CHECK(!ent::fse::decompress_2x(std::span<const std::byte>{}, out).has_value());
  }

  // Regression: skewed stream containing symbol 0xFF (sym_count == 256).
  std::vector<std::byte> skewed(99, std::byte{0xFF});
  skewed[0] = std::byte{'a'};
  skewed[1] = std::byte{'b'};
  skewed[2] = std::byte{'a'};
  skewed[96] = std::byte{'%'};
  skewed[97] = std::byte{'b'};
  skewed[98] = std::byte{'b'};
  std::vector<std::byte> comp(512);
  std::vector<std::byte> out(skewed.size());
  auto sc1 = ent::fse::compress_1x(skewed, comp, 11);
  CHECK(sc1.has_value());
  auto sd1 = ent::fse::decompress_1x(std::span<const std::byte>{comp.data(), *sc1}, out, 11);
  CHECK(sd1.has_value() && *sd1 == skewed.size());
  CHECK(std::memcmp(skewed.data(), out.data(), skewed.size()) == 0);
  std::fill(out.begin(), out.end(), std::byte{0});
  auto sc2 = ent::fse::compress_2x(skewed, comp, 11);
  CHECK(sc2.has_value());
  auto sd2 = ent::fse::decompress_2x(std::span<const std::byte>{comp.data(), *sc2}, out, 11);
  CHECK(sd2.has_value() && *sd2 == skewed.size());
  CHECK(std::memcmp(skewed.data(), out.data(), skewed.size()) == 0);
}

void test_huffman_stress_and_simd() {
  const std::array<std::uint32_t, 3> tiers = {
      0u,
      isa::bit(isa::FeatureBit::Sse2),
      isa::bit(isa::FeatureBit::Sse2) | isa::bit(isa::FeatureBit::Avx2) |
          isa::bit(isa::FeatureBit::Bmi2),
  };

  for (std::size_t max_sym : {std::size_t{2}, std::size_t{16}, std::size_t{127}, std::size_t{128},
                              std::size_t{200}, std::size_t{255}}) {
    std::size_t len = 4096;
    std::vector<std::byte> src(len);
    std::uint32_t rng = static_cast<std::uint32_t>(0x77770001u + max_sym);
    for (std::size_t i = 0; i < len; ++i) {
      if (i <= max_sym) {
        src[i] = static_cast<std::byte>(i);
      } else {
        std::uint32_t r = rng_next(rng) & 15u;
        src[i] = static_cast<std::byte>((r < 8u) ? (r % (max_sym + 1)) : (max_sym - (r & 1u)));
      }
    }

    ent::huffman::EncodeTable enc{};
    CHECK(enc.build_from_data(src));
    CHECK(enc.max_sym == max_sym);

    std::array<std::byte, 256> hdr{};
    auto hlen = enc.write_header(hdr);
    CHECK(hlen.has_value());
    if (max_sym > 127) {
      CHECK(std::to_integer<std::uint8_t>(hdr[0]) < 128u);
    }

    std::vector<std::byte> c1(len * 2 + 128);
    std::vector<std::byte> c4(len * 2 + 128);
    auto c1_len = enc.encode_1x(src, c1);
    auto c4_len = enc.encode_4x(src, c4);
    CHECK(c1_len.has_value() && c4_len.has_value());

    std::vector<std::byte> out(len);
    for (std::uint32_t tm : tiers) {
      isa::ScopedRuntimeMask m{tm};
      ent::huffman::DecodeTable dec{};
      auto rlen = dec.read_header(std::span<const std::byte>{hdr.data(), *hlen});
      CHECK(rlen.has_value() && *rlen == *hlen);

      std::fill(out.begin(), out.end(), std::byte{0xEE});
      CHECK(dec.decode_1x(std::span<const std::byte>{c1.data(), *c1_len}, out));
      CHECK(std::memcmp(src.data(), out.data(), len) == 0);

      std::fill(out.begin(), out.end(), std::byte{0xDD});
      CHECK(dec.decode_4x(std::span<const std::byte>{c4.data(), *c4_len}, out));
      CHECK(std::memcmp(src.data(), out.data(), len) == 0);
    }
  }
}
}  // namespace

int main() {
  test_histogram_and_uniform();
  test_fse_stress();
  test_huffman_stress_and_simd();
  std::printf("host_entropy_tests: %d checks passed\n", g_checks);
  return 0;
}
