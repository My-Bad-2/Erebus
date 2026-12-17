#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <span>
#include <string_view>
#include <utility>

#include "rt/vfs/types.hpp"
#include "sys/errors.hpp"

namespace user::rt::vfs {
// Canonicalizes an absolute path into `out` ("/" or "/a/b", no ".", "..", "//", trailing "/", or
// NUL). Clamps ".." at root, rejects empty/non-absolute paths and components > MAX_NAME.
[[nodiscard]] constexpr sys::Result<std::size_t> canonicalize_path(std::string_view raw,
                                                                   std::span<char> out) noexcept {
  if (raw.empty() || raw[0] != '/' || out.empty()) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  constexpr std::size_t MAX_DEPTH = 64;
  std::array<std::string_view, MAX_DEPTH> comps{};
  std::size_t depth = 0;

  std::size_t i = 0;
  while (i < raw.size()) {
    while (i < raw.size() && raw[i] == '/') {
      ++i;
    }

    if (i >= raw.size()) {
      break;
    }

    const std::size_t start = i;
    while (i < raw.size() && raw[i] != '/') {
      if (raw[i] == '\0') [[unlikely]] {
        return std::unexpected(sys::Error::InvalidArgument);
      }

      ++i;
    }

    const std::string_view comp = raw.substr(start, i - start);
    if (comp.size() > MAX_NAME) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    if (comp == ".") {
      continue;
    }

    if (comp == "..") {
      if (depth > 0) {
        --depth;
      }

      continue;
    }

    if (depth >= MAX_DEPTH) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    comps[depth++] = comp;
  }

  if (depth == 0) {
    out[0] = '/';
    return std::size_t{1};
  }

  const std::size_t cap = std::min(out.size(), MAX_PATH);
  std::size_t pos = 0;
  for (std::size_t c = 0; c < depth; ++c) {
    const std::string_view comp = comps[c];
    if (pos + 1 + comp.size() > cap) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    out[pos++] = '/';
    std::copy_n(comp.data(), comp.size(), out.data() + pos);
    pos += comp.size();
  }

  return pos;
}

// Validates that `path` is already canonical ("/" or "/a/b", no ".", "..", "//", trailing "/",
// embedded NUL, or component > MAX_NAME).
[[nodiscard]] constexpr bool is_canonical_path(std::string_view path) noexcept {
  if (path.empty() || path.size() > MAX_PATH || path[0] != '/') {
    return false;
  }

  if (path.size() > 1 && path.back() == '/') {
    return false;
  }

  std::size_t i = 1;
  while (i < path.size()) {
    if (path[i] == '/') {
      return false;
    }

    const std::size_t start = i;
    while (i < path.size() && path[i] != '/') {
      if (path[i] == '\0') {
        return false;
      }

      ++i;
    }

    const std::string_view comp = path.substr(start, i - start);
    if (comp.size() > MAX_NAME || comp == "." || comp == "..") {
      return false;
    }

    if (i < path.size()) {
      ++i;
    }
  }

  return true;
}

// Splits a canonical path into (parent, leaf):
//   "/a/b/c" -> ("/a/b", "c")
//   "/foo"   -> ("/", "foo")
//   "/"      -> ("/", "")
[[nodiscard]] constexpr std::pair<std::string_view, std::string_view> split_parent_leaf(
    std::string_view canonical) noexcept {
  if (canonical == "/" || canonical.empty()) {
    return {"/", ""};
  }

  const std::size_t slash = canonical.rfind('/');
  if (slash == std::string_view::npos || slash == 0) {
    return {"/", canonical.substr(1)};
  }

  return {canonical.substr(0, slash), canonical.substr(slash + 1)};
}

[[nodiscard]] constexpr bool has_nested_components(std::string_view canonical) noexcept {
  return canonical.size() > 1 && canonical.find('/', 1) != std::string_view::npos;
}

[[nodiscard]] constexpr bool prefix_matches(std::string_view canonical_path,
                                            std::string_view canonical_prefix) noexcept {
  if (canonical_prefix == "/") {
    return !canonical_path.empty() && canonical_path[0] == '/';
  }

  return canonical_path.size() >= canonical_prefix.size() &&
         canonical_path.substr(0, canonical_prefix.size()) == canonical_prefix &&
         (canonical_path.size() == canonical_prefix.size() ||
          canonical_path[canonical_prefix.size()] == '/');
}

[[nodiscard]] constexpr std::string_view strip_prefix(std::string_view canonical_path,
                                                      std::string_view canonical_prefix) noexcept {
  if (canonical_prefix == "/") {
    return canonical_path;
  }

  if (canonical_path.size() > canonical_prefix.size()) {
    return canonical_path.substr(canonical_prefix.size());
  }

  return "/";
}
}  // namespace user::rt::vfs
