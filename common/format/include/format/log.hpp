#pragma once

#include <cstddef>
#include <cstdint>
#include <format/kformat.hpp>
#include <source_location>
#include <span>
#include <string_view>

#include "internal/compiler.h"

namespace KLIB_NAMESPACE::log {
enum class Level : std::uint8_t { Trace = 0, Debug = 1, Info = 2, Warn = 3, Error = 4, Fatal = 5 };

inline constexpr std::size_t LINE_BUFFER_SIZE = 512;
inline constexpr int FILE_WIDTH = 14;
inline constexpr int LINE_WIDTH = 4;
inline constexpr int ORIGIN_WIDTH = FILE_WIDTH + 1 + LINE_WIDTH;

struct LogStyle {
  color::fg f;
  color::bg b;
  color::style s;
};

[[nodiscard]] constexpr LogStyle get_level_style(Level lvl) noexcept {
  switch (lvl) {
    case Level::Trace:
      return {.f = color::fg::white, .b = color::bg::reset, .s = color::style::dim};
    case Level::Debug:
      return {.f = color::fg::cyan, .b = color::bg::reset, .s = color::style::none};
    case Level::Info:
      return {.f = color::fg::green, .b = color::bg::reset, .s = color::style::none};
    case Level::Warn:
      return {.f = color::fg::yellow, .b = color::bg::reset, .s = color::style::bold};
    case Level::Error:
      return {.f = color::fg::red, .b = color::bg::reset, .s = color::style::bold};
    case Level::Fatal:
      return {.f = color::fg::white, .b = color::bg::red, .s = color::style::bold};
    default:
      return {.f = color::fg::reset, .b = color::bg::reset, .s = color::style::none};
  }
}

[[nodiscard]] constexpr std::string_view level_name(Level lvl) noexcept {
  switch (lvl) {
    case Level::Trace:
      return "TRC";
    case Level::Debug:
      return "DBG";
    case Level::Info:
      return "INF";
    case Level::Warn:
      return "WRN";
    case Level::Error:
      return "ERR";
    case Level::Fatal:
      return "FTL";
    default:
      return "???";
  }
}

[[nodiscard]] constexpr std::string_view basename(std::string_view path) noexcept {
  const auto idx = path.find_last_of("/\\");
  return (idx == std::string_view::npos) ? path : path.substr(idx + 1);
}

template <typename... Args>
struct LocStr {
  format_string<Args...> fmt;
  std::string_view file;
  std::uint_least32_t line;

  template <std::size_t N>
  consteval LocStr(const char (&s)[N],
                   std::source_location l = std::source_location::current()) noexcept
      : fmt(s), file(basename(l.file_name())), line(l.line()) {}
};

template <Level Lvl>
constexpr void begin_line(StringBuffer& buf) noexcept {
  constexpr LogStyle style = get_level_style(Lvl);
  constexpr std::string_view name = level_name(Lvl);
  format_to(buf, "[{}] ", styled(name, style.f, style.b, style.s));
}

inline void ensure_newline(StringBuffer& buf) noexcept {
  const std::span<char> active_span = buf.active_span();
  if (active_span.empty()) [[unlikely]] {
    return;
  }

  if (active_span.back() != '\n') {
    if (const std::span<char> slot = buf.advance(1); !slot.empty()) {
      slot.front() = '\n';
    } else {
      active_span.back() = '\n';
    }
  }
}
}  // namespace KLIB_NAMESPACE::log
