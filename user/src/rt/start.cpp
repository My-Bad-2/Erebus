#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>

#include "rt/runtime.hpp"
#include "sys/syscalls.hpp"
#include "tls.hpp"

extern "C" {
using Hook = void (*)();

[[gnu::visibility("hidden")]] extern const Hook __preinit_array_start[];
[[gnu::visibility("hidden")]] extern const Hook __preinit_array_end[];
[[gnu::visibility("hidden")]] extern const Hook __init_array_start[];
[[gnu::visibility("hidden")]] extern const Hook __init_array_end[];
[[gnu::visibility("hidden")]] extern const Hook __fini_array_start[];
[[gnu::visibility("hidden")]] extern const Hook __fini_array_end[];
}

namespace user::rt {
namespace {
constexpr std::size_t MAX_EXIT_HANDLERS = 64;
constexpr sys::ThreadId NO_EXIT_OWNER = ~sys::ThreadId{0};

class ExitLock {
  std::atomic<bool> m_locked{false};

 public:
  void lock() noexcept {
    while (m_locked.exchange(true, std::memory_order_acquire)) {
      while (m_locked.load(std::memory_order_relaxed)) {
        sys::thread::yield();
      }
    }
  }

  void unlock() noexcept { m_locked.store(false, std::memory_order_release); }
};

ExitLock g_exit_lock;
std::array<Hook, MAX_EXIT_HANDLERS> g_exit_handlers{};
std::size_t g_exit_handler_count = 0;
std::atomic g_exit_owner_tid{NO_EXIT_OWNER};
std::uint64_t g_start_argument = 0;

void run_hooks(const Hook* const first, const Hook* const last) noexcept {
  for (const Hook* hook = first; hook != last; ++hook) {
    (*hook)();
  }
}
}  // namespace

void exit(const int status) noexcept {
  const sys::ThreadId self = sys::thread::id();
  sys::ThreadId expected = NO_EXIT_OWNER;
  if (!g_exit_owner_tid.compare_exchange_strong(expected, self, std::memory_order_acq_rel,
                                                std::memory_order_acquire)) {
    if (expected != self) {
      for (;;) {
        sys::thread::yield();
      }
    }
  } else {
    for (;;) {
      Hook handler = nullptr;
      g_exit_lock.lock();
      if (g_exit_handler_count > 0) {
        handler = g_exit_handlers[--g_exit_handler_count];
      }
      g_exit_lock.unlock();
      if (handler == nullptr) {
        break;
      }
      handler();
    }

    for (const Hook* hook = __fini_array_end; hook != __fini_array_start;) {
      (*--hook)();
    }
  }

  for (;;) {
    (void)sys::proc::exit(status);
    __builtin_trap();
  }
}

void abort() noexcept {
  for (;;) {
    (void)sys::proc::exit(EXIT_ABORTED);
    __builtin_trap();
  }
}

std::uint64_t start_argument() noexcept { return g_start_argument; }

const sys::BootInfo* boot_info() noexcept {
  if (g_start_argument == 0 || g_start_argument % alignof(sys::BootInfo) != 0) {
    return nullptr;
  }

  const auto* info = reinterpret_cast<const sys::BootInfo*>(g_start_argument);
  if (info->magic != sys::BootInfo::MAGIC || info->version != sys::BootInfo::VERSION ||
      info->size < sizeof(sys::BootInfo)) {
    return nullptr;
  }

  // The pieces are where it says, and inside what it covers.
  const std::uint64_t offset = info->pci_config_offset;
  const std::uint64_t bytes = info->pci_config_count * sizeof(sys::BootInfo::PciConfig);
  if (offset < sizeof(sys::BootInfo) || offset % alignof(sys::BootInfo::PciConfig) != 0 ||
      offset + bytes > info->size) {
    return nullptr;
  }

  return info;
}
}  // namespace user::rt

extern "C" {
int atexit(void (*const handler)()) noexcept {
  if (handler == nullptr) [[unlikely]] {
    return -1;
  }

  using user::rt::g_exit_handler_count;
  using user::rt::g_exit_handlers;
  using user::rt::g_exit_lock;
  using user::rt::MAX_EXIT_HANDLERS;

  g_exit_lock.lock();
  if (g_exit_handler_count >= MAX_EXIT_HANDLERS) [[unlikely]] {
    g_exit_lock.unlock();
    return -1;
  }

  g_exit_handlers[g_exit_handler_count++] = handler;
  g_exit_lock.unlock();
  return 0;
}

[[noreturn, gnu::section(".text._start")]] void _start(const std::uint64_t argument) noexcept {
  using namespace user;
  rt::g_start_argument = argument;

  const auto tcb = rt::tls::create();
  const auto ready =
      tcb.and_then([](rt::tls::Tcb* block) { return rt::tls::install(block); }).and_then([] {
        return sys::ipc::init_default_buffer().transform([](sys::IpcBuffer*) {});
      });

  if (!ready) [[unlikely]] {
    sys::debug::print("rt: cannot set up the first thread: {}", sys::to_string(ready.error()));
    for (;;) {
      (void)sys::proc::exit(rt::EXIT_NO_RUNTIME);
      __builtin_trap();
    }
  }

  rt::run_hooks(__preinit_array_start, __preinit_array_end);
  rt::run_hooks(__init_array_start, __init_array_end);
  rt::exit(user::main());
}
}
