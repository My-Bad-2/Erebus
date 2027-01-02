#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

import std;
import erebus.entropy;
import erebus.simd;

namespace {
namespace ent = ulib::entropy;
namespace isa = ulib::simd::isa;

constexpr std::size_t kMaxOut = 4096;

void abort_on(bool cond) noexcept {
  if (cond) {
    __builtin_trap();
  }
}
}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  if (size < 2) {
    return 0;
  }

  std::uint8_t mode = data[0] % 5u;
  auto payload = std::as_bytes(std::span<const std::uint8_t>{data + 1, size - 1});

  if (mode == 0) {
    // Adversarial FSE NCount header + 1x/2x decompression.
    ent::fse::DecodeTable<11> dt{};
    (void)ent::fse::read_ncount_header<11>(payload, 255, dt);

    std::size_t out_len = std::min<std::size_t>(2 + (data[1] * 8u), kMaxOut);
    std::vector<std::byte> out(out_len);
    (void)ent::fse::decompress_1x(payload, out, 11);
    (void)ent::fse::decompress_2x(payload, out, 11);
    return 0;
  }

  if (mode == 1) {
    // FSE 1x & 2x roundtrip.
    std::size_t n = std::min<std::size_t>(payload.size(), kMaxOut);
    auto src = payload.first(n);
    std::vector<std::byte> comp(n * 2 + 512);
    std::vector<std::byte> out(n);

    if (auto c1 = ent::fse::compress_1x(src, comp, 11)) {
      auto d1 = ent::fse::decompress_1x(std::span<const std::byte>{comp.data(), *c1}, out, 11);
      abort_on(!d1 || *d1 != n || std::memcmp(src.data(), out.data(), n) != 0);
    }

    if (auto c2 = ent::fse::compress_2x(src, comp, 11)) {
      std::fill(out.begin(), out.end(), std::byte{0});
      auto d2 = ent::fse::decompress_2x(std::span<const std::byte>{comp.data(), *c2}, out, 11);
      abort_on(!d2 || *d2 != n || std::memcmp(src.data(), out.data(), n) != 0);
    }

    return 0;
  }

  if (mode == 2) {
    // Adversarial Huffman header + 1x/4x decode.
    ent::huffman::DecodeTable dec{};
    auto hlen = dec.read_header(payload);
    if (!hlen || *hlen >= payload.size()) {
      return 0;
    }

    auto streams = payload.subspan(*hlen);
    std::size_t out_len = std::min<std::size_t>(4 + (data[1] * 8u), kMaxOut);
    std::vector<std::byte> out(out_len);
    (void)dec.decode_1x(streams, out);
    (void)dec.decode_4x(streams, out);
    return 0;
  }

  if (mode == 3) {
    // Huffman encode -> decode roundtrip + SIMD-vs-scalar differential check.
    std::size_t n = std::min<std::size_t>(payload.size(), kMaxOut);
    auto src = payload.first(n);
    ent::huffman::EncodeTable enc{};
    if (!enc.build_from_data(src)) {
      return 0;
    }

    std::array<std::byte, 256> hdr{};
    auto hlen = enc.write_header(hdr);
    if (!hlen) {
      return 0;
    }

    std::vector<std::byte> c1(n * 2 + 128);
    std::vector<std::byte> c4(n * 2 + 128);
    std::vector<std::byte> out_scalar(n);
    std::vector<std::byte> out_simd(n);

    if (auto c1_len = enc.encode_1x(src, c1)) {
      std::vector<std::byte> c1_scalar(n * 2 + 128);
      std::optional<std::size_t> c1_scalar_len{};
      {
        isa::ScopedRuntimeMask m{0};
        c1_scalar_len = enc.encode_1x(src, c1_scalar);
        abort_on(!c1_scalar_len || *c1_scalar_len != *c1_len ||
                 std::memcmp(c1_scalar.data(), c1.data(), *c1_len) != 0);

        ent::huffman::DecodeTable dec{};
        auto rlen = dec.read_header(std::span<const std::byte>{hdr.data(), *hlen});
        abort_on(!rlen || *rlen != *hlen);
        abort_on(!dec.decode_1x(std::span<const std::byte>{c1.data(), *c1_len}, out_scalar));
        abort_on(std::memcmp(src.data(), out_scalar.data(), n) != 0);
      }

      ent::huffman::DecodeTable dec{};
      auto rlen = dec.read_header(std::span<const std::byte>{hdr.data(), *hlen});
      abort_on(!rlen || *rlen != *hlen);
      abort_on(!dec.decode_1x(std::span<const std::byte>{c1.data(), *c1_len}, out_simd));
      abort_on(std::memcmp(out_scalar.data(), out_simd.data(), n) != 0);
    }

    if (n >= 4) {
      if (auto c4_len = enc.encode_4x(src, c4)) {
        {
          isa::ScopedRuntimeMask m{0};
          ent::huffman::DecodeTable dec{};
          auto rlen = dec.read_header(std::span<const std::byte>{hdr.data(), *hlen});
          abort_on(!rlen || *rlen != *hlen);
          abort_on(!dec.decode_4x(std::span<const std::byte>{c4.data(), *c4_len}, out_scalar));
          abort_on(std::memcmp(src.data(), out_scalar.data(), n) != 0);
        }

        ent::huffman::DecodeTable dec{};
        auto rlen = dec.read_header(std::span<const std::byte>{hdr.data(), *hlen});
        abort_on(!rlen || *rlen != *hlen);
        abort_on(!dec.decode_4x(std::span<const std::byte>{c4.data(), *c4_len}, out_simd));
        abort_on(std::memcmp(out_scalar.data(), out_simd.data(), n) != 0);
      }
    }

    return 0;
  }

  // Histogram + uniform byte scan SIMD-vs-scalar differential check.
  ent::histogram::HistogramStats s_scalar{};
  bool u_scalar = false;
  {
    isa::ScopedRuntimeMask m{0};
    s_scalar = ent::histogram::count_bytes(payload);
    u_scalar = ent::histogram::is_uniform_bytes(payload);
  }

  auto s_simd = ent::histogram::count_bytes(payload);
  bool u_simd = ent::histogram::is_uniform_bytes(payload);
  abort_on(s_simd.total != s_scalar.total || s_simd.unique_symbols != s_scalar.unique_symbols ||
           s_simd.max_symbol != s_scalar.max_symbol || s_simd.max_count != s_scalar.max_count ||
           s_simd.is_uniform != s_scalar.is_uniform || s_simd.counts != s_scalar.counts ||
           u_simd != u_scalar);
  return 0;
}
