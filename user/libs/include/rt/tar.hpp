#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <maths.hpp>
#include <optional>
#include <span>
#include <string_view>

#include "sys/errors.hpp"

namespace user::rt::tar {
struct Entry {
  std::string_view prefix{};
  std::string_view name{};
  std::span<const std::byte> data{};
  std::uint32_t mode{0};
  char type{'0'};

  [[nodiscard]] constexpr bool is_regular_file() const noexcept {
    return type == '0' || type == '\0';
  }

  [[nodiscard]] constexpr bool is_directory() const noexcept { return type == '5'; }

  // Compares against `path` (handling optional ustar `prefix` without allocating).
  [[nodiscard]] constexpr bool matches_path(std::string_view path) const noexcept {
    if (path.starts_with("./")) {
      path.remove_prefix(2);
    }

    std::string_view local_name = name;
    if (local_name.starts_with("./")) {
      local_name.remove_prefix(2);
    }

    if (prefix.empty()) {
      return local_name == path;
    }

    std::string_view local_prefix = prefix;
    if (local_prefix.starts_with("./")) {
      local_prefix.remove_prefix(2);
    }

    return path.size() == local_prefix.size() + 1 + local_name.size() &&
           path.starts_with(local_prefix) && path[local_prefix.size()] == '/' &&
           path.ends_with(local_name);
  }
};

namespace detail {
constexpr std::size_t BLOCK_SIZE = 512;
constexpr std::size_t CHKSUM_OFFSET = 148;
constexpr std::size_t CHKSUM_SIZE = 8;

[[nodiscard]] constexpr bool is_zero_block(const std::span<const std::byte> block) noexcept {
  for (const std::byte b : block) {
    if (b != std::byte{0}) {
      return false;
    }
  }

  return true;
}

[[nodiscard]] constexpr std::string_view trim_cstr(std::span<const std::byte> field) noexcept {
  std::size_t len = 0;
  while (len < field.size() && field[len] != std::byte{0}) {
    ++len;
  }

  return {reinterpret_cast<const char*>(field.data()), len};
}

[[nodiscard]] constexpr std::optional<std::uint64_t> parse_octal(
    std::span<const std::byte> field) noexcept {
  std::size_t i = 0;
  while (i < field.size() && field[i] == std::byte{' '}) {
    ++i;
  }

  std::uint64_t value = 0;
  bool any_digit = false;
  for (; i < field.size(); ++i) {
    const char c = static_cast<char>(field[i]);
    if (c == '\0' || c == ' ') {
      break;
    }

    if (c < '0' || c > '7') {
      return std::nullopt;
    }

    if (value > (~std::uint64_t{0} >> 3)) {
      return std::nullopt;
    }

    value = (value << 3) | static_cast<std::uint64_t>(c - '0');
    any_digit = true;
  }

  return any_digit ? std::optional{value} : std::optional<std::uint64_t>{0};
}

[[nodiscard]] constexpr bool verify_checksum(std::span<const std::byte> hdr) noexcept {
  const auto stored = parse_octal(hdr.subspan(CHKSUM_OFFSET, CHKSUM_SIZE));
  if (!stored) {
    return false;
  }

  std::uint64_t sum = 0;
  for (std::size_t i = 0; i < BLOCK_SIZE; ++i) {
    if (i >= CHKSUM_OFFSET && i < CHKSUM_OFFSET + CHKSUM_SIZE) {
      sum += static_cast<std::uint64_t>(' ');
    } else {
      sum += static_cast<std::uint64_t>(hdr[i]);
    }
  }

  return sum == *stored;
}
}  // namespace detail

// Iterates every entry in a ustar archive. `fn(const Entry&)` returns true to continue or false
// to stop early. Returns InvalidArgument if a header or entry is malformed or truncated.
template <typename Fn>
[[nodiscard]] sys::Result<void> for_each(std::span<const std::byte> archive, Fn&& fn) noexcept {
  std::size_t offset = 0;
  while (offset + detail::BLOCK_SIZE <= archive.size()) {
    auto hdr = archive.subspan(offset, detail::BLOCK_SIZE);
    if (detail::is_zero_block(hdr)) {
      return {};  // Standard end-of-archive marker.
    }

    // Accept both POSIX "ustar\0" and GNU "ustar ".
    if (detail::trim_cstr(hdr.subspan(257, 5)) != "ustar" || !detail::verify_checksum(hdr))
        [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    auto size = detail::parse_octal(hdr.subspan(124, 12));
    auto mode = detail::parse_octal(hdr.subspan(100, 8));
    if (!size || !mode) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    const std::size_t data_offset = offset + detail::BLOCK_SIZE;
    if (*size > archive.size() - data_offset) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    const Entry entry{
        .prefix = detail::trim_cstr(hdr.subspan(345, 155)),
        .name = detail::trim_cstr(hdr.subspan(0, 100)),
        .data = archive.subspan(data_offset, *size),
        .mode = static_cast<std::uint32_t>(*mode),
        .type = static_cast<char>(hdr[156]),
    };

    if (!fn(entry)) {
      return {};
    }

    auto padded = ulib::maths::align_up_checked(*size, detail::BLOCK_SIZE);
    if (!padded) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    auto next = ulib::maths::checked_add(data_offset, *padded);
    if (!next) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    offset = *next;
  }

  return {};
}

// Finds a regular file by path inside a ustar archive without copying its contents.
[[nodiscard]] inline sys::Result<std::span<const std::byte>> find(
    std::span<const std::byte> archive, std::string_view path) noexcept {
  std::optional<std::span<const std::byte>> found;
  const auto status = for_each(archive, [&](const Entry& entry) {
    if (entry.is_regular_file() && entry.matches_path(path)) {
      found = entry.data;
      return false;
    }

    return true;
  });

  if (!status) {
    return std::unexpected(status.error());
  }

  if (!found) {
    return std::unexpected(sys::Error::NotFound);
  }

  return *found;
}
}  // namespace user::rt::tar