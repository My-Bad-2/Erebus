#pragma once

#include <format/kformat.hpp>
#include <format/log.hpp>
#include <utility>

#include "hal/hal.hpp"
#include "utils/locks/locks.hpp"

namespace kernel::drivers::uart {
class SerialPort;
}

namespace kernel::utils::logger {
using Level = klib::log::Level;
constexpr auto ACTIVE_LOG_LEVEL = Level::Trace;

void initialize(const drivers::uart::SerialPort& port) noexcept;

void write_console(std::string_view msg, bool urgent = false) noexcept;

namespace detail {
// Every line ends in a newline, one that was cut short included: its last character gives way,
// or the next line would carry on from it on the console. Then it goes out in one piece.
template <Level Lvl = Level::Info>
inline void end_line(klib::StringBuffer& buf) noexcept {
  klib::log::ensure_newline(buf);
  write_console(buf.view(), Lvl == Level::Fatal);
}
}  // namespace detail

template <Level Lvl, typename... Args>
void log(const klib::log::LocStr<std::type_identity_t<Args>...>& fmt, Args&&... args) noexcept {
  if constexpr (Lvl >= ACTIVE_LOG_LEVEL) {
    char local_buffer[klib::log::LINE_BUFFER_SIZE];
    klib::StringBuffer buf(local_buffer);

    klib::log::begin_line<Lvl>(buf);
    klib::format_to(buf, "{}:{} | ", klib::dyn(fmt.file, klib::log::FILE_WIDTH),
                    klib::dyn(fmt.line, klib::log::LINE_WIDTH));
    klib::format_to(buf, fmt.fmt, std::forward<Args>(args)...);
    detail::end_line<Lvl>(buf);
  }
}

template <Level Lvl, typename... Args>
void log_from(std::string_view origin, klib::format_string<std::type_identity_t<Args>...> fmt,
              Args&&... args) noexcept {
  if constexpr (Lvl >= ACTIVE_LOG_LEVEL) {
    char local_buffer[klib::log::LINE_BUFFER_SIZE];
    klib::StringBuffer buf(local_buffer);

    klib::log::begin_line<Lvl>(buf);
    klib::format_to(buf, "{} | ", klib::dyn(origin, klib::log::ORIGIN_WIDTH));
    klib::format_to(buf, fmt, std::forward<Args>(args)...);
    detail::end_line<Lvl>(buf);
  }
}

template <typename... Args>
void info_from(std::string_view origin, klib::format_string<std::type_identity_t<Args>...> fmt,
               Args&&... args) noexcept {
  log_from<Level::Info>(origin, fmt, std::forward<Args>(args)...);
}

template <typename... Args>
void trace(const klib::log::LocStr<std::type_identity_t<Args>...>& fmt, Args&&... args) noexcept {
  log<Level::Trace>(fmt, std::forward<Args>(args)...);
}

template <typename... Args>
void debug(const klib::log::LocStr<std::type_identity_t<Args>...>& fmt, Args&&... args) noexcept {
  log<Level::Debug>(fmt, std::forward<Args>(args)...);
}

template <typename... Args>
void info(const klib::log::LocStr<std::type_identity_t<Args>...>& fmt, Args&&... args) noexcept {
  log<Level::Info>(fmt, std::forward<Args>(args)...);
}

template <typename... Args>
void warn(const klib::log::LocStr<std::type_identity_t<Args>...>& fmt, Args&&... args) noexcept {
  log<Level::Warn>(fmt, std::forward<Args>(args)...);
}

template <typename... Args>
[[gnu::cold]] void error(const klib::log::LocStr<std::type_identity_t<Args>...>& fmt,
                         Args&&... args) noexcept {
  log<Level::Error>(fmt, std::forward<Args>(args)...);
}

template <typename... Args>
[[noreturn, gnu::cold]] void fatal(const klib::log::LocStr<std::type_identity_t<Args>...>& fmt,
                                   Args&&... args) noexcept {
  log<Level::Fatal>(fmt, std::forward<Args>(args)...);
  hw::panic_halt();
}
}  // namespace kernel::utils::logger
