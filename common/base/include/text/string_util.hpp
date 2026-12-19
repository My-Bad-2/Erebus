#pragma once

#include <cstddef>
#include <span>
#include <string_view>

#include "internal/compiler.h"

namespace KLIB_NAMESPACE {
[[nodiscard]] constexpr std::string_view bounded_cstr(std::span<const char> buf) noexcept {
  std::size_t len = 0;
  while (len < buf.size() && buf[len] != '\0') {
    ++len;
  }

  return {buf.data(), len};
}
}  // namespace KLIB_NAMESPACE
