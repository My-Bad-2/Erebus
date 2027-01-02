export module erebus.orbis:lz4;

import std;
export import :compress_codec;
export import :format;

export namespace orbis::lz4 {
inline constexpr std::uint32_t COMP_MAGIC = make_magic4("OLZ4");
inline constexpr std::size_t CHUNK_BYTES = COMPRESS_CHUNK_BYTES;
inline constexpr std::size_t SAMPLE_BYTES = COMPRESS_SAMPLE_BYTES;
inline constexpr std::uint32_t CHUNK_RAW_FLAG = COMPRESS_CHUNK_RAW_FLAG;

using CompressedExtentHeader = orbis::CompressedExtentHeader;

// Compresses a single block (<= 64 KiB) in standard LZ4 block format.
// Returns compressed byte count, or std::nullopt if it does not fit in `dst`.
[[nodiscard]] std::optional<std::size_t> compress_block(std::span<const std::byte> src,
                                                        std::span<std::byte> dst) noexcept;

// Strictly bounds-checked LZ4 block decompressor (safe on untrusted/fuzzed input).
// Returns decompressed byte count, or std::nullopt on any malformed/OOB stream.
[[nodiscard]] std::optional<std::size_t> decompress_block(std::span<const std::byte> src,
                                                          std::span<std::byte> dst) noexcept;

// Sub-2 us 4 KiB incompressibility gate: requires >= 12.5% savings (<= 3584 B) on the sample.
[[nodiscard]] bool passes_incompressibility_gate(std::span<const std::byte> data) noexcept;
}  // namespace orbis::lz4