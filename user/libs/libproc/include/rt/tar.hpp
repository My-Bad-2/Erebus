#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <math/maths.hpp>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>

#include "sys/errors.hpp"

namespace user::rt::tar {
namespace detail {
constexpr std::size_t BLOCK_SIZE = 512;
constexpr std::size_t CHKSUM_OFFSET = 148;
constexpr std::size_t CHKSUM_SIZE = 8;

[[nodiscard]] constexpr std::string_view strip_leading_dots(std::string_view sv) noexcept {
  while (sv.starts_with("./") || sv.starts_with('/')) {
    sv.remove_prefix(sv.starts_with("./") ? 2 : 1);
  }

  return sv;
}

[[nodiscard]] constexpr bool has_dotdot_component(std::string_view sv) noexcept {
  std::size_t pos = 0;
  while (pos < sv.size()) {
    const std::size_t slash = sv.find('/', pos);
    const std::string_view part =
        slash == std::string_view::npos ? sv.substr(pos) : sv.substr(pos, slash - pos);

    if (part == "..") {
      return true;
    }

    if (slash == std::string_view::npos) {
      break;
    }

    pos = slash + 1;
  }

  return false;
}

[[nodiscard]] constexpr bool is_zero_block(std::span<const std::byte> block) noexcept {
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
    std::span<const std::byte> field, bool require_digits = false) noexcept {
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

  if (!any_digit) {
    return require_digits ? std::nullopt : std::optional<std::uint64_t>{0};
  }

  return value;
}

[[nodiscard]] constexpr bool verify_checksum(std::span<const std::byte> hdr) noexcept {
  const auto stored = parse_octal(hdr.subspan(CHKSUM_OFFSET, CHKSUM_SIZE), true);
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

  [[nodiscard]] constexpr std::string_view basename() const noexcept {
    const std::size_t slash = name.rfind('/');
    return slash == std::string_view::npos ? name : name.substr(slash + 1);
  }

  // Rejects empty names, absolute paths, and `..` traversal components in untrusted archives.
  [[nodiscard]] constexpr bool is_safe_path() const noexcept {
    return !name.empty() && !name.starts_with('/') && !prefix.starts_with('/') &&
           !detail::has_dotdot_component(prefix) && !detail::has_dotdot_component(name);
  }

  // Compares against `path` (handling optional ustar `prefix` without allocating).
  [[nodiscard]] constexpr bool matches_path(std::string_view path) const noexcept {
    path = detail::strip_leading_dots(path);
    const std::string_view local_name = detail::strip_leading_dots(name);
    const std::string_view local_prefix = detail::strip_leading_dots(prefix);

    if (local_prefix.empty()) {
      return local_name == path;
    }

    return path.size() == local_prefix.size() + 1 + local_name.size() &&
           path.starts_with(local_prefix) && path[local_prefix.size()] == '/' &&
           path.ends_with(local_name);
  }
};

// Iterates every entry in a ustar archive. `fn(const Entry&)` may return `bool` (false stops early)
// or `void`. Returns InvalidArgument if a header, entry, or trailing block is malformed/truncated.
template <typename Fn>
  requires std::invocable<Fn&, const Entry&>
[[nodiscard]] sys::Result<void> for_each(std::span<const std::byte> archive, Fn&& fn) noexcept {
  std::size_t offset = 0;
  while (offset + detail::BLOCK_SIZE <= archive.size()) {
    const auto hdr = archive.subspan(offset, detail::BLOCK_SIZE);
    if (detail::is_zero_block(hdr)) {
      return {};  // Standard end-of-archive marker.
    }

    // Accept both POSIX "ustar\0" and GNU "ustar ".
    const char magic_tail = static_cast<char>(hdr[262]);
    if (detail::trim_cstr(hdr.subspan(257, 5)) != "ustar" ||
        (magic_tail != '\0' && magic_tail != ' ') || !detail::verify_checksum(hdr)) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    const auto size = detail::parse_octal(hdr.subspan(124, 12));
    const auto mode = detail::parse_octal(hdr.subspan(100, 8));
    if (!size || !mode) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    const std::size_t data_offset = offset + detail::BLOCK_SIZE;
    const auto padded = ulib::maths::align_up_checked(*size, detail::BLOCK_SIZE);
    const auto next = padded ? ulib::maths::checked_add(data_offset, *padded) : std::nullopt;
    if (!next || *next > archive.size()) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    const Entry entry{
        .prefix = detail::trim_cstr(hdr.subspan(345, 155)),
        .name = detail::trim_cstr(hdr.subspan(0, 100)),
        .data = archive.subspan(data_offset, *size),
        .mode = static_cast<std::uint32_t>(*mode),
        .type = static_cast<char>(hdr[156]),
    };

    if constexpr (std::convertible_to<std::invoke_result_t<Fn&, const Entry&>, bool>) {
      if (!fn(entry)) {
        return {};
      }
    } else {
      fn(entry);
    }

    offset = *next;
  }

  if (offset != archive.size()) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  return {};
}

// Finds a regular file entry by path inside a ustar archive without copying its contents.
[[nodiscard]] inline sys::Result<Entry> find_entry(std::span<const std::byte> archive,
                                                   std::string_view path) noexcept {
  std::optional<Entry> found;
  const auto status = for_each(archive, [&](const Entry& entry) {
    if (entry.is_regular_file() && entry.matches_path(path)) {
      found = entry;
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

// Finds a regular file's payload by path inside a ustar archive without copying.
[[nodiscard]] inline sys::Result<std::span<const std::byte>> find(
    std::span<const std::byte> archive, std::string_view path) noexcept {
  return find_entry(archive, path).transform([](const Entry& entry) { return entry.data; });
}
}  // namespace user::rt::tar
