module;

#include <malloc.h>

#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>

module erebus.rt;

import std;
import erebus.sys;

namespace {
struct SyncEntry {
  std::mutex mu{};
  std::condition_variable cv{};
  bool locked{false};
  std::uint64_t waiters{0};
};

std::mutex& sync_table_mu() noexcept {
  static auto* m = new std::mutex{};
  return *m;
}

std::unordered_map<const void*, SyncEntry*>& sync_table() noexcept {
  static auto* t = new std::unordered_map<const void*, SyncEntry*>{};
  return *t;
}

SyncEntry* get_sync(const void* key) noexcept {
  std::lock_guard lock{sync_table_mu()};
  auto& t = sync_table();
  auto it = t.find(key);
  if (it != t.end()) {
    return it->second;
  }

  auto* e = new SyncEntry{};
  t.emplace(key, e);
  return e;
}
}  // namespace

namespace user::rt {
namespace tls {
struct Tcb {
  std::thread worker{};
  Thread::Entry entry{nullptr};
  void* context{nullptr};
};
}  // namespace tls

void exit(int status) noexcept { std::_Exit(status); }
void abort() noexcept { std::abort(); }
std::uint64_t start_argument() noexcept { return 0; }
const sys::BootInfo* boot_info() noexcept { return nullptr; }

namespace heap {
void* alloc(std::size_t size) noexcept { return std::malloc(size == 0 ? 1 : size); }

void* alloc_aligned(std::size_t alignment, std::size_t size) noexcept {
  if (alignment <= alignof(std::max_align_t)) {
    return std::malloc(size == 0 ? 1 : size);
  }

  // C/C++ aligned_alloc requires size to be an exact multiple of alignment.
  std::size_t actual = size == 0 ? alignment : ((size + alignment - 1) & ~(alignment - 1));
  return std::aligned_alloc(alignment, actual);
}

void* calloc(std::size_t count, std::size_t size) noexcept { return std::calloc(count, size); }
void* realloc(void* ptr, std::size_t new_size) noexcept { return std::realloc(ptr, new_size); }
void free(void* ptr) noexcept { std::free(ptr); }
std::size_t usable_size(const void* ptr) noexcept {
  return ptr == nullptr ? 0 : malloc_usable_size(const_cast<void*>(ptr));
}

void on_thread_exit() noexcept {}
void purge() noexcept {}
Stats stats() noexcept { return {}; }
}  // namespace heap

void SpinLock::lock_slow() noexcept {
  while (m_locked.exchange(true, std::memory_order_acquire)) {
    std::this_thread::yield();
  }
}

void Mutex::lock_slow() noexcept {
  SyncEntry* e = get_sync(this);
  std::unique_lock lock{e->mu};
  e->cv.wait(lock, [this] {
    std::uint32_t expected = 0;
    return m_state.compare_exchange_strong(expected, LOCKED | CONTENDED, std::memory_order_acquire,
                                           std::memory_order_relaxed);
  });
}

void Mutex::unlock_slow() noexcept {
  SyncEntry* e = get_sync(this);
  {
    std::lock_guard lock{e->mu};
    m_state.store(0, std::memory_order_release);
  }

  e->cv.notify_one();
}

void CondVar::wait(Mutex& mutex) noexcept {
  SyncEntry* e = get_sync(this);
  std::unique_lock lock{e->mu};
  ++e->waiters;
  mutex.unlock();
  e->cv.wait(lock);
  --e->waiters;
  lock.unlock();
  mutex.lock();
}

void CondVar::notify_one() noexcept {
  SyncEntry* e = get_sync(this);
  std::lock_guard lock{e->mu};
  e->cv.notify_one();
}

void CondVar::notify_all() noexcept {
  SyncEntry* e = get_sync(this);
  std::lock_guard lock{e->mu};
  e->cv.notify_all();
}

void Semaphore::acquire_slow() noexcept {
  LockGuard guard{m_mutex};
  m_state.fetch_add(WAITER_ONE, std::memory_order_seq_cst);
  while (!try_acquire()) {
    m_cv.wait(m_mutex);
  }

  m_state.fetch_sub(WAITER_ONE, std::memory_order_relaxed);
}

void Semaphore::release_wake(std::uint32_t count) noexcept {
  LockGuard guard{m_mutex};
  if (count == 1) {
    m_cv.notify_one();
  } else {
    m_cv.notify_all();
  }
}

Thread::Thread(Thread&& other) noexcept : m_tcb(std::exchange(other.m_tcb, nullptr)) {}

Thread& Thread::operator=(Thread&& other) noexcept {
  if (this != &other) {
    if (m_tcb != nullptr) {
      (void)join();
    }

    m_tcb = std::exchange(other.m_tcb, nullptr);
  }

  return *this;
}

Thread::~Thread() noexcept {
  if (m_tcb != nullptr) {
    if (m_tcb->worker.joinable()) {
      m_tcb->worker.join();
    }

    delete m_tcb;
    m_tcb = nullptr;
  }
}

sys::Result<Thread> Thread::spawn(std::string_view, Entry entry, void* context) noexcept {
  if (entry == nullptr) {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  auto* tcb = new tls::Tcb{};
  tcb->entry = entry;
  tcb->context = context;
  tcb->worker = std::thread([tcb] { tcb->entry(tcb->context); });
  return Thread{tcb};
}

sys::CapId Thread::cap() const noexcept { return sys::NULL_CAP; }

sys::Result<void> Thread::join() noexcept {
  if (m_tcb == nullptr) {
    return {};
  }

  if (m_tcb->worker.joinable()) {
    m_tcb->worker.join();
  }

  delete m_tcb;
  m_tcb = nullptr;
  return {};
}

namespace log {
void Logger::set_min_level(Level level) noexcept { m_min_level = level; }
Level Logger::min_level() const noexcept { return m_min_level; }
void Logger::set_tag(std::string_view tag) noexcept {
  m_tag_len = std::min(tag.size(), MAX_TAG_LEN);
  if (m_tag_len > 0) {
    std::memcpy(m_tag.data(), tag.data(), m_tag_len);
  }
}

void Logger::set_debug_only(bool debug_only) noexcept { m_debug_only = debug_only; }
bool Logger::is_debug_only() const noexcept { return m_debug_only; }
void Logger::set_registry(sys::CapId registry_ep) noexcept { m_registry_ep = registry_ep; }
void Logger::set_retry_interval(std::uint64_t interval_ns) noexcept {
  m_retry_interval_ns = interval_ns;
}

void Logger::set_framebuffer(sys::CapId fb_ep, bool owns) noexcept {
  detach_framebuffer();
  m_fb_ep = fb_ep;
  m_owns_fb_ep = owns;
}

void Logger::detach_framebuffer() noexcept {
  if (m_owns_fb_ep && !m_fb_ep.is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, m_fb_ep);
  }

  m_fb_ep = sys::NULL_CAP;
  m_owns_fb_ep = false;
}

bool Logger::try_connect_fb() noexcept { return false; }
bool Logger::fb_connected() const noexcept { return false; }
Sink Logger::write(std::string_view) noexcept { return Sink::Debug; }
Sink Logger::write_leveled(Level, std::string_view, std::uint_least32_t,
                           std::string_view) noexcept {
  return Sink::Debug;
}

bool Logger::try_probe_fb_locked(bool) noexcept { return false; }
void Logger::wait_fb_idle_locked() noexcept {}
void Logger::drop_fb_locked() noexcept {}

Logger& default_logger() noexcept {
  static auto* logger = new Logger{};
  return *logger;
}
}  // namespace log
}  // namespace user::rt
