module;

#include <macros/compiler.h>

module erebus.entropy;

import std;
import erebus.simd;
import :histogram;
import :huffman;
import :internal_simd;

namespace KLIB_NAMESPACE::entropy::detail::simd_ops {
namespace isa = KLIB_NAMESPACE::simd::isa;

void histogram_bytes(const std::byte* data, std::size_t len, HistogramStats& out) noexcept {
#ifdef __SSE2__
  if (isa::has_runtime(isa::FeatureBit::Avx2)) {
    histogram_bytes_avx2(data, len, out);
    return;
  }

  if (isa::has_runtime(isa::FeatureBit::Sse2)) {
    histogram_bytes_sse2(data, len, out);
    return;
  }
#endif
  histogram_bytes_scalar(data, len, out);
}

bool is_uniform_bytes(const std::byte* data, std::size_t len) noexcept {
#ifdef __SSE2__
  if (isa::has_runtime(isa::FeatureBit::Avx2)) {
    return is_uniform_bytes_avx2(data, len);
  }

  if (isa::has_runtime(isa::FeatureBit::Sse2)) {
    return is_uniform_bytes_sse2(data, len);
  }
#endif
  return is_uniform_bytes_scalar(data, len);
}

void fill_huff_entries(DecodeEntry* dst, std::size_t count, DecodeEntry val) noexcept {
#ifdef __SSE2__
  if (count >= 16 && isa::has_runtime(isa::FeatureBit::Avx2)) {
    fill_huff_entries_avx2(dst, count, val);
    return;
  }

  if (count >= 8 && isa::has_runtime(isa::FeatureBit::Sse2)) {
    fill_huff_entries_sse2(dst, count, val);
    return;
  }
#endif
  fill_huff_entries_scalar(dst, count, val);
}

void unpack_nibbles(const std::byte* src, std::uint8_t* dst, std::size_t num_weights) noexcept {
#ifdef __SSE2__
  if (num_weights >= 64 && isa::has_runtime(isa::FeatureBit::Avx2)) {
    unpack_nibbles_avx2(src, dst, num_weights);
    return;
  }

  if (num_weights >= 32 && isa::has_runtime(isa::FeatureBit::Sse2)) {
    unpack_nibbles_sse2(src, dst, num_weights);
    return;
  }
#endif
  unpack_nibbles_scalar(src, dst, num_weights);
}

void pack_nibbles(const std::uint8_t* src, std::byte* dst, std::size_t num_weights) noexcept {
#ifdef __SSE2__
  if (num_weights >= 64 && isa::has_runtime(isa::FeatureBit::Avx2)) {
    pack_nibbles_avx2(src, dst, num_weights);
    return;
  }

  if (num_weights >= 32 && isa::has_runtime(isa::FeatureBit::Sse2)) {
    pack_nibbles_sse2(src, dst, num_weights);
    return;
  }
#endif
  pack_nibbles_scalar(src, dst, num_weights);
}

bool decode_huff_1x(const DecodeEntry* entries, std::uint8_t max_bits,
                    std::span<const std::byte> src, std::span<std::byte> dst) noexcept {
#ifdef __SSE2__
  if (isa::has_runtime(isa::FeatureBit::Bmi2)) {
    return decode_huff_1x_bmi2(entries, max_bits, src, dst);
  }
#endif
  return decode_huff_1x_scalar(entries, max_bits, src, dst);
}

bool decode_huff_4x(const DecodeEntry* entries, std::uint8_t max_bits,
                    const std::array<std::span<const std::byte>, 4>& srcs,
                    const std::array<std::span<std::byte>, 4>& dsts) noexcept {
#ifdef __SSE2__
  if (isa::has_runtime(isa::FeatureBit::Bmi2)) {
    return decode_huff_4x_bmi2(entries, max_bits, srcs, dsts);
  }
#endif
  return decode_huff_4x_scalar(entries, max_bits, srcs, dsts);
}

std::optional<std::size_t> encode_huff_1x(const huffman::EncodeTable& enc,
                                          std::span<const std::byte> src,
                                          std::span<std::byte> dst) noexcept {
#ifdef __SSE2__
  if (isa::has_runtime(isa::FeatureBit::Bmi2)) {
    return encode_huff_1x_bmi2(enc, src, dst);
  }
#endif
  return encode_huff_1x_scalar(enc, src, dst);
}
}  // namespace KLIB_NAMESPACE::entropy::detail::simd_ops
