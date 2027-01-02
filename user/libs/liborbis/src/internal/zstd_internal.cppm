module erebus.orbis:internal_zstd;

import std;
import erebus.entropy;
import :zstd;

namespace orbis::zstd::detail {
namespace ent = ulib::entropy;

inline constexpr std::uint8_t LL_MAX_LOG = 9;
inline constexpr std::uint8_t OF_MAX_LOG = 8;
inline constexpr std::uint8_t ML_MAX_LOG = 9;

inline constexpr std::array<std::uint32_t, 36> LL_BASELINE = {
    0,  1,  2,  3,  4,  5,  6,  7,  8,   9,   10,  11,   12,   13,   14,   15,    16,    18,
    20, 22, 24, 28, 32, 40, 48, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768, 65536,
};

inline constexpr std::array<std::uint8_t, 36> LL_BITS = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,  0,  0,  0,  0,  1,  1,
    1, 1, 2, 2, 3, 3, 4, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
};

inline constexpr std::array<std::uint32_t, 53> ML_BASELINE = {
    3,  4,  5,  6,  7,  8,  9,  10,  11,  12,  13,   14,   15,   16,   17,    18,    19,    20,
    21, 22, 23, 24, 25, 26, 27, 28,  29,  30,  31,   32,   33,   34,   35,    37,    39,    41,
    43, 47, 51, 59, 67, 83, 99, 131, 259, 515, 1027, 2051, 4099, 8195, 16387, 32771, 65539,
};

inline constexpr std::array<std::uint8_t, 53> ML_BITS = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,  0,  0,  0,  0,  0,  0,  0,
    0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 3, 3, 4, 4, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
};

inline constexpr std::array<std::int16_t, 36> LL_DEFAULT_DIST = {
    4, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 1, 1,  1,  2,  2,
    2, 2, 2, 2, 2, 2, 2, 3, 2, 1, 1, 1, 1, 1, -1, -1, -1, -1,
};

inline constexpr std::array<std::int16_t, 29> OF_DEFAULT_DIST = {
    1, 1, 1, 1, 1, 1, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1,
};

inline constexpr std::array<std::int16_t, 53> ML_DEFAULT_DIST = {
    1, 4, 3, 2, 2, 2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,  1,  1,  1,  1,  1,  1,  1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1, -1, -1,
};

[[nodiscard]] constexpr std::uint8_t ll_to_code(std::uint32_t ll) noexcept {
  if (ll < 16) return static_cast<std::uint8_t>(ll);
  if (ll < 24) return static_cast<std::uint8_t>(16u + ((ll - 16u) >> 1));
  if (ll < 32) return static_cast<std::uint8_t>(20u + ((ll - 24u) >> 2));
  if (ll < 48) return static_cast<std::uint8_t>(22u + ((ll - 32u) >> 3));
  if (ll < 64) return 24u;
  if (ll >= 65536u) return 35u;
  return static_cast<std::uint8_t>(std::bit_width(ll) + 18u);
}

[[nodiscard]] constexpr std::uint8_t ml_to_code(std::uint32_t ml) noexcept {
  if (ml < 35) return static_cast<std::uint8_t>(ml - 3);
  if (ml < 43) return static_cast<std::uint8_t>(32 + ((ml - 35) >> 1));
  if (ml < 51) return static_cast<std::uint8_t>(36 + ((ml - 43) >> 2));
  if (ml < 67) return static_cast<std::uint8_t>(38 + ((ml - 51) >> 3));
  if (ml < 99) return static_cast<std::uint8_t>(40 + ((ml - 67) >> 4));
  if (ml < 131) return 42;
  if (ml >= 65539u) return 52;
  return static_cast<std::uint8_t>(std::bit_width(ml - 3u) + 35u);
}

[[nodiscard]] constexpr std::uint8_t of_to_code(std::uint32_t offset_val) noexcept {
  return static_cast<std::uint8_t>(31u - std::countl_zero(offset_val));
}

consteval bool verify_code_maps() noexcept {
  for (std::uint8_t c = 0; c < LL_BASELINE.size(); ++c) {
    if (ll_to_code(LL_BASELINE[c]) != c) return false;
    std::uint32_t hi = (c + 1 < LL_BASELINE.size()) ? (LL_BASELINE[c + 1] - 1u) : 65536;
    if (ll_to_code(hi) != c) return false;
  }

  for (std::uint8_t c = 0; c < ML_BASELINE.size(); ++c) {
    if (ml_to_code(ML_BASELINE[c]) != c) return false;
    std::uint32_t hi = (c + 1 < ML_BASELINE.size()) ? (ML_BASELINE[c + 1] - 1u) : 65539;
    if (ml_to_code(hi) != c) return false;
  }

  return true;
}
static_assert(verify_code_maps());

template <std::uint8_t MaxLog>
consteval ent::fse::DecodeTable<MaxLog> make_predefined_fse_decode(
    std::span<const std::int16_t> norm, std::uint8_t log) noexcept {
  ent::fse::DecodeTable<MaxLog> tbl{};
  (void)tbl.build(norm, log);
  return tbl;
}

template <std::uint8_t Log, std::size_t NumSyms>
consteval ent::fse::EncodeTable<Log, NumSyms> make_predefined_fse_encode(
    std::span<const std::int16_t> norm) noexcept {
  ent::fse::EncodeTable<Log, NumSyms> tbl{};
  (void)tbl.build(norm, Log);
  return tbl;
}

inline constexpr ent::fse::DecodeTable<LL_MAX_LOG> PREDEFINED_LL_DECODE =
    make_predefined_fse_decode<LL_MAX_LOG>(LL_DEFAULT_DIST, 6);
inline constexpr ent::fse::DecodeTable<OF_MAX_LOG> PREDEFINED_OF_DECODE =
    make_predefined_fse_decode<OF_MAX_LOG>(OF_DEFAULT_DIST, 5);
inline constexpr ent::fse::DecodeTable<ML_MAX_LOG> PREDEFINED_ML_DECODE =
    make_predefined_fse_decode<ML_MAX_LOG>(ML_DEFAULT_DIST, 6);
static_assert(PREDEFINED_LL_DECODE.valid);
static_assert(PREDEFINED_OF_DECODE.valid);
static_assert(PREDEFINED_ML_DECODE.valid);

inline constexpr ent::fse::EncodeTable<6, 36> PREDEFINED_LL_ENCODE =
    make_predefined_fse_encode<6, 36>(LL_DEFAULT_DIST);
inline constexpr ent::fse::EncodeTable<5, 29> PREDEFINED_OF_ENCODE =
    make_predefined_fse_encode<5, 29>(OF_DEFAULT_DIST);
inline constexpr ent::fse::EncodeTable<6, 53> PREDEFINED_ML_ENCODE =
    make_predefined_fse_encode<6, 53>(ML_DEFAULT_DIST);
static_assert(PREDEFINED_LL_ENCODE.valid);
static_assert(PREDEFINED_OF_ENCODE.valid);
static_assert(PREDEFINED_ML_ENCODE.valid);
}  // namespace orbis::zstd::detail
