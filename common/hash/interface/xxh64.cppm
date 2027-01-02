module;

#include <macros/compiler.h>

export module erebus.hash:xxh64;

import std;
import :xxh_common;

export namespace KLIB_NAMESPACE::hash {
namespace detail {
[[nodiscard, gnu::always_inline]] constexpr std::uint64_t xxh64_round(std::uint64_t acc,
                                                                      std::uint64_t lane) noexcept {
  acc += lane * kPrime64_2;
  acc = std::rotl(acc, 31);
  return acc * kPrime64_1;
}

[[nodiscard, gnu::always_inline]] constexpr std::uint64_t xxh64_merge(std::uint64_t acc,
                                                                      std::uint64_t val) noexcept {
  val = xxh64_round(0, val);
  acc ^= val;
  return acc * kPrime64_1 + kPrime64_4;
}

template <ByteLike B>
[[nodiscard]] constexpr std::uint64_t xxh64_finalize_tail(std::uint64_t h, const B* p,
                                                          std::size_t rem) noexcept {
  while (rem >= 8) {
    std::uint64_t k1 = xxh64_round(0, load_le64(p));
    h ^= k1;
    h = std::rotl(h, 27) * kPrime64_1 + kPrime64_4;
    p += 8;
    rem -= 8;
  }

  if (rem >= 4) {
    h ^= static_cast<std::uint64_t>(load_le32(p)) * kPrime64_1;
    h = std::rotl(h, 23) * kPrime64_2 + kPrime64_3;
    p += 4;
    rem -= 4;
  }

  while (rem > 0) {
    h ^= static_cast<std::uint64_t>(byte_at(p)) * kPrime64_5;
    h = std::rotl(h, 11) * kPrime64_1;
    ++p;
    --rem;
  }

  return avalanche64(h);
}

template <ByteLike B>
[[nodiscard]] constexpr std::uint64_t xxh64_impl(const B* p, std::size_t len,
                                                 std::uint64_t seed) noexcept {
  std::uint64_t h = 0;
  std::size_t rem = len;

  if (len >= 32) {
    std::uint64_t v1 = seed + kPrime64_1 + kPrime64_2;
    std::uint64_t v2 = seed + kPrime64_2;
    std::uint64_t v3 = seed;
    std::uint64_t v4 = seed - kPrime64_1;

    while (rem >= 32) {
      v1 = xxh64_round(v1, load_le64(p));
      v2 = xxh64_round(v2, load_le64(p + 8));
      v3 = xxh64_round(v3, load_le64(p + 16));
      v4 = xxh64_round(v4, load_le64(p + 24));
      p += 32;
      rem -= 32;
    }

    h = std::rotl(v1, 1) + std::rotl(v2, 7) + std::rotl(v3, 12) + std::rotl(v4, 18);
    h = xxh64_merge(h, v1);
    h = xxh64_merge(h, v2);
    h = xxh64_merge(h, v3);
    h = xxh64_merge(h, v4);
  } else {
    h = seed + kPrime64_5;
  }

  h += static_cast<std::uint64_t>(len);
  return xxh64_finalize_tail(h, p, rem);
}
}  // namespace detail

[[nodiscard]] constexpr std::uint64_t xxh64(std::span<const std::byte> data,
                                            std::uint64_t seed = 0) noexcept {
  return detail::xxh64_impl(data.data(), data.size(), seed);
}

[[nodiscard]] constexpr std::uint64_t xxh64(std::string_view data,
                                            std::uint64_t seed = 0) noexcept {
  if consteval {
    return detail::xxh64_impl(data.data(), data.size(), seed);
  } else {
    return xxh64(std::as_bytes(std::span{data.data(), data.size()}), seed);
  }
}

[[nodiscard]] constexpr std::uint64_t xxh64(std::span<const std::uint8_t> data,
                                            std::uint64_t seed = 0) noexcept {
  if consteval {
    return detail::xxh64_impl(data.data(), data.size(), seed);
  } else {
    return xxh64(std::as_bytes(data), seed);
  }
}

class Xxh64 {
  static constexpr std::size_t kStripe = 32;

  std::uint64_t m_total_len{0};
  std::array<std::uint64_t, 4> m_v{};
  std::array<std::byte, kStripe> m_buf{};
  std::size_t m_buf_len{0};

  template <detail::ByteLike B>
  constexpr void update_impl(const B* p, std::size_t len) noexcept {
    if (len == 0) {
      return;
    }

    m_total_len += len;

    if (m_buf_len + len < kStripe) {
      detail::copy_bytes(m_buf.data() + m_buf_len, p, len);
      m_buf_len += len;
      return;
    }

    if (m_buf_len > 0) {
      std::size_t fill = kStripe - m_buf_len;
      detail::copy_bytes(m_buf.data() + m_buf_len, p, fill);
      const std::byte* b = m_buf.data();
      m_v[0] = detail::xxh64_round(m_v[0], detail::load_le64(b));
      m_v[1] = detail::xxh64_round(m_v[1], detail::load_le64(b + 8));
      m_v[2] = detail::xxh64_round(m_v[2], detail::load_le64(b + 16));
      m_v[3] = detail::xxh64_round(m_v[3], detail::load_le64(b + 24));
      p += fill;
      len -= fill;
      m_buf_len = 0;
    }

    while (len >= kStripe) {
      m_v[0] = detail::xxh64_round(m_v[0], detail::load_le64(p));
      m_v[1] = detail::xxh64_round(m_v[1], detail::load_le64(p + 8));
      m_v[2] = detail::xxh64_round(m_v[2], detail::load_le64(p + 16));
      m_v[3] = detail::xxh64_round(m_v[3], detail::load_le64(p + 24));
      p += kStripe;
      len -= kStripe;
    }

    if (len > 0) {
      detail::copy_bytes(m_buf.data(), p, len);
      m_buf_len = len;
    }
  }

 public:
  constexpr explicit Xxh64(std::uint64_t seed = 0) noexcept { reset(seed); }

  constexpr void reset(std::uint64_t seed = 0) noexcept {
    m_total_len = 0;
    m_v = {
        seed + detail::kPrime64_1 + detail::kPrime64_2,
        seed + detail::kPrime64_2,
        seed,
        seed - detail::kPrime64_1,
    };
    m_buf_len = 0;
  }

  constexpr void update(std::span<const std::byte> data) noexcept {
    update_impl(data.data(), data.size());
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

  [[nodiscard]] constexpr std::uint64_t finalize() const noexcept {
    std::uint64_t h = 0;
    if (m_total_len >= kStripe) {
      h = std::rotl(m_v[0], 1) + std::rotl(m_v[1], 7) + std::rotl(m_v[2], 12) +
          std::rotl(m_v[3], 18);
      h = detail::xxh64_merge(h, m_v[0]);
      h = detail::xxh64_merge(h, m_v[1]);
      h = detail::xxh64_merge(h, m_v[2]);
      h = detail::xxh64_merge(h, m_v[3]);
    } else {
      h = m_v[2] + detail::kPrime64_5;
    }

    h += m_total_len;
    return detail::xxh64_finalize_tail(h, m_buf.data(), m_buf_len);
  }
};
}  // namespace KLIB_NAMESPACE::hash