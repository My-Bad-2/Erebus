module;

#include <macros/compiler.h>

export module erebus.hash:xxh3;

import std;
import :xxh_common;

export namespace KLIB_NAMESPACE::hash {
namespace detail {
[[nodiscard, gnu::always_inline]] constexpr std::uint32_t swap32(std::uint32_t v) noexcept {
  return std::byteswap(v);
}

[[nodiscard, gnu::always_inline]] constexpr std::uint64_t swap64(std::uint64_t v) noexcept {
  return std::byteswap(v);
}

[[nodiscard]] constexpr std::uint64_t xxh3_64_len_0to16(const auto* input, std::size_t len,
                                                        const std::byte* secret,
                                                        std::uint64_t seed) noexcept {
  if (len > 8) {
    std::uint64_t bitflip1 = (load_le64(secret + 24) ^ load_le64(secret + 32)) + seed;
    std::uint64_t bitflip2 = (load_le64(secret + 40) ^ load_le64(secret + 48)) - seed;
    std::uint64_t input_lo = load_le64(input) ^ bitflip1;
    std::uint64_t input_hi = load_le64(input + len - 8) ^ bitflip2;
    std::uint64_t acc = static_cast<std::uint64_t>(len) + swap64(input_lo) + input_hi +
                        mul128_fold64(input_lo, input_hi);
    return xxh3_avalanche(acc);
  }

  if (len >= 4) {
    seed ^= static_cast<std::uint64_t>(swap32(static_cast<std::uint32_t>(seed))) << 32;
    std::uint32_t input1 = load_le32(input);
    std::uint32_t input2 = load_le32(input + len - 4);
    std::uint64_t bitflip = (load_le64(secret + 8) ^ load_le64(secret + 16)) - seed;
    std::uint64_t input64 =
        static_cast<std::uint64_t>(input2) + (static_cast<std::uint64_t>(input1) << 32);
    return rrmxmx(input64 ^ bitflip, static_cast<std::uint64_t>(len));
  }

  if (len > 0) {
    std::uint32_t c1 = byte_at(input, 0);
    std::uint32_t c2 = byte_at(input, len >> 1);
    std::uint32_t c3 = byte_at(input, len - 1);
    std::uint32_t combined = (c1 << 16) | (c2 << 24) | c3 | (static_cast<std::uint32_t>(len) << 8);
    std::uint64_t bitflip =
        static_cast<std::uint64_t>(load_le32(secret) ^ load_le32(secret + 4)) + seed;
    return avalanche64(static_cast<std::uint64_t>(combined) ^ bitflip);
  }

  return avalanche64(seed ^ (load_le64(secret + 56) ^ load_le64(secret + 64)));
}

[[nodiscard]] constexpr std::uint64_t xxh3_64_len_17to128(const auto* input, std::size_t len,
                                                          const std::byte* secret,
                                                          std::uint64_t seed) noexcept {
  std::uint64_t acc = static_cast<std::uint64_t>(len) * kPrime64_1;
  if (len > 32) {
    if (len > 64) {
      if (len > 96) {
        acc += xxh3_mix16b(input + 48, secret + 96, seed);
        acc += xxh3_mix16b(input + len - 64, secret + 112, seed);
      }

      acc += xxh3_mix16b(input + 32, secret + 64, seed);
      acc += xxh3_mix16b(input + len - 48, secret + 80, seed);
    }

    acc += xxh3_mix16b(input + 16, secret + 32, seed);
    acc += xxh3_mix16b(input + len - 32, secret + 48, seed);
  }

  acc += xxh3_mix16b(input, secret, seed);
  acc += xxh3_mix16b(input + len - 16, secret + 16, seed);
  return xxh3_avalanche(acc);
}

[[nodiscard]] constexpr std::uint64_t xxh3_64_len_129to240(const auto* input, std::size_t len,
                                                           const std::byte* secret,
                                                           std::uint64_t seed) noexcept {
  std::uint64_t acc = static_cast<std::uint64_t>(len) * kPrime64_1;
  std::size_t nb_rounds = len / 16;

  for (std::size_t i = 0; i < 8; ++i) {
    acc += xxh3_mix16b(input + 16 * i, secret + 16 * i, seed);
  }

  acc = xxh3_avalanche(acc);
  for (std::size_t i = 8; i < nb_rounds; ++i) {
    acc += xxh3_mix16b(input + 16 * i, secret + 16 * (i - 8) + kMidSizeStartOffset, seed);
  }

  acc += xxh3_mix16b(input + len - 16, secret + kXxh3SecretSizeMin - kMidSizeLastOffset, seed);
  return xxh3_avalanche(acc);
}

[[nodiscard]] constexpr Hash128 xxh3_128_len_0to16(const auto* input, std::size_t len,
                                                   const std::byte* secret,
                                                   std::uint64_t seed) noexcept {
  if (len > 8) {
    std::uint64_t bitflipl = (load_le64(secret + 32) ^ load_le64(secret + 40)) - seed;
    std::uint64_t bitfliph = (load_le64(secret + 48) ^ load_le64(secret + 56)) + seed;
    std::uint64_t input_lo = load_le64(input);
    std::uint64_t input_hi = load_le64(input + len - 8);
    Hash128 m128 = mul64_to_128(input_lo ^ input_hi ^ bitflipl, kPrime64_1);
    m128.low64 += static_cast<std::uint64_t>(len - 1) << 54;
    input_hi ^= bitfliph;
    m128.high64 += input_hi + mul32_to_64(static_cast<std::uint32_t>(input_hi), kPrime32_2 - 1);
    m128.low64 ^= swap64(m128.high64);
    Hash128 h128 = mul64_to_128(m128.low64, kPrime64_2);
    h128.high64 += m128.high64 * kPrime64_2;
    return {xxh3_avalanche(h128.low64), xxh3_avalanche(h128.high64)};
  }

  if (len >= 4) {
    seed ^= static_cast<std::uint64_t>(swap32(static_cast<std::uint32_t>(seed))) << 32;
    std::uint32_t input_lo = load_le32(input);
    std::uint32_t input_hi = load_le32(input + len - 4);
    std::uint64_t input64 =
        static_cast<std::uint64_t>(input_lo) + (static_cast<std::uint64_t>(input_hi) << 32);
    std::uint64_t bitflip = (load_le64(secret + 16) ^ load_le64(secret + 24)) + seed;
    Hash128 m128 =
        mul64_to_128(input64 ^ bitflip, kPrime64_1 + (static_cast<std::uint64_t>(len) << 2));
    m128.high64 += m128.low64 << 1;
    m128.low64 ^= m128.high64 >> 3;
    m128.low64 = xorshift64(m128.low64, 35);
    m128.low64 *= kPrimeMx2;
    m128.low64 = xorshift64(m128.low64, 28);
    m128.high64 = xxh3_avalanche(m128.high64);
    return m128;
  }

  if (len > 0) {
    std::uint32_t c1 = byte_at(input, 0);
    std::uint32_t c2 = byte_at(input, len >> 1);
    std::uint32_t c3 = byte_at(input, len - 1);
    std::uint32_t combinedl = (c1 << 16) | (c2 << 24) | c3 | (static_cast<std::uint32_t>(len) << 8);
    std::uint32_t combinedh = std::rotl(swap32(combinedl), 13);
    std::uint64_t bitflipl =
        static_cast<std::uint64_t>(load_le32(secret) ^ load_le32(secret + 4)) + seed;
    std::uint64_t bitfliph =
        static_cast<std::uint64_t>(load_le32(secret + 8) ^ load_le32(secret + 12)) - seed;
    return {
        avalanche64(static_cast<std::uint64_t>(combinedl) ^ bitflipl),
        avalanche64(static_cast<std::uint64_t>(combinedh) ^ bitfliph),
    };
  }

  std::uint64_t bitflipl = load_le64(secret + 64) ^ load_le64(secret + 72);
  std::uint64_t bitfliph = load_le64(secret + 80) ^ load_le64(secret + 88);
  return {avalanche64(seed ^ bitflipl), avalanche64(seed ^ bitfliph)};
}

[[nodiscard, gnu::always_inline]] constexpr Hash128 xxh3_128_finalize_mid(
    Hash128 acc, std::size_t len, std::uint64_t seed) noexcept {
  std::uint64_t lo = acc.low64 + acc.high64;
  std::uint64_t hi = (acc.low64 * kPrime64_1) + (acc.high64 * kPrime64_4) +
                     ((static_cast<std::uint64_t>(len) - seed) * kPrime64_2);
  return {xxh3_avalanche(lo), 0 - xxh3_avalanche(hi)};
}

[[nodiscard]] constexpr Hash128 xxh3_128_len_17to128(const auto* input, std::size_t len,
                                                     const std::byte* secret,
                                                     std::uint64_t seed) noexcept {
  Hash128 acc{static_cast<std::uint64_t>(len) * kPrime64_1, 0};
  if (len > 32) {
    if (len > 64) {
      if (len > 96) {
        acc = xxh3_mix32b(acc, input + 48, input + len - 64, secret + 96, seed);
      }

      acc = xxh3_mix32b(acc, input + 32, input + len - 48, secret + 64, seed);
    }

    acc = xxh3_mix32b(acc, input + 16, input + len - 32, secret + 32, seed);
  }

  acc = xxh3_mix32b(acc, input, input + len - 16, secret, seed);
  return xxh3_128_finalize_mid(acc, len, seed);
}

[[nodiscard]] constexpr Hash128 xxh3_128_len_129to240(const auto* input, std::size_t len,
                                                      const std::byte* secret,
                                                      std::uint64_t seed) noexcept {
  Hash128 acc{static_cast<std::uint64_t>(len) * kPrime64_1, 0};
  std::size_t nb_rounds = len / 32;

  for (std::size_t i = 0; i < 4; ++i) {
    acc = xxh3_mix32b(acc, input + 32 * i, input + 32 * i + 16, secret + 32 * i, seed);
  }

  acc.low64 = xxh3_avalanche(acc.low64);
  acc.high64 = xxh3_avalanche(acc.high64);
  for (std::size_t i = 4; i < nb_rounds; ++i) {
    acc = xxh3_mix32b(acc, input + 32 * i, input + 32 * i + 16,
                      secret + kMidSizeStartOffset + 32 * (i - 4), seed);
  }

  // Last 32 bytes swap the two 16-byte halves, negate seed, and use secret offset 103.
  acc = xxh3_mix32b(acc, input + len - 16, input + len - 32,
                    secret + kXxh3SecretSizeMin - kMidSizeLastOffset - 16, 0 - seed);
  return xxh3_128_finalize_mid(acc, len, seed);
}

template <std::size_t Bits>
  requires(Bits == 64 || Bits == 128)
[[nodiscard]] constexpr auto xxh3_merge_result(const std::uint64_t* acc, std::uint64_t total_len,
                                               const std::byte* secret,
                                               std::size_t secret_len) noexcept {
  std::uint64_t lo = xxh3_merge_accs(acc, secret + kSecretMergeAccsStart, total_len * kPrime64_1);
  if constexpr (Bits == 64) {
    return lo;
  } else {
    std::uint64_t hi = xxh3_merge_accs(acc, secret + secret_len - kSecretMergeAccs128HiOffset,
                                       ~(total_len * kPrime64_2));
    return Hash128{lo, hi};
  }
}

template <std::size_t Bits, ByteLike B>
  requires(Bits == 64 || Bits == 128)
[[nodiscard]] constexpr auto xxh3_short(const B* input, std::size_t len, const std::byte* secret,
                                        std::uint64_t seed) noexcept {
  if constexpr (Bits == 64) {
    if (len <= 16) {
      return xxh3_64_len_0to16(input, len, secret, seed);
    }

    if (len <= 128) {
      return xxh3_64_len_17to128(input, len, secret, seed);
    }

    return xxh3_64_len_129to240(input, len, secret, seed);
  } else {
    if (len <= 16) {
      return xxh3_128_len_0to16(input, len, secret, seed);
    }

    if (len <= 128) {
      return xxh3_128_len_17to128(input, len, secret, seed);
    }

    return xxh3_128_len_129to240(input, len, secret, seed);
  }
}

template <std::size_t Bits, ByteLike B>
  requires(Bits == 64 || Bits == 128)
[[nodiscard]] constexpr auto xxh3_long_with_secret(const B* input, std::size_t len,
                                                   const std::byte* secret,
                                                   std::size_t secret_len) noexcept {
  alignas(64) std::array<std::uint64_t, kAccCount> acc = kInitAcc;
  if consteval {
    xxh3_hash_long_loop_scalar(acc.data(), input, len, secret, secret_len);
  } else {
    if constexpr (std::same_as<std::remove_cv_t<B>, std::byte>) {
      xxh3_hash_long_loop(acc.data(), input, len, secret, secret_len);
    } else {
      xxh3_hash_long_loop(acc.data(), reinterpret_cast<const std::byte*>(input), len, secret,
                          secret_len);
    }
  }

  return xxh3_merge_result<Bits>(acc.data(), static_cast<std::uint64_t>(len), secret, secret_len);
}

template <std::size_t Bits, ByteLike B>
  requires(Bits == 64 || Bits == 128)
[[nodiscard]] constexpr auto xxh3_oneshot(const B* input, std::size_t len,
                                          std::uint64_t seed) noexcept {
  if (len <= kMidSizeMax) {
    return xxh3_short<Bits>(input, len, kDefaultSecret.data(), seed);
  }

  if (seed == 0) {
    return xxh3_long_with_secret<Bits>(input, len, kDefaultSecret.data(), kXxh3DefaultSecretSize);
  }

  alignas(64) std::array<std::byte, kXxh3DefaultSecretSize> derived{};
  if consteval {
    derive_secret_scalar(derived.data(), seed);
  } else {
    xxh3_init_custom_secret(derived.data(), seed);
  }

  return xxh3_long_with_secret<Bits>(input, len, derived.data(), kXxh3DefaultSecretSize);
}

template <std::size_t Bits, ByteLike B>
  requires(Bits == 64 || Bits == 128)
[[nodiscard]] constexpr auto xxh3_oneshot_secret(const B* input, std::size_t len,
                                                 std::span<const std::byte> secret) noexcept {
  if (len <= kMidSizeMax) {
    return xxh3_short<Bits>(input, len, secret.data(), 0);
  }

  return xxh3_long_with_secret<Bits>(input, len, secret.data(), secret.size());
}
}  // namespace detail

[[nodiscard]] constexpr std::uint64_t xxh3_64(std::span<const std::byte> data,
                                              std::uint64_t seed = 0) noexcept {
  return detail::xxh3_oneshot<64>(data.data(), data.size(), seed);
}

[[nodiscard]] constexpr std::uint64_t xxh3_64(std::string_view data,
                                              std::uint64_t seed = 0) noexcept {
  if consteval {
    return detail::xxh3_oneshot<64>(data.data(), data.size(), seed);
  } else {
    return xxh3_64(std::as_bytes(std::span{data.data(), data.size()}), seed);
  }
}

[[nodiscard]] constexpr std::uint64_t xxh3_64(std::span<const std::uint8_t> data,
                                              std::uint64_t seed = 0) noexcept {
  if consteval {
    return detail::xxh3_oneshot<64>(data.data(), data.size(), seed);
  } else {
    return xxh3_64(std::as_bytes(data), seed);
  }
}

[[nodiscard]] constexpr std::expected<std::uint64_t, SecretError> xxh3_64_with_secret(
    std::span<const std::byte> data, std::span<const std::byte> secret) noexcept {
  if (secret.size() < kXxh3SecretSizeMin) {
    return std::unexpected(SecretError::TooShort);
  }

  return detail::xxh3_oneshot_secret<64>(data.data(), data.size(), secret);
}

[[nodiscard]] constexpr std::expected<std::uint64_t, SecretError> xxh3_64_with_secret(
    std::string_view data, std::span<const std::byte> secret) noexcept {
  if (secret.size() < kXxh3SecretSizeMin) {
    return std::unexpected(SecretError::TooShort);
  }

  if consteval {
    return detail::xxh3_oneshot_secret<64>(data.data(), data.size(), secret);
  } else {
    return detail::xxh3_oneshot_secret<64>(
        std::as_bytes(std::span{data.data(), data.size()}).data(), data.size(), secret);
  }
}

[[nodiscard]] constexpr std::expected<std::uint64_t, SecretError> xxh3_64_with_secret(
    std::span<const std::uint8_t> data, std::span<const std::byte> secret) noexcept {
  if (secret.size() < kXxh3SecretSizeMin) {
    return std::unexpected(SecretError::TooShort);
  }

  if consteval {
    return detail::xxh3_oneshot_secret<64>(data.data(), data.size(), secret);
  } else {
    return detail::xxh3_oneshot_secret<64>(std::as_bytes(data).data(), data.size(), secret);
  }
}

[[nodiscard]] constexpr Hash128 xxh3_128(std::span<const std::byte> data,
                                         std::uint64_t seed = 0) noexcept {
  return detail::xxh3_oneshot<128>(data.data(), data.size(), seed);
}

[[nodiscard]] constexpr Hash128 xxh3_128(std::string_view data, std::uint64_t seed = 0) noexcept {
  if consteval {
    return detail::xxh3_oneshot<128>(data.data(), data.size(), seed);
  } else {
    return xxh3_128(std::as_bytes(std::span{data.data(), data.size()}), seed);
  }
}

[[nodiscard]] constexpr Hash128 xxh3_128(std::span<const std::uint8_t> data,
                                         std::uint64_t seed = 0) noexcept {
  if consteval {
    return detail::xxh3_oneshot<128>(data.data(), data.size(), seed);
  } else {
    return xxh3_128(std::as_bytes(data), seed);
  }
}

[[nodiscard]] constexpr std::expected<Hash128, SecretError> xxh3_128_with_secret(
    std::span<const std::byte> data, std::span<const std::byte> secret) noexcept {
  if (secret.size() < kXxh3SecretSizeMin) {
    return std::unexpected(SecretError::TooShort);
  }

  return detail::xxh3_oneshot_secret<128>(data.data(), data.size(), secret);
}

[[nodiscard]] constexpr std::expected<Hash128, SecretError> xxh3_128_with_secret(
    std::string_view data, std::span<const std::byte> secret) noexcept {
  if (secret.size() < kXxh3SecretSizeMin) {
    return std::unexpected(SecretError::TooShort);
  }

  if consteval {
    return detail::xxh3_oneshot_secret<128>(data.data(), data.size(), secret);
  } else {
    return detail::xxh3_oneshot_secret<128>(
        std::as_bytes(std::span{data.data(), data.size()}).data(), data.size(), secret);
  }
}

[[nodiscard]] constexpr std::expected<Hash128, SecretError> xxh3_128_with_secret(
    std::span<const std::uint8_t> data, std::span<const std::byte> secret) noexcept {
  if (secret.size() < kXxh3SecretSizeMin) {
    return std::unexpected(SecretError::TooShort);
  }

  if consteval {
    return detail::xxh3_oneshot_secret<128>(data.data(), data.size(), secret);
  } else {
    return detail::xxh3_oneshot_secret<128>(std::as_bytes(data).data(), data.size(), secret);
  }
}

template <std::size_t Bits>
  requires(Bits == 64 || Bits == 128)
class Xxh3 {
 public:
  using Result = std::conditional_t<Bits == 64, std::uint64_t, Hash128>;

 private:
  alignas(64) std::array<std::uint64_t, detail::kAccCount> m_acc = detail::kInitAcc;
  alignas(64) std::array<std::byte, kXxh3DefaultSecretSize> m_custom_secret{};
  alignas(64) std::array<std::byte, detail::kInternalBufferSize> m_buffer{};
  std::size_t m_buffered_size{0};
  std::size_t m_nb_stripes_so_far{0};
  std::uint64_t m_total_len{0};
  std::size_t m_nb_stripes_per_block{0};
  std::size_t m_secret_limit{0};
  std::uint64_t m_seed{0};
  const std::byte* m_ext_secret{nullptr};

  [[nodiscard]] constexpr const std::byte* active_secret() const noexcept {
    if (m_ext_secret != nullptr) {
      return m_ext_secret;
    }

    return m_seed == 0 ? kDefaultSecret.data() : m_custom_secret.data();
  }

  constexpr void init_common(std::uint64_t seed, const std::byte* ext_secret,
                             std::size_t secret_len) noexcept {
    m_acc = detail::kInitAcc;
    m_buffered_size = 0;
    m_nb_stripes_so_far = 0;
    m_total_len = 0;
    m_seed = seed;
    m_ext_secret = ext_secret;
    m_secret_limit = secret_len - detail::kStripeLen;
    m_nb_stripes_per_block = m_secret_limit / detail::kSecretConsumeRate;
  }

  constexpr void consume_stripes(std::uint64_t* acc, std::size_t& nb_stripes_so_far,
                                 const std::byte* input, std::size_t nb_stripes,
                                 const std::byte* secret) const noexcept {
    if consteval {
      detail::xxh3_consume_stripes_scalar(acc, nb_stripes_so_far, m_nb_stripes_per_block, input,
                                          nb_stripes, secret, m_secret_limit);
    } else {
      detail::xxh3_consume_stripes(acc, nb_stripes_so_far, m_nb_stripes_per_block, input,
                                   nb_stripes, secret, m_secret_limit);
    }
  }

  constexpr void accumulate_last(std::uint64_t* acc, const std::byte* input,
                                 const std::byte* secret) const noexcept {
    if consteval {
      detail::xxh3_accumulate_512_scalar(acc, input, secret);
    } else {
      detail::xxh3_accumulate_512(acc, input, secret);
    }
  }

  constexpr void update_bytes(const std::byte* p, std::size_t len) noexcept {
    if (len == 0) {
      return;
    }

    m_total_len += static_cast<std::uint64_t>(len);
    if (m_buffered_size + len <= detail::kInternalBufferSize) {
      detail::copy_bytes(m_buffer.data() + m_buffered_size, p, len);
      m_buffered_size += len;
      return;
    }

    // Invariant after overflow: 64 <= m_buffered_size <= 256 so the final stripe is never
    // consumed early and finalize() avoids spurious scrambles at block boundaries.
    const std::byte* secret = active_secret();
    std::size_t fill = detail::kInternalBufferSize - m_buffered_size;
    detail::copy_bytes(m_buffer.data() + m_buffered_size, p, fill);
    p += fill;
    len -= fill;

    if (len >= detail::kStripeLen) {
      consume_stripes(m_acc.data(), m_nb_stripes_so_far, m_buffer.data(),
                      detail::kInternalBufferStripes, secret);
      std::size_t direct_stripes = (len - detail::kStripeLen) / detail::kStripeLen;
      if (direct_stripes > 0) {
        consume_stripes(m_acc.data(), m_nb_stripes_so_far, p, direct_stripes, secret);
        std::size_t consumed = direct_stripes * detail::kStripeLen;
        p += consumed;
        len -= consumed;
      }

      detail::copy_bytes(m_buffer.data(), p, len);
      m_buffered_size = len;
      return;
    }

    consume_stripes(m_acc.data(), m_nb_stripes_so_far, m_buffer.data(),
                    detail::kInternalBufferStripes - 1, secret);
    detail::copy_bytes(m_buffer.data(),
                       m_buffer.data() + detail::kInternalBufferSize - detail::kStripeLen,
                       detail::kStripeLen);
    detail::copy_bytes(m_buffer.data() + detail::kStripeLen, p, len);
    m_buffered_size = detail::kStripeLen + len;
  }

  template <detail::ByteLike B>
  constexpr void update_impl(const B* p, std::size_t len) noexcept {
    if (len == 0) {
      return;
    }

    if consteval {
      std::array<std::byte, detail::kStripeLen> chunk{};
      while (len > 0) {
        std::size_t n = len < chunk.size() ? len : chunk.size();
        for (std::size_t i = 0; i < n; ++i) {
          chunk[i] = static_cast<std::byte>(detail::byte_at(p, i));
        }

        update_bytes(chunk.data(), n);
        p += n;
        len -= n;
      }
    } else {
      update_bytes(reinterpret_cast<const std::byte*>(p), len);
    }
  }

 public:
  constexpr explicit Xxh3(std::uint64_t seed = 0) noexcept { reset(seed); }

  [[nodiscard]] static constexpr std::expected<Xxh3, SecretError> with_secret(
      std::span<const std::byte> secret) noexcept {
    if (secret.size() < kXxh3SecretSizeMin) {
      return std::unexpected(SecretError::TooShort);
    }

    Xxh3 state;
    state.init_common(0, secret.data(), secret.size());
    return state;
  }

  constexpr void reset(std::uint64_t seed = 0) noexcept {
    if (seed != 0) {
      if consteval {
        detail::derive_secret_scalar(m_custom_secret.data(), seed);
      } else {
        detail::xxh3_init_custom_secret(m_custom_secret.data(), seed);
      }
    }

    init_common(seed, nullptr, kXxh3DefaultSecretSize);
  }

  [[nodiscard]] constexpr std::expected<void, SecretError> reset_with_secret(
      std::span<const std::byte> secret) noexcept {
    if (secret.size() < kXxh3SecretSizeMin) {
      return std::unexpected(SecretError::TooShort);
    }

    init_common(0, secret.data(), secret.size());
    return {};
  }

  constexpr void update(std::span<const std::byte> data) noexcept {
    update_bytes(data.data(), data.size());
  }

  constexpr void update(std::string_view data) noexcept {
    if consteval {
      update_impl(data.data(), data.size());
    } else {
      update(std::as_bytes(std::span{data.data(), data.size()}));
    }
  }

  constexpr void update(std::span<const std::uint8_t> data) noexcept {
    if consteval {
      update_impl(data.data(), data.size());
    } else {
      update(std::as_bytes(data));
    }
  }

  [[nodiscard]] constexpr Result finalize() const noexcept {
    if (m_total_len <= detail::kMidSizeMax) {
      const std::byte* short_secret =
          m_ext_secret != nullptr ? m_ext_secret : kDefaultSecret.data();
      std::uint64_t short_seed = m_ext_secret != nullptr ? 0 : m_seed;
      return detail::xxh3_short<Bits>(m_buffer.data(), static_cast<std::size_t>(m_total_len),
                                      short_secret, short_seed);
    }

    const std::byte* secret = active_secret();
    alignas(64) std::array<std::uint64_t, detail::kAccCount> acc = m_acc;
    std::size_t nb_stripes_so_far = m_nb_stripes_so_far;
    std::size_t full_stripes = (m_buffered_size - 1) / detail::kStripeLen;
    if (full_stripes > 0) {
      consume_stripes(acc.data(), nb_stripes_so_far, m_buffer.data(), full_stripes, secret);
    }

    accumulate_last(acc.data(), m_buffer.data() + m_buffered_size - detail::kStripeLen,
                    secret + m_secret_limit - detail::kSecretLastAccStart);
    return detail::xxh3_merge_result<Bits>(acc.data(), m_total_len, secret,
                                           m_secret_limit + detail::kStripeLen);
  }
};

using Xxh3_64 = Xxh3<64>;
using Xxh3_128 = Xxh3<128>;
}  // namespace KLIB_NAMESPACE::hash