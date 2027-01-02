export module erebus.orbis:compress_codec;

import std;
export import :format;

export namespace orbis {
inline constexpr std::size_t COMPRESS_CHUNK_BYTES = 64 * 1024;
inline constexpr std::size_t COMPRESS_SAMPLE_BYTES = BLOCK_SIZE;  // 4 KiB incompressibility gate
inline constexpr std::uint32_t COMPRESS_CHUNK_RAW_FLAG = 1u << 31;

// Packed at the start of a compressed extent's physical payload, followed by
// `uint32_t chunk_offsets[chunk_count + 1]` (byte offsets relative to extent start),
// followed by each chunk's compressed (or raw if stored uncompressed) bytes.
struct CompressedExtentHeader {
  std::uint32_t magic{0};
  std::uint32_t chunk_size{COMPRESS_CHUNK_BYTES};
  std::uint32_t chunk_count{0};
  std::uint32_t flags{0};
};
static_assert(sizeof(CompressedExtentHeader) == 16);

// Central CompressionCodec dispatch helpers (single point of change for new codecs).
[[nodiscard]] bool is_supported_compression_codec(CompressionCodec codec) noexcept;

[[nodiscard]] bool is_compressed_codec(CompressionCodec codec) noexcept;

[[nodiscard]] std::string_view compression_codec_name(CompressionCodec codec) noexcept;

[[nodiscard]] std::optional<CompressionCodec> parse_compression_codec(std::string_view s) noexcept;

[[nodiscard]] std::uint32_t compression_extent_magic(CompressionCodec codec) noexcept;

[[nodiscard]] std::size_t compression_chunk_bytes(CompressionCodec codec) noexcept;

[[nodiscard]] bool passes_incompressibility_gate(CompressionCodec codec,
                                                 std::span<const std::byte> data) noexcept;

[[nodiscard]] std::optional<std::size_t> compress_chunk(CompressionCodec codec,
                                                        std::span<const std::byte> src,
                                                        std::span<std::byte> dst) noexcept;

[[nodiscard]] std::optional<std::size_t> decompress_chunk(CompressionCodec codec,
                                                          std::span<const std::byte> src,
                                                          std::span<std::byte> dst) noexcept;
}  // namespace orbis