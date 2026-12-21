module;

#include <macros/ktest.hpp>

module erebus.ktest;

import std;
import erebus.rt;
import erebus.sys;

// The platform hooks in the user test image: threads instead of CPUs, yielding instead of spinning.
namespace ktest {
namespace {
class SpinLock {
  std::atomic<bool> m_locked{false};

 public:
  void lock() noexcept {
    while (m_locked.exchange(true, std::memory_order_acquire)) {
      while (m_locked.load(std::memory_order_relaxed)) {
        user::sys::thread::yield();
      }
    }
  }

  void unlock() noexcept { m_locked.store(false, std::memory_order_release); }
};

class Barrier {
  SpinLock m_lock;
  std::uint32_t m_active = 0;
  std::uint32_t m_arrived = 0;
  std::atomic<std::uint64_t> m_generation{0};

  void release() noexcept {
    m_arrived = 0;
    m_generation.fetch_add(1, std::memory_order_release);
  }

 public:
  void reset(std::uint32_t participants) noexcept {
    m_lock.lock();
    m_active = participants;
    m_arrived = 0;
    m_lock.unlock();
  }

  void arrive() noexcept {
    m_lock.lock();
    std::uint64_t generation = m_generation.load(std::memory_order_relaxed);
    if (++m_arrived == m_active) {
      release();
      m_lock.unlock();
      return;
    }
    m_lock.unlock();

    while (m_generation.load(std::memory_order_acquire) == generation) {
      user::sys::thread::yield();
    }
  }

  void leave() noexcept {
    m_lock.lock();
    --m_active;
    if (m_arrived != 0 && m_arrived == m_active) {
      release();
    }
    m_lock.unlock();
  }
};

constinit Barrier g_barrier;
constinit std::uint32_t g_participants = 1;
constinit thread_local std::uint32_t t_participant = 0;

struct Share {
  const detail::TestCase* test;
  std::uint32_t index;
};

void participate(void* context) noexcept {
  const auto& share = *static_cast<const Share*>(context);
  t_participant = share.index;
  share.test->body(share.index);
  g_barrier.leave();
}
}  // namespace

std::uint32_t cpu_count() noexcept { return g_participants; }

void sync_cpus() noexcept {
  if (g_participants > 1) {
    g_barrier.arrive();
  }
}

namespace platform {
std::string_view name() noexcept { return "utest"; }

std::string_view participant_kind() noexcept { return "thread"; }

std::uint32_t participant() noexcept { return t_participant; }

// DebugLog makes a line of it on the kernel's console, newline and all.
void write(std::string_view line) noexcept { (void)user::sys::debug::log(line); }

std::uint64_t now_ns() noexcept { return user::sys::time::now(); }

void run_everywhere(const detail::TestCase& test) noexcept {
  std::uint32_t participants =
      std::clamp(user::sys::thread::cpu_count(), 1u, MAX_USER_PARTICIPANTS);
  g_participants = participants;
  g_barrier.reset(participants);

  std::array<Share, MAX_USER_PARTICIPANTS> shares{};
  std::array<user::rt::Thread, MAX_USER_PARTICIPANTS> threads{};
  for (std::uint32_t index = 1; index < participants; ++index) {
    shares[index] = Share{.test = &test, .index = index};
    auto thread = user::rt::Thread::spawn("utest", &participate, &shares[index]);
    if (!thread) [[unlikely]] {
      detail::fail_with(KTEST_HERE, "cannot start participant {}: {}", index,
                        user::sys::to_string(thread.error()));
      g_barrier.leave();
      continue;
    }

    threads[index] = std::move(*thread);
  }

  t_participant = 0;
  test.body(0);
  g_barrier.leave();

  for (user::rt::Thread& thread : threads) {
    if (thread.joinable()) {
      if (auto joined = thread.join(); !joined) [[unlikely]] {
        detail::fail_with(KTEST_HERE, "a participant could not run: {}",
                          user::sys::to_string(joined.error()));
      }
    }
  }

  g_participants = 1;
}
}  // namespace platform
}  // namespace ktest
