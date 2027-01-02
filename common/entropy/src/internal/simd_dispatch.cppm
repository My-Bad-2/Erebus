module;

#include <macros/compiler.h>

module erebus.entropy:internal_simd;

import std;
import :histogram;
import :huffman;

namespace KLIB_NAMESPACE::entropy::detail::simd_ops {
using histogram::HistogramStats;
using huffman::DecodeEntry;

// Portable scalar fallbacks (always compiled).
void histogram_bytes_scalar(const std::byte* data, std::size_t len, HistogramStats& out) noexcept;
[[nodiscard]] bool is_uniform_bytes_scalar(const std::byte* data, std::size_t len) noexcept;
void fill_huff_entries_scalar(DecodeEntry* dst, std::size_t count, DecodeEntry val) noexcept;
void unpack_nibbles_scalar(const std::byte* src, std::uint8_t* dst,
                           std::size_t num_weights) noexcept;
void pack_nibbles_scalar(const std::uint8_t* src, std::byte* dst, std::size_t num_weights) noexcept;
[[nodiscard]] bool decode_huff_1x_scalar(const DecodeEntry* entries, std::uint8_t max_bits,
                                         std::span<const std::byte> src,
                                         std::span<std::byte> dst) noexcept;
[[nodiscard]] bool decode_huff_4x_scalar(const DecodeEntry* entries, std::uint8_t max_bits,
                                         const std::array<std::span<const std::byte>, 4>& srcs,
                                         const std::array<std::span<std::byte>, 4>& dsts) noexcept;
[[nodiscard]] std::optional<std::size_t> encode_huff_1x_scalar(const huffman::EncodeTable& enc,
                                                               std::span<const std::byte> src,
                                                               std::span<std::byte> dst) noexcept;

#ifdef __SSE2__
// x86-64-v2 baseline SSE2 kernels.
void histogram_bytes_sse2(const std::byte* data, std::size_t len, HistogramStats& out) noexcept;
[[nodiscard]] bool is_uniform_bytes_sse2(const std::byte* data, std::size_t len) noexcept;
void fill_huff_entries_sse2(DecodeEntry* dst, std::size_t count, DecodeEntry val) noexcept;
void unpack_nibbles_sse2(const std::byte* src, std::uint8_t* dst, std::size_t num_weights) noexcept;
void pack_nibbles_sse2(const std::uint8_t* src, std::byte* dst, std::size_t num_weights) noexcept;

// Runtime-gated AVX2 / BMI2 kernels (post-x86-64-v2).
void histogram_bytes_avx2(const std::byte* data, std::size_t len, HistogramStats& out) noexcept;
[[nodiscard]] bool is_uniform_bytes_avx2(const std::byte* data, std::size_t len) noexcept;
void fill_huff_entries_avx2(DecodeEntry* dst, std::size_t count, DecodeEntry val) noexcept;
void unpack_nibbles_avx2(const std::byte* src, std::uint8_t* dst, std::size_t num_weights) noexcept;
void pack_nibbles_avx2(const std::uint8_t* src, std::byte* dst, std::size_t num_weights) noexcept;
[[nodiscard]] bool decode_huff_1x_bmi2(const DecodeEntry* entries, std::uint8_t max_bits,
                                       std::span<const std::byte> src,
                                       std::span<std::byte> dst) noexcept;
[[nodiscard]] bool decode_huff_4x_bmi2(const DecodeEntry* entries, std::uint8_t max_bits,
                                       const std::array<std::span<const std::byte>, 4>& srcs,
                                       const std::array<std::span<std::byte>, 4>& dsts) noexcept;
[[nodiscard]] std::optional<std::size_t> encode_huff_1x_bmi2(const huffman::EncodeTable& enc,
                                                             std::span<const std::byte> src,
                                                             std::span<std::byte> dst) noexcept;
#endif

// Runtime-dispatched entrypoints.
void histogram_bytes(const std::byte* data, std::size_t len, HistogramStats& out) noexcept;
[[nodiscard]] bool is_uniform_bytes(const std::byte* data, std::size_t len) noexcept;
void fill_huff_entries(DecodeEntry* dst, std::size_t count, DecodeEntry val) noexcept;
void unpack_nibbles(const std::byte* src, std::uint8_t* dst, std::size_t num_weights) noexcept;
void pack_nibbles(const std::uint8_t* src, std::byte* dst, std::size_t num_weights) noexcept;
[[nodiscard]] bool decode_huff_1x(const DecodeEntry* entries, std::uint8_t max_bits,
                                  std::span<const std::byte> src,
                                  std::span<std::byte> dst) noexcept;
[[nodiscard]] bool decode_huff_4x(const DecodeEntry* entries, std::uint8_t max_bits,
                                  const std::array<std::span<const std::byte>, 4>& srcs,
                                  const std::array<std::span<std::byte>, 4>& dsts) noexcept;
[[nodiscard]] std::optional<std::size_t> encode_huff_1x(const huffman::EncodeTable& enc,
                                                        std::span<const std::byte> src,
                                                        std::span<std::byte> dst) noexcept;
}  // namespace KLIB_NAMESPACE::entropy::detail::simd_ops
