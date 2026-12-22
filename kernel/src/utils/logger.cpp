module erebus.kernel;

import :base;
import std;
import :hal_core;
import :hal_cpu_io;
import :hal_drivers;
import :hal_patch_irq;
import :percpu;
import :sched_core;
import :thread;
import :vm;

namespace kernel::utils::logger {
namespace {
std::optional<drivers::uart::SerialPort> console;
TicketSpinlock console_lock;

class [[nodiscard]] ConsoleGuard {
  hw::RFlags m_flags;
  bool m_locked{false};

 public:
  explicit ConsoleGuard(bool urgent = false) noexcept : m_flags(hw::irq::save()) {
    if (!urgent) {
      console_lock.lock();
      m_locked = true;
      return;
    }

    for (std::uint32_t i = 0; i < 1'000'000; ++i) {
      if (console_lock.try_lock()) {
        m_locked = true;
        return;
      }

      hw::pause();
    }
  }

  ~ConsoleGuard() noexcept {
    if (m_locked) {
      console_lock.unlock();
    }
    hw::irq::restore(m_flags);
  }

  ConsoleGuard(const ConsoleGuard&) = delete;
  ConsoleGuard& operator=(const ConsoleGuard&) = delete;
};

bool console_probed = false;

void ensure_console_init() noexcept {
  if (console_probed) [[likely]] {
    return;
  }

  console_probed = true;
  drivers::uart::SerialPort com1(hw::IoResource(hw::IoType::PMIO, 0x3f8, 1));
  if (com1.initialize(115200)) {
    console.emplace(com1);
    console->append("\x1b[2J");  // Clear screen on host (can be safely removed)
  }
}
}  // namespace

void initialize(const drivers::uart::SerialPort& port) noexcept {
  ConsoleGuard guard;

  // Whatever COM1 still has queued may be cut off once nobody writes to it; let it drain.
  if (console) {
    console->flush();
  }

  console_probed = true;
  console.emplace(port);
  console->append("[CONSOLE] Switched to the ACPI SPCR console.\n");
}

namespace detail {
void begin_stream(bool urgent, StreamState& state) noexcept {
  state.flags = hw::irq::save();
  if (!urgent) {
    console_lock.lock();
    state.locked = true;
    return;
  }

  for (std::uint32_t i = 0; i < 1'000'000; ++i) {
    if (console_lock.try_lock()) {
      state.locked = true;
      return;
    }

    hw::pause();
  }

  state.locked = false;
}

void write_stream(std::string_view msg) noexcept {
  ensure_console_init();

  if (console) {
    console->append(msg);
  }
}

void end_stream(StreamState& state) noexcept {
  if (state.locked) {
    console_lock.unlock();
    state.locked = false;
  }

  hw::irq::restore(state.flags);
}
}  // namespace detail

void write_console(std::string_view msg, bool urgent) noexcept {
  ConsoleGuard guard{urgent};
  ensure_console_init();

  if (console) {
    console->append(msg);
  }
}
}  // namespace kernel::utils::logger
