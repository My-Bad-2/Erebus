#pragma once

#include <cstddef>
#include <limits>
#include <string_view>
#include <type_traits>

#include "internal/compiler.h"

namespace KLIB_NAMESPACE {
namespace detail {
// These functions are intentionally undefined and non-constexpr. If constant
// evaluation enters a branch calling one of them, the compiler will halt.
[[gnu::error("Cannot mix explicit and implicit format arguments")]]
void compile_error_mixed_format_args();

[[gnu::error("Unescaped '{' inside format placeholder")]]
void compile_error_unescaped_open_brace();

[[gnu::error("Missing closing '}' in format string")]]
void compile_error_missing_close_brace();

[[gnu::error("Unescaped '}' in format string (must be written as '}}')")]]
void compile_error_unescaped_close_brace();

[[gnu::error("Number of implicit format placeholders does not match provided arguments")]]
void compile_error_implicit_arg_mismatch();

[[gnu::error("Explicit format index out of bounds for provided arguments")]]
void compile_error_explicit_arg_out_of_bounds();

[[gnu::error("Invalid character in format placeholder before ':' or '}'")]]
void compile_error_invalid_format_spec();

class FormatValidator {
  std::string_view m_str;
  std::size_t m_num_args;

  std::size_t m_auto_idx = 0;
  bool m_implicit_mode = false;
  bool m_explicit_mode = false;

  constexpr void use_implicit() {
    if (m_explicit_mode) compile_error_mixed_format_args();
    m_implicit_mode = true;
    ++m_auto_idx;
  }

  constexpr void use_explicit(const std::size_t idx) {
    if (m_implicit_mode) compile_error_mixed_format_args();
    m_explicit_mode = true;
    if (idx >= m_num_args) compile_error_explicit_arg_out_of_bounds();
  }

 public:
  constexpr FormatValidator(std::string_view str, std::size_t num_args) noexcept
      : m_str(str), m_num_args(num_args) {}

  constexpr void validate() {
    for (std::size_t i = 0; i < m_str.size(); ++i) {
      if (m_str[i] == '{') {
        // Handle escaped '{{'
        if (i + 1 < m_str.size() && m_str[i + 1] == '{') {
          ++i;
          continue;
        }

        ++i;
        std::size_t arg_idx = 0;
        bool has_explicit = false;

        // Parse positional index (e.g., {1})
        while (i < m_str.size() && m_str[i] >= '0' && m_str[i] <= '9') {
          const std::size_t digit = static_cast<std::size_t>(m_str[i] - '0');
          if (arg_idx > (std::numeric_limits<std::size_t>::max() - digit) / 10) {
            compile_error_explicit_arg_out_of_bounds();
          }
          arg_idx = (arg_idx * 10) + digit;
          has_explicit = true;
          ++i;
        }

        if (has_explicit)
          use_explicit(arg_idx);
        else
          use_implicit();

        if (i < m_str.size() && m_str[i] != ':' && m_str[i] != '}') {
          if (m_str[i] == '{') compile_error_unescaped_open_brace();
          compile_error_invalid_format_spec();
        }

        // Advance to the closing '}', checking for invalid nested '{'
        while (i < m_str.size() && m_str[i] != '}') {
          if (m_str[i] == '{') compile_error_unescaped_open_brace();
          ++i;
        }

        if (i == m_str.size() || m_str[i] != '}') compile_error_missing_close_brace();
      } else if (m_str[i] == '}') {
        // Handle escaped '}}'
        if (i + 1 < m_str.size() && m_str[i + 1] == '}')
          ++i;
        else
          compile_error_unescaped_close_brace();
      }
    }

    if (!m_explicit_mode && m_auto_idx != m_num_args) compile_error_implicit_arg_mismatch();
  }
};
}  // namespace detail

template <typename... Args>
class basic_format_string {
  std::string_view m_format_str;

 public:
  template <std::size_t N>
  consteval basic_format_string(const char (&str)[N]) noexcept : m_format_str(str, N - 1) {
    detail::FormatValidator validator(m_format_str, sizeof...(Args));
    validator.validate();
  }

  [[nodiscard]] constexpr std::string_view get() const noexcept { return m_format_str; }

  constexpr operator std::string_view() const noexcept { return m_format_str; }
};

template <typename... Args>
using format_string = basic_format_string<std::type_identity_t<Args>...>;
}  // namespace KLIB_NAMESPACE
