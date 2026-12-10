#include <algorithm>
#include <array>
#include <chrono.hpp>
#include <string_view>

#include "drivers/clock.hpp"
#include "hal/hal.hpp"
#include "hal/smp/percpu.hpp"
#include "hal/user.hpp"
#include "handlers.hpp"
#include "proc/process.hpp"
#include "sched/sleep.hpp"
#include "sched/thread.hpp"
#include "utils/logger.hpp"

namespace kernel::core::syscall::handlers {
namespace {
constexpr std::size_t MAX_LOG_BYTES = 512;
constexpr std::uint64_t SLEEP_ABSOLUTE = 1u << 0;

void sanitize_printable(const std::span<char> text) noexcept {
  std::ranges::replace_if(
      text, [](const char c) { return c != '\t' && (c < 0x20 || c > 0x7E); }, '?');
}

// FS and GS bases live in the saved state and, while the thread runs, in the CPU, where user
// code may change them (CR4.FSGSBASE). No switch may come between updating the two.
class [[nodiscard]] NoPreemption {
 public:
  NoPreemption() noexcept { hw::percpu::preempt_disable(); }
  ~NoPreemption() noexcept { hw::percpu::preempt_enable(); }

  NoPreemption(const NoPreemption&) = delete;
  NoPreemption& operator=(const NoPreemption&) = delete;
};

// 0, or an address user code could use. The CPU would raise #GP for one that is not canonical,
// and in the kernel, which is where the base is loaded.
[[nodiscard]] bool is_valid_base(const std::uint64_t base) noexcept {
  return base == 0 || hw::user::is_user_address(memory::VirtualAddress{base});
}
}  // namespace

std::int64_t time_now(const Frame&) noexcept {
  return static_cast<std::int64_t>(drivers::SystemClock::now().raw_ns());
}

std::int64_t time_sleep(const Frame& frame) noexcept {
  const std::uint64_t flags = frame.arg<2>();
  if ((flags & ~SLEEP_ABSOLUTE) != 0) [[unlikely]] {
    return encode_error(Error::InvalidFlags);
  }

  const klib::Duration slack = nanoseconds(frame.arg<1>());
  constexpr auto mode = sched::SleepMode::Killable;
  const bool finished = (flags & SLEEP_ABSOLUTE) != 0
                            ? sched::sleep_until(klib::TimePoint{frame.arg<0>()}, slack, mode)
                            : sched::sleep_for(nanoseconds(frame.arg<0>()), slack, mode);
  return finished ? 0 : encode_error(Error::WouldBlock);
}

std::int64_t arch_set_fs_base(const Frame& frame) noexcept {
  const std::uint64_t base = frame.arg<0>();
  if (!is_valid_base(base)) [[unlikely]] {
    return encode_error(Error::InvalidArgument);
  }

  const NoPreemption no_preemption;
  sched::current()->arch_state().fs_base = base;
  hw::write::fs_base(base);
  hw::percpu::self()->fs_base = base;
  return 0;
}

std::int64_t arch_get_fs_base(const Frame& frame) noexcept {
  const NoPreemption no_preemption;
  const std::uint64_t base =
      hw::user::can_change_bases() ? hw::read::fs_base() : sched::current()->arch_state().fs_base;
  frame.set_second_result(base);
  return 0;
}

std::int64_t arch_set_gs_base(const Frame& frame) noexcept {
  const std::uint64_t base = frame.arg<0>();
  if (!is_valid_base(base)) [[unlikely]] {
    return encode_error(Error::InvalidArgument);
  }

  const NoPreemption no_preemption;
  sched::current()->arch_state().user_gs_base = base;
  hw::user::write_gs_base(base);
  hw::percpu::self()->user_gs_base = base;
  return 0;
}

std::int64_t arch_get_gs_base(const Frame& frame) noexcept {
  const NoPreemption no_preemption;
  const std::uint64_t base = hw::user::can_change_bases()
                                 ? hw::user::read_gs_base()
                                 : sched::current()->arch_state().user_gs_base;
  frame.set_second_result(base);
  return 0;
}

std::int64_t arch_enable_amx(const Frame&) noexcept {
  return to_rax(sched::current()->request_amx_context());
}

std::int64_t debug_log(const Frame& frame) noexcept {
  std::array<char, MAX_LOG_BYTES> buffer{};
  const auto copied = copy_string_from_user(frame.address<0>(), frame.arg<1>(), buffer);
  if (!copied) [[unlikely]] {
    return encode_error(copied.error());
  }

  std::string_view line = *copied;
  if (line.ends_with('\n')) {
    line.remove_suffix(1);
  }

  const std::span<char> text = std::span{buffer}.first(line.size());
  sanitize_printable(text);

  const proc::Process* process = proc::current_process();
  std::array<char, proc::Process::MAX_NAME_LEN> safe_name{};
  std::string_view name_view = "?";
  if (process != nullptr) {
    const std::string_view raw_name = process->name();
    const std::size_t n = std::min(raw_name.size(), safe_name.size());
    std::copy_n(raw_name.data(), n, safe_name.data());
    sanitize_printable(std::span{safe_name}.first(n));
    name_view = std::string_view{safe_name.data(), n};
  }

  std::array<char, proc::Process::MAX_NAME_LEN + 16> origin{};
  const std::size_t origin_length = klib::kprint(origin.data(), origin.size(), "[{}:{}]", name_view,
                                                 process != nullptr ? process->pid() : 0u);

  utils::logger::info_from(
      std::string_view{origin.data(), std::min(origin_length, origin.size() - 1)}, "{}",
      std::string_view{text.data(), text.size()});
  return 0;
}
}  // namespace kernel::core::syscall::handlers
