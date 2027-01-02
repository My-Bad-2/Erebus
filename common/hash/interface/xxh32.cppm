module;

#include <macros/compiler.h>

export module erebus.hash:xxh32;

import std;
import :xxh_common;

export namespace KLIB_NAMESPACE::hash {
namespace detail {
[[nodiscard, gnu::always_inline]] constexpr std::uint32_t xxh32_round(std::uint32_t acc,
                                                                      std::uint32_t lane) noexcept {
  acc += lane * kPrime32_2;
  acc = std::rotl(acc, 13);
  return acc * kPrime32_1;
}

template <ByteLike B>
[[nodiscard]] constexpr std::uint32_t xxh32_finalize_tail(std::uint32_t h, const B* p,
                                                          std::size_t rem) noexcept {
  while (rem >= 4) {
    h += load_le32(p) * kPrime32_3;
    h = std::rotl(h, 17) * kPrime32_4;
    p += 4;
    rem -= 4;
  }

  while (rem > 0) {
    h += static_cast<std::uint32_t>(byte_at(p)) * kPrime32_5;
    h = std::rotl(h, 11) * kPrime32_1;
    ++p;
    --rem;
  }

  return avalanche32(h);
}

template <ByteLike B>
[[nodiscard]] constexpr std::uint32_t xxh32_impl(const B* p, std::size_t len,
                                                 std::uint32_t seed) noexcept {
  std::uint32_t h = 0;
  std::size_t rem = len;

  if (len >= 16) {
    std::uint32_t v1 = seed + kPrime32_1 + kPrime32_2;
    std::uint32_t v2 = seed + kPrime32_2;
    std::uint32_t v3 = seed;
    std::uint32_t v4 = seed - kPrime32_1;

    while (rem >= 16) {
      v1 = xxh32_round(v1, load_le32(p));
      v2 = xxh32_round(v2, load_le32(p + 4));
      v3 = xxh32_round(v3, load_le32(p + 8));
      v4 = xxh32_round(v4, load_le32(p + 12));
      p += 16;
      rem -= 16;
    }

    h = std::rotl(v1, 1) + std::rotl(v2, 7) + std::rotl(v3, 12) + std::rotl(v4, 18);
  } else {
    h = seed + kPrime32_5;
  }

  h += static_cast<std::uint32_t>(len);
  return xxh32_finalize_tail(h, p, rem);
}
}  // namespace detail

[[nodiscard]] constexpr std::uint32_t xxh32(std::span<const std::byte> data,
                                            std::uint32_t seed = 0) noexcept {
  return detail::xxh32_impl(data.data(), data.size(), seed);
}

[[nodiscard]] constexpr std::uint32_t xxh32(std::string_view data,
                                            std::uint32_t seed = 0) noexcept {
  if consteval {
    return detail::xxh32_impl(data.data(), data.size(), seed);
  } else {
    return xxh32(std::as_bytes(std::span{data.data(), data.size()}), seed);
  }
}

[[nodiscard]] constexpr std::uint32_t xxh32(std::span<const std::uint8_t> data,
                                            std::uint32_t seed = 0) noexcept {
  if consteval {
    return detail::xxh32_impl(data.data(), data.size(), seed);
  } else {
    return xxh32(std::as_bytes(data), seed);
  }
}

class Xxh32 {
  static constexpr std::size_t kStripe = 16;

  std::uint32_t m_total_len_32{0};
  std::uint32_t m_large_len{0};
  std::array<std::uint32_t, 4> m_v{};
  std::array<std::byte, kStripe> m_buf{};
  std::size_t m_buf_len{0};

  template <detail::ByteLike B>
  constexpr void update_impl(const B* p, std::size_t len) noexcept {
    if (len == 0) {
      return;
    }

    m_total_len_32 += static_cast<std::uint32_t>(len);
    m_large_len |= static_cast<std::uint32_t>(len >= kStripe || m_total_len_32 >= kStripe);

    if (m_buf_len + len < kStripe) {
      detail::copy_bytes(m_buf.data() + m_buf_len, p, len);
      m_buf_len += len;
      return;
    }

    if (m_buf_len > 0) {
      std::size_t fill = kStripe - m_buf_len;
      detail::copy_bytes(m_buf.data() + m_buf_len, p, fill);
      const std::byte* b = m_buf.data();
      m_v[0] = detail::xxh32_round(m_v[0], detail::load_le32(b));
      m_v[1] = detail::xxh32_round(m_v[1], detail::load_le32(b + 4));
      m_v[2] = detail::xxh32_round(m_v[2], detail::load_le32(b + 8));
      m_v[3] = detail::xxh32_round(m_v[3], detail::load_le32(b + 12));
      p += fill;
      len -= fill;
      m_buf_len = 0;
    }

    while (len >= kStripe) {
      m_v[0] = detail::xxh32_round(m_v[0], detail::load_le32(p));
      m_v[1] = detail::xxh32_round(m_v[1], detail::load_le32(p + 4));
      m_v[2] = detail::xxh32_round(m_v[2], detail::load_le32(p + 8));
      m_v[3] = detail::xxh32_round(m_v[3], detail::load_le32(p + 12));
      p += kStripe;
      len -= kStripe;
    }

    if (len > 0) {
      detail::copy_bytes(m_buf.data(), p, len);
      m_buf_len = len;
    }
  }

 public:
  constexpr explicit Xxh32(std::uint32_t seed = 0) noexcept { reset(seed); }

  constexpr void reset(std::uint32_t seed = 0) noexcept {
    m_total_len_32 = 0;
    m_large_len = 0;
    m_v = {
        seed + detail::kPrime32_1 + detail::kPrime32_2,
        seed + detail::kPrime32_2,
        seed,
        seed - detail::kPrime32_1,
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

  [[nodiscard]] constexpr std::uint32_t finalize() const noexcept {
    std::uint32_t h = m_large_len != 0 ? (std::rotl(m_v[0], 1) + std::rotl(m_v[1], 7) +
                                          std::rotl(m_v[2], 12) + std::rotl(m_v[3], 18))
                                       : (m_v[2] + detail::kPrime32_5);
    h += m_total_len_32;
    return detail::xxh32_finalize_tail(h, m_buf.data(), m_buf_len);
  }
};
}  // namespace KLIB_NAMESPACE::hash