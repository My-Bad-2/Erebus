export module erebus.orbis:zstd;

import std;
export import :compress_codec;
export import :format;

export namespace orbis::zstd {
inline constexpr std::uint32_t COMP_MAGIC = make_magic4("OZST");
inline constexpr std::uint32_t FRAME_MAGIC = 0xFD2FB528u;
inline constexpr std::size_t CHUNK_BYTES = COMPRESS_CHUNK_BYTES;
inline constexpr std::size_t SAMPLE_BYTES = COMPRESS_SAMPLE_BYTES;
inline constexpr std::uint32_t CHUNK_RAW_FLAG = COMPRESS_CHUNK_RAW_FLAG;

// RFC 8878 decoder safety limits.
inline constexpr std::size_t MAX_BLOCK_SIZE = 128 * 1024;
inline constexpr std::size_t MAX_WINDOW_SIZE = 8 * 1024 * 1024;

// Compresses a single block (0..64 KiB) into a valid RFC 8878 Zstd frame.
// Returns compressed byte count, or std::nullopt if it does not fit in `dst`.
[[nodiscard]] std::optional<std::size_t> compress_block(std::span<const std::byte> src,
                                                        std::span<std::byte> dst,
                                                        bool emit_checksum = false) noexcept;

// Hardened RFC 8878 Zstd single-frame decompressor (safe on untrusted/corrupt disk blocks).
// Validates framing, reserved bits, window/block caps, Huffman/FSE tables, match offsets, and
// optional XXH64 content checksum. Returns decompressed byte count or std::nullopt on error.
[[nodiscard]] std::optional<std::size_t> decompress_block(std::span<const std::byte> src,
                                                          std::span<std::byte> dst) noexcept;

// 4 KiB incompressibility gate: requires >= 12.5% savings (<= 3584 B) on the sample.
[[nodiscard]] bool passes_incompressibility_gate(std::span<const std::byte> data) noexcept;
}  // namespace orbis::zstd