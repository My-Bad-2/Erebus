module erebus.orbis;

import std;
import :compress_codec;
import :format;
import :lz4;
import :zstd;

namespace orbis {
namespace {
using GateFn = bool (*)(std::span<const std::byte>) noexcept;
using CompressFn = std::optional<std::size_t> (*)(std::span<const std::byte>,
                                                  std::span<std::byte>) noexcept;
using DecompressFn = std::optional<std::size_t> (*)(std::span<const std::byte>,
                                                    std::span<std::byte>) noexcept;

struct CompressionCodecSpec {
  CompressionCodec codec;
  std::string_view name;
  std::uint32_t extent_magic;
  std::size_t chunk_bytes;
  bool is_compressed;
  GateFn gate_fn;
  CompressFn compress_fn;
  DecompressFn decompress_fn;
};

std::optional<std::size_t> zstd_compress_default(std::span<const std::byte> src,
                                                 std::span<std::byte> dst) noexcept {
  // Orbis protects every extent with BLAKE3 or AEAD, so omit redundant per-chunk XXH64.
  return zstd::compress_block(src, dst, /*emit_checksum=*/false);
}

// Single point of change for adding new Orbis compression codecs.
constexpr std::array<CompressionCodecSpec, 3> CODEC_SPECS = {{
    {CompressionCodec::None, "none", 0, 0, false, nullptr, nullptr, nullptr},
    {CompressionCodec::Lz4, "lz4", lz4::COMP_MAGIC, lz4::CHUNK_BYTES, true,
     lz4::passes_incompressibility_gate, lz4::compress_block, lz4::decompress_block},
    {CompressionCodec::Zstd, "zstd", zstd::COMP_MAGIC, zstd::CHUNK_BYTES, true,
     zstd::passes_incompressibility_gate, zstd_compress_default, zstd::decompress_block},
}};

[[nodiscard]] constexpr const CompressionCodecSpec* find_codec_spec(
    CompressionCodec codec) noexcept {
  for (const auto& spec : CODEC_SPECS) {
    if (spec.codec == codec) {
      return &spec;
    }
  }

  return nullptr;
}
}  // namespace

bool is_supported_compression_codec(CompressionCodec codec) noexcept {
  return find_codec_spec(codec) != nullptr;
}

bool is_compressed_codec(CompressionCodec codec) noexcept {
  const auto* spec = find_codec_spec(codec);
  return spec != nullptr && spec->is_compressed;
}

std::string_view compression_codec_name(CompressionCodec codec) noexcept {
  const auto* spec = find_codec_spec(codec);
  return spec != nullptr ? spec->name : "unknown";
}

std::optional<CompressionCodec> parse_compression_codec(std::string_view s) noexcept {
  for (const auto& spec : CODEC_SPECS) {
    if (spec.name == s) {
      return spec.codec;
    }
  }

  return std::nullopt;
}

std::uint32_t compression_extent_magic(CompressionCodec codec) noexcept {
  const auto* spec = find_codec_spec(codec);
  return spec != nullptr ? spec->extent_magic : 0;
}

std::size_t compression_chunk_bytes(CompressionCodec codec) noexcept {
  const auto* spec = find_codec_spec(codec);
  return spec != nullptr ? spec->chunk_bytes : 0;
}

bool passes_incompressibility_gate(CompressionCodec codec,
                                   std::span<const std::byte> data) noexcept {
  const auto* spec = find_codec_spec(codec);
  if (spec == nullptr || spec->gate_fn == nullptr) {
    return false;
  }

  return spec->gate_fn(data);
}

std::optional<std::size_t> compress_chunk(CompressionCodec codec, std::span<const std::byte> src,
                                          std::span<std::byte> dst) noexcept {
  const auto* spec = find_codec_spec(codec);
  if (spec == nullptr || spec->compress_fn == nullptr) {
    return std::nullopt;
  }

  return spec->compress_fn(src, dst);
}

std::optional<std::size_t> decompress_chunk(CompressionCodec codec, std::span<const std::byte> src,
                                            std::span<std::byte> dst) noexcept {
  const auto* spec = find_codec_spec(codec);
  if (spec == nullptr || spec->decompress_fn == nullptr) {
    return std::nullopt;
  }

  return spec->decompress_fn(src, dst);
}
}  // namespace orbis