module;

#include <macros/compiler.h>

export module erebus.base:endian;

import std;

export namespace KLIB_NAMESPACE::endian {
[[nodiscard, gnu::always_inline]] constexpr std::uint16_t load_le16(
    std::span<const std::byte, 2> p) noexcept {
  return static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[0]) |
                                    (static_cast<std::uint16_t>(p[1]) << 8));
}

[[nodiscard, gnu::always_inline]] constexpr std::uint32_t load_le24(
    std::span<const std::byte, 3> p) noexcept {
  return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
         (static_cast<std::uint32_t>(p[2]) << 16);
}

[[nodiscard, gnu::always_inline]] constexpr std::uint32_t load_le32(
    std::span<const std::byte, 4> p) noexcept {
  return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
         (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

[[nodiscard, gnu::always_inline]] constexpr std::uint64_t load_le64(
    std::span<const std::byte, 8> p) noexcept {
  std::uint64_t low = load_le32(p.first<4>());
  std::uint64_t high = load_le32(p.last<4>());
  return low | (high << 32);
}

[[gnu::always_inline]] constexpr void store_le16(std::span<std::byte, 2> p,
                                                 std::uint16_t v) noexcept {
  p[0] = static_cast<std::byte>(v & 0xFFu);
  p[1] = static_cast<std::byte>((v >> 8) & 0xFFu);
}

[[gnu::always_inline]] constexpr void store_le24(std::span<std::byte, 3> p,
                                                 std::uint32_t v) noexcept {
  for (int i = 0; i < 3; ++i) {
    p[i] = static_cast<std::byte>((v >> (8 * i)) & 0xFFu);
  }
}

[[gnu::always_inline]] constexpr void store_le32(std::span<std::byte, 4> p,
                                                 std::uint32_t v) noexcept {
  for (int i = 0; i < 4; ++i) {
    p[i] = static_cast<std::byte>((v >> (8 * i)) & 0xFFu);
  }
}

[[gnu::always_inline]] constexpr void store_le64(std::span<std::byte, 8> p,
                                                 std::uint64_t v) noexcept {
  store_le32(p.first<4>(), static_cast<std::uint32_t>(v));
  store_le32(p.last<4>(), static_cast<std::uint32_t>(v >> 32));
}

[[nodiscard, gnu::always_inline]] constexpr std::uint16_t load_le16(std::span<const std::byte> p,
                                                                    std::size_t off) noexcept {
  return load_le16(p.subspan(off).first<2>());
}

[[nodiscard, gnu::always_inline]] constexpr std::uint32_t load_le32(std::span<const std::byte> p,
                                                                    std::size_t off) noexcept {
  return load_le32(p.subspan(off).first<4>());
}

[[nodiscard, gnu::always_inline]] constexpr std::uint64_t load_le64(std::span<const std::byte> p,
                                                                    std::size_t off) noexcept {
  return load_le64(p.subspan(off).first<8>());
}

[[gnu::always_inline]] constexpr void store_le16(std::span<std::byte> p, std::size_t off,
                                                 std::uint16_t v) noexcept {
  store_le16(p.subspan(off).first<2>(), v);
}

[[gnu::always_inline]] constexpr void store_le32(std::span<std::byte> p, std::size_t off,
                                                 std::uint32_t v) noexcept {
  store_le32(p.subspan(off).first<4>(), v);
}

[[gnu::always_inline]] constexpr void store_le64(std::span<std::byte> p, std::size_t off,
                                                 std::uint64_t v) noexcept {
  store_le64(p.subspan(off).first<8>(), v);
}
}  // namespace KLIB_NAMESPACE::endian
