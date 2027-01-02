module;

#include <macros/compiler.h>

export module erebus.hash:xxh_common;

import std;
import erebus.base;
import erebus.libc;

export namespace KLIB_NAMESPACE::hash {
struct Hash128 {
  std::uint64_t low64{0};
  std::uint64_t high64{0};

  [[nodiscard]] constexpr bool operator==(const Hash128&) const noexcept = default;
  [[nodiscard]] constexpr auto operator<=>(const Hash128&) const noexcept = default;
};

enum class SecretError : std::uint8_t {
  TooShort = 1,
};

inline constexpr std::size_t kXxh3SecretSizeMin = 136;
inline constexpr std::size_t kXxh3DefaultSecretSize = 192;

// XXH3 default secret.
alignas(64) inline constexpr std::array<std::byte, kXxh3DefaultSecretSize> kDefaultSecret = {
    std::byte{0xb8}, std::byte{0xfe}, std::byte{0x6c}, std::byte{0x39}, std::byte{0x23},
    std::byte{0xa4}, std::byte{0x4b}, std::byte{0xbe}, std::byte{0x7c}, std::byte{0x01},
    std::byte{0x81}, std::byte{0x2c}, std::byte{0xf7}, std::byte{0x21}, std::byte{0xad},
    std::byte{0x1c}, std::byte{0xde}, std::byte{0xd4}, std::byte{0x6d}, std::byte{0xe9},
    std::byte{0x83}, std::byte{0x90}, std::byte{0x97}, std::byte{0xdb}, std::byte{0x72},
    std::byte{0x40}, std::byte{0xa4}, std::byte{0xa4}, std::byte{0xb7}, std::byte{0xb3},
    std::byte{0x67}, std::byte{0x1f}, std::byte{0xcb}, std::byte{0x79}, std::byte{0xe6},
    std::byte{0x4e}, std::byte{0xcc}, std::byte{0xc0}, std::byte{0xe5}, std::byte{0x78},
    std::byte{0x82}, std::byte{0x5a}, std::byte{0xd0}, std::byte{0x7d}, std::byte{0xcc},
    std::byte{0xff}, std::byte{0x72}, std::byte{0x21}, std::byte{0xb8}, std::byte{0x08},
    std::byte{0x46}, std::byte{0x74}, std::byte{0xf7}, std::byte{0x43}, std::byte{0x24},
    std::byte{0x8e}, std::byte{0xe0}, std::byte{0x35}, std::byte{0x90}, std::byte{0xe6},
    std::byte{0x81}, std::byte{0x3a}, std::byte{0x26}, std::byte{0x4c}, std::byte{0x3c},
    std::byte{0x28}, std::byte{0x52}, std::byte{0xbb}, std::byte{0x91}, std::byte{0xc3},
    std::byte{0x00}, std::byte{0xcb}, std::byte{0x88}, std::byte{0xd0}, std::byte{0x65},
    std::byte{0x8b}, std::byte{0x1b}, std::byte{0x53}, std::byte{0x2e}, std::byte{0xa3},
    std::byte{0x71}, std::byte{0x64}, std::byte{0x48}, std::byte{0x97}, std::byte{0xa2},
    std::byte{0x0d}, std::byte{0xf9}, std::byte{0x4e}, std::byte{0x38}, std::byte{0x19},
    std::byte{0xef}, std::byte{0x46}, std::byte{0xa9}, std::byte{0xde}, std::byte{0xac},
    std::byte{0xd8}, std::byte{0xa8}, std::byte{0xfa}, std::byte{0x76}, std::byte{0x3f},
    std::byte{0xe3}, std::byte{0x9c}, std::byte{0x34}, std::byte{0x3f}, std::byte{0xf9},
    std::byte{0xdc}, std::byte{0xbb}, std::byte{0xc7}, std::byte{0xc7}, std::byte{0x0b},
    std::byte{0x4f}, std::byte{0x1d}, std::byte{0x8a}, std::byte{0x51}, std::byte{0xe0},
    std::byte{0x4b}, std::byte{0xcd}, std::byte{0xb4}, std::byte{0x59}, std::byte{0x31},
    std::byte{0xc8}, std::byte{0x9f}, std::byte{0x7e}, std::byte{0xc9}, std::byte{0xd9},
    std::byte{0x78}, std::byte{0x73}, std::byte{0x64}, std::byte{0xea}, std::byte{0xc5},
    std::byte{0xac}, std::byte{0x83}, std::byte{0x34}, std::byte{0xd3}, std::byte{0xeb},
    std::byte{0xc3}, std::byte{0xc5}, std::byte{0x81}, std::byte{0xa0}, std::byte{0xff},
    std::byte{0xfa}, std::byte{0x13}, std::byte{0x63}, std::byte{0xeb}, std::byte{0x17},
    std::byte{0x0d}, std::byte{0xdd}, std::byte{0x51}, std::byte{0xb7}, std::byte{0xf0},
    std::byte{0xda}, std::byte{0x49}, std::byte{0xd3}, std::byte{0x16}, std::byte{0x55},
    std::byte{0x26}, std::byte{0x29}, std::byte{0xd4}, std::byte{0x68}, std::byte{0x9e},
    std::byte{0x2b}, std::byte{0x16}, std::byte{0xbe}, std::byte{0x58}, std::byte{0x7d},
    std::byte{0x47}, std::byte{0xa1}, std::byte{0xfc}, std::byte{0x8f}, std::byte{0xf8},
    std::byte{0xb8}, std::byte{0xd1}, std::byte{0x7a}, std::byte{0xd0}, std::byte{0x31},
    std::byte{0xce}, std::byte{0x45}, std::byte{0xcb}, std::byte{0x3a}, std::byte{0x8f},
    std::byte{0x95}, std::byte{0x16}, std::byte{0x04}, std::byte{0x28}, std::byte{0xaf},
    std::byte{0xd7}, std::byte{0xfb}, std::byte{0xca}, std::byte{0xbb}, std::byte{0x4b},
    std::byte{0x40}, std::byte{0x7e},
};
}  // namespace KLIB_NAMESPACE::hash

export namespace KLIB_NAMESPACE::hash::detail {
inline constexpr std::uint32_t kPrime32_1 = 0x9E3779B1u;
inline constexpr std::uint32_t kPrime32_2 = 0x85EBCA77u;
inline constexpr std::uint32_t kPrime32_3 = 0xC2B2AE3Du;
inline constexpr std::uint32_t kPrime32_4 = 0x27D4EB2Fu;
inline constexpr std::uint32_t kPrime32_5 = 0x165667B1u;

inline constexpr std::uint64_t kPrime64_1 = 0x9E3779B185EBCA87ul;
inline constexpr std::uint64_t kPrime64_2 = 0xC2B2AE3D27D4EB4Ful;
inline constexpr std::uint64_t kPrime64_3 = 0x165667B19E3779F9ul;
inline constexpr std::uint64_t kPrime64_4 = 0x85EBCA77C2B2AE63ul;
inline constexpr std::uint64_t kPrime64_5 = 0x27D4EB2F165667C5ul;

inline constexpr std::uint64_t kPrimeMx1 = 0x165667919E3779F9ul;
inline constexpr std::uint64_t kPrimeMx2 = 0x9FB21C651E98DF25ul;

inline constexpr std::size_t kStripeLen = 64;
inline constexpr std::size_t kSecretConsumeRate = 8;
inline constexpr std::size_t kAccCount = 8;
inline constexpr std::size_t kMidSizeMax = 240;
inline constexpr std::size_t kMidSizeStartOffset = 3;
inline constexpr std::size_t kMidSizeLastOffset = 17;
inline constexpr std::size_t kSecretLastAccStart = 7;
inline constexpr std::size_t kSecretMergeAccsStart = 11;
inline constexpr std::size_t kSecretMergeAccs128HiOffset = kStripeLen + kSecretMergeAccsStart;
inline constexpr std::size_t kInternalBufferSize = 256;
inline constexpr std::size_t kInternalBufferStripes = kInternalBufferSize / kStripeLen;

inline constexpr std::array<std::uint64_t, kAccCount> kInitAcc = {
    kPrime32_3, kPrime64_1, kPrime64_2, kPrime64_3, kPrime64_4, kPrime32_2, kPrime64_5, kPrime32_1,
};

template <typename T>
concept ByteLike =
    std::same_as<std::remove_cv_t<T>, std::byte> ||
    std::same_as<std::remove_cv_t<T>, std::uint8_t> || std::same_as<std::remove_cv_t<T>, char>;

template <ByteLike B>
[[nodiscard, gnu::always_inline]] constexpr std::uint8_t byte_at(const B* p,
                                                                 std::size_t i = 0) noexcept {
  return static_cast<std::uint8_t>(p[i]);
}

template <ByteLike B>
[[nodiscard, gnu::always_inline]] constexpr std::uint32_t load_le32(const B* p) noexcept {
  if constexpr (std::same_as<std::remove_cv_t<B>, std::byte>) {
    return endian::load_le32(std::span<const std::byte, 4>{p, 4});
  } else {
    return static_cast<std::uint32_t>(byte_at(p, 0)) |
           (static_cast<std::uint32_t>(byte_at(p, 1)) << 8) |
           (static_cast<std::uint32_t>(byte_at(p, 2)) << 16) |
           (static_cast<std::uint32_t>(byte_at(p, 3)) << 24);
  }
}

template <ByteLike B>
[[nodiscard, gnu::always_inline]] constexpr std::uint64_t load_le64(const B* p) noexcept {
  if constexpr (std::same_as<std::remove_cv_t<B>, std::byte>) {
    return endian::load_le64(std::span<const std::byte, 8>{p, 8});
  } else {
    return static_cast<std::uint64_t>(load_le32(p)) |
           (static_cast<std::uint64_t>(load_le32(p + 4)) << 32);
  }
}

[[gnu::always_inline]] constexpr void store_le64(std::byte* p, std::uint64_t v) noexcept {
  endian::store_le64(std::span<std::byte, 8>{p, 8}, v);
}

// Guarded against zero-length memcpy UB and usable during constant evaluation.
template <ByteLike B>
[[gnu::always_inline]] constexpr void copy_bytes(std::byte* dst, const B* src,
                                                 std::size_t n) noexcept {
  if (n == 0) {
    return;
  }

  if consteval {
    for (std::size_t i = 0; i < n; ++i) {
      dst[i] = static_cast<std::byte>(byte_at(src, i));
    }
  } else {
    std::memcpy(dst, src, n);
  }
}

[[nodiscard, gnu::always_inline]] constexpr std::uint64_t mul32_to_64(std::uint32_t a,
                                                                      std::uint32_t b) noexcept {
  return static_cast<std::uint64_t>(a) * static_cast<std::uint64_t>(b);
}

[[nodiscard, gnu::always_inline]] constexpr Hash128 mul64_to_128(std::uint64_t a,
                                                                 std::uint64_t b) noexcept {
  std::uint128_t p = static_cast<std::uint128_t>(a) * static_cast<std::uint128_t>(b);
  return {static_cast<std::uint64_t>(p), static_cast<std::uint64_t>(p >> 64)};
}

[[nodiscard, gnu::always_inline]] constexpr std::uint64_t mul128_fold64(std::uint64_t a,
                                                                        std::uint64_t b) noexcept {
  Hash128 p = mul64_to_128(a, b);
  return p.low64 ^ p.high64;
}

[[nodiscard, gnu::always_inline]] constexpr std::uint64_t xorshift64(std::uint64_t v,
                                                                     int shift) noexcept {
  return v ^ (v >> shift);
}

[[nodiscard, gnu::always_inline]] constexpr std::uint32_t avalanche32(std::uint32_t h) noexcept {
  h ^= h >> 15;
  h *= kPrime32_2;
  h ^= h >> 13;
  h *= kPrime32_3;
  h ^= h >> 16;
  return h;
}

[[nodiscard, gnu::always_inline]] constexpr std::uint64_t avalanche64(std::uint64_t h) noexcept {
  h ^= h >> 33;
  h *= kPrime64_2;
  h ^= h >> 29;
  h *= kPrime64_3;
  h ^= h >> 32;
  return h;
}

[[nodiscard, gnu::always_inline]] constexpr std::uint64_t xxh3_avalanche(std::uint64_t h) noexcept {
  h = xorshift64(h, 37);
  h *= kPrimeMx1;
  h = xorshift64(h, 32);
  return h;
}

[[nodiscard, gnu::always_inline]] constexpr std::uint64_t rrmxmx(std::uint64_t h,
                                                                 std::uint64_t len) noexcept {
  h ^= std::rotl(h, 49) ^ std::rotl(h, 24);
  h *= kPrimeMx2;
  h ^= (h >> 35) + len;
  h *= kPrimeMx2;
  return xorshift64(h, 28);
}

constexpr void derive_secret_scalar(std::byte* dst, std::uint64_t seed) noexcept {
  constexpr std::size_t kPairs = kXxh3DefaultSecretSize / 16;
  for (std::size_t i = 0; i < kPairs; ++i) {
    std::size_t off = i * 16;
    store_le64(dst + off, load_le64(kDefaultSecret.data() + off) + seed);
    store_le64(dst + off + 8, load_le64(kDefaultSecret.data() + off + 8) - seed);
  }
}

template <ByteLike B>
[[gnu::always_inline]] constexpr void xxh3_accumulate_512_scalar(std::uint64_t* acc, const B* input,
                                                                 const std::byte* secret) noexcept {
  for (std::size_t i = 0; i < kAccCount; ++i) {
    std::uint64_t data_val = load_le64(input + i * 8);
    std::uint64_t data_key = data_val ^ load_le64(secret + i * 8);
    // Neighbor lane receives the raw input word before multiplying data_key halves.
    acc[i ^ 1] += data_val;
    acc[i] += mul32_to_64(static_cast<std::uint32_t>(data_key),
                          static_cast<std::uint32_t>(data_key >> 32));
  }
}

template <ByteLike B>
constexpr void xxh3_accumulate_stripes_scalar(std::uint64_t* acc, const B* input,
                                              const std::byte* secret,
                                              std::size_t nb_stripes) noexcept {
  for (std::size_t n = 0; n < nb_stripes; ++n) {
    xxh3_accumulate_512_scalar(acc, input + n * kStripeLen, secret + n * kSecretConsumeRate);
  }
}

constexpr void xxh3_scramble_acc_scalar(std::uint64_t* acc, const std::byte* secret) noexcept {
  for (std::size_t i = 0; i < kAccCount; ++i) {
    std::uint64_t key64 = load_le64(secret + i * 8);
    std::uint64_t v = xorshift64(acc[i], 47);
    v ^= key64;
    v *= kPrime32_1;
    acc[i] = v;
  }
}

template <ByteLike B>
constexpr void xxh3_consume_stripes_scalar(std::uint64_t* acc, std::size_t& nb_stripes_so_far,
                                           std::size_t nb_stripes_per_block, const B* input,
                                           std::size_t nb_stripes, const std::byte* secret,
                                           std::size_t secret_limit) noexcept {
  while (nb_stripes > 0) {
    std::size_t to_end = nb_stripes_per_block - nb_stripes_so_far;
    if (nb_stripes >= to_end) {
      xxh3_accumulate_stripes_scalar(acc, input, secret + nb_stripes_so_far * kSecretConsumeRate,
                                     to_end);
      xxh3_scramble_acc_scalar(acc, secret + secret_limit);
      input += to_end * kStripeLen;
      nb_stripes -= to_end;
      nb_stripes_so_far = 0;
    } else {
      xxh3_accumulate_stripes_scalar(acc, input, secret + nb_stripes_so_far * kSecretConsumeRate,
                                     nb_stripes);
      nb_stripes_so_far += nb_stripes;
      break;
    }
  }
}

template <ByteLike B>
constexpr void xxh3_hash_long_loop_scalar(std::uint64_t* acc, const B* input, std::size_t len,
                                          const std::byte* secret,
                                          std::size_t secret_len) noexcept {
  std::size_t nb_stripes_per_block = (secret_len - kStripeLen) / kSecretConsumeRate;
  std::size_t block_len = kStripeLen * nb_stripes_per_block;
  std::size_t nb_blocks = (len - 1) / block_len;

  for (std::size_t n = 0; n < nb_blocks; ++n) {
    xxh3_accumulate_stripes_scalar(acc, input + n * block_len, secret, nb_stripes_per_block);
    xxh3_scramble_acc_scalar(acc, secret + secret_len - kStripeLen);
  }

  std::size_t nb_stripes = ((len - 1) - (block_len * nb_blocks)) / kStripeLen;
  xxh3_accumulate_stripes_scalar(acc, input + nb_blocks * block_len, secret, nb_stripes);
  // Final stripe overlaps the tail of input and draws from the last 64 bytes minus 7.
  xxh3_accumulate_512_scalar(acc, input + len - kStripeLen,
                             secret + secret_len - kStripeLen - kSecretLastAccStart);
}

template <ByteLike B>
[[nodiscard, gnu::always_inline]] constexpr std::uint64_t xxh3_mix16b(const B* input,
                                                                      const std::byte* secret,
                                                                      std::uint64_t seed) noexcept {
  std::uint64_t input_lo = load_le64(input);
  std::uint64_t input_hi = load_le64(input + 8);
  return mul128_fold64(input_lo ^ (load_le64(secret) + seed),
                       input_hi ^ (load_le64(secret + 8) - seed));
}

template <ByteLike B>
[[nodiscard, gnu::always_inline]] constexpr Hash128 xxh3_mix32b(Hash128 acc, const B* input1,
                                                                const B* input2,
                                                                const std::byte* secret,
                                                                std::uint64_t seed) noexcept {
  acc.low64 += xxh3_mix16b(input1, secret, seed);
  acc.low64 ^= load_le64(input2) + load_le64(input2 + 8);
  acc.high64 += xxh3_mix16b(input2, secret + 16, seed);
  acc.high64 ^= load_le64(input1) + load_le64(input1 + 8);
  return acc;
}

[[nodiscard, gnu::always_inline]] constexpr std::uint64_t xxh3_mix2accs(
    const std::uint64_t* acc, const std::byte* secret) noexcept {
  return mul128_fold64(acc[0] ^ load_le64(secret), acc[1] ^ load_le64(secret + 8));
}

[[nodiscard]] constexpr std::uint64_t xxh3_merge_accs(const std::uint64_t* acc,
                                                      const std::byte* secret,
                                                      std::uint64_t start) noexcept {
  std::uint64_t result = start;
  for (std::size_t i = 0; i < 4; ++i) {
    result += xxh3_mix2accs(acc + 2 * i, secret + 16 * i);
  }

  return xxh3_avalanche(result);
}

// Runtime-dispatched backends (implemented in src/xxh3/dispatch.cpp).
void xxh3_init_custom_secret(std::byte* dst, std::uint64_t seed) noexcept;
void xxh3_accumulate_512(std::uint64_t* acc, const std::byte* input,
                         const std::byte* secret) noexcept;
void xxh3_consume_stripes(std::uint64_t* acc, std::size_t& nb_stripes_so_far,
                          std::size_t nb_stripes_per_block, const std::byte* input,
                          std::size_t nb_stripes, const std::byte* secret,
                          std::size_t secret_limit) noexcept;
void xxh3_hash_long_loop(std::uint64_t* acc, const std::byte* input, std::size_t len,
                         const std::byte* secret, std::size_t secret_len) noexcept;
}  // namespace KLIB_NAMESPACE::hash::detail
