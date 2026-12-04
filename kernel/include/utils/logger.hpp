#pragma once

#include <kformat.hpp>
#include <source_location>
#include <utility>

#include "hal/hal.hpp"
#include "utils/locks/locks.hpp"

namespace kernel::drivers::uart {
class SerialPort;
}

namespace kernel::utils::logger {
enum class Level { Trace, Debug, Info, Warn, Error, Fatal };
constexpr auto ACTIVE_LOG_LEVEL = Level::Trace;

namespace detail {
inline constexpr std::size_t LINE_BUFFER_SIZE = 512;

// Where a line comes from takes this much room, whatever it is, so that messages line up: the
// file name in 14 columns, a colon, and the line in 4.
inline constexpr int FILE_WIDTH = 14;
inline constexpr int LINE_WIDTH = 4;
inline constexpr int ORIGIN_WIDTH = FILE_WIDTH + 1 + LINE_WIDTH;

struct LogStyle {
  klib::color::fg f;
  klib::color::bg b;
  klib::color::style s;
};

[[nodiscard]] constexpr LogStyle get_level_style(const Level lvl) noexcept {
  using namespace klib;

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

[[nodiscard]] constexpr std::string_view level_name(const Level lvl) noexcept {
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

[[nodiscard]] constexpr std::string_view basename(const std::string_view path) noexcept {
  const auto idx = path.find_last_of("/\\");
  return (idx == std::string_view::npos) ? path : path.substr(idx + 1);
}
}  // namespace detail

template <typename... Args>
struct log_loc_str {
  klib::format_string<Args...> fmt;
  std::string_view file;
  std::uint_least32_t line;

  template <std::size_t N>
  consteval log_loc_str(const char (&s)[N],
                        const std::source_location l = std::source_location::current()) noexcept
      : fmt(s), file(detail::basename(l.file_name())), line(l.line()) {}
};

void initialize(const drivers::uart::SerialPort& port) noexcept;

void write_console(std::string_view msg, bool urgent = false) noexcept;

namespace detail {
// Every line starts with its level.
template <Level Lvl>
constexpr void begin_line(klib::StringBuffer& buf) noexcept {
  constexpr LogStyle style = get_level_style(Lvl);
  constexpr std::string_view name = level_name(Lvl);
  klib::format_to(buf, "[{}] ", klib::styled(name, style.f, style.b, style.s));
}

// Every line ends in a newline, one that was cut short included: its last character gives way,
// or the next line would carry on from it on the console. Then it goes out in one piece.
template <Level Lvl = Level::Info>
inline void end_line(klib::StringBuffer& buf) noexcept {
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

  write_console(buf.view(), Lvl == Level::Fatal);
}
}  // namespace detail

template <Level Lvl, typename... Args>
void log(const log_loc_str<std::type_identity_t<Args>...> fmt, Args&&... args) noexcept {
  if constexpr (Lvl >= ACTIVE_LOG_LEVEL) {
    char local_buffer[detail::LINE_BUFFER_SIZE];
    klib::StringBuffer buf(local_buffer);

    detail::begin_line<Lvl>(buf);
    klib::format_to(buf, "{}:{} | ", klib::dyn(fmt.file, detail::FILE_WIDTH),
                    klib::dyn(fmt.line, detail::LINE_WIDTH));
    klib::format_to(buf, fmt.fmt, std::forward<Args>(args)...);
    detail::end_line<Lvl>(buf);
  }
}

template <Level Lvl, typename... Args>
void log_from(const std::string_view origin,
              const klib::format_string<std::type_identity_t<Args>...> fmt,
              Args&&... args) noexcept {
  if constexpr (Lvl >= ACTIVE_LOG_LEVEL) {
    char local_buffer[detail::LINE_BUFFER_SIZE];
    klib::StringBuffer buf(local_buffer);

    detail::begin_line<Lvl>(buf);
    klib::format_to(buf, "{} | ", klib::dyn(origin, detail::ORIGIN_WIDTH));
    klib::format_to(buf, fmt, std::forward<Args>(args)...);
    detail::end_line<Lvl>(buf);
  }
}

template <typename... Args>
void info_from(const std::string_view origin,
               const klib::format_string<std::type_identity_t<Args>...> fmt,
               Args&&... args) noexcept {
  log_from<Level::Info>(origin, fmt, std::forward<Args>(args)...);
}

template <typename... Args>
void trace(const log_loc_str<std::type_identity_t<Args>...> fmt, Args&&... args) noexcept {
  log<Level::Trace>(fmt, std::forward<Args>(args)...);
}

template <typename... Args>
void debug(const log_loc_str<std::type_identity_t<Args>...> fmt, Args&&... args) noexcept {
  log<Level::Debug>(fmt, std::forward<Args>(args)...);
}

template <typename... Args>
void info(const log_loc_str<std::type_identity_t<Args>...> fmt, Args&&... args) noexcept {
  log<Level::Info>(fmt, std::forward<Args>(args)...);
}

template <typename... Args>
void warn(const log_loc_str<std::type_identity_t<Args>...> fmt, Args&&... args) noexcept {
  log<Level::Warn>(fmt, std::forward<Args>(args)...);
}

template <typename... Args>
[[gnu::cold]] void error(const log_loc_str<std::type_identity_t<Args>...> fmt,
                         Args&&... args) noexcept {
  log<Level::Error>(fmt, std::forward<Args>(args)...);
}

template <typename... Args>
[[noreturn, gnu::cold]] void fatal(const log_loc_str<std::type_identity_t<Args>...> fmt,
                                   Args&&... args) noexcept {
  log<Level::Fatal>(fmt, std::forward<Args>(args)...);
  hw::panic_halt();
}
}  // namespace kernel::utils::logger