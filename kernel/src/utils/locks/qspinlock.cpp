#include <bitfield.hpp>

#include "hal/smp/percpu.hpp"
#include "hal/smp/smp.hpp"
#include "utils/assert.hpp"
#include "utils/locks/locks.hpp"

namespace kernel::utils {
namespace {
// Lock word: locked byte (bits 0-7), pending (8), tail node index (9-10), tail CPU + 1 (11-31).
struct QSpinlockWord {
  std::uint32_t m_data{0};

  constexpr QSpinlockWord() noexcept = default;
  explicit constexpr QSpinlockWord(const std::uint32_t raw) noexcept : m_data(raw) {}

  BF_RW(std::uint8_t, locked, 0, 8)
  BF_BIT_RW(pending, 8)
  BF_RW(std::uint32_t, tail_idx, 9, 2)
  BF_RW(std::uint32_t, tail_cpu_plus_one, 11, 21)

  [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return m_data; }
  [[nodiscard]] constexpr bool is_locked() const noexcept { return get_locked() != 0; }
  [[nodiscard]] constexpr bool has_tail() const noexcept { return get_tail_cpu_plus_one() != 0; }
  [[nodiscard]] constexpr bool has_waiters() const noexcept { return get_pending() || has_tail(); }
  [[nodiscard]] constexpr bool locked_or_pending() const noexcept {
    return is_locked() || get_pending();
  }
};

constexpr std::uint32_t LOCKED_VAL = QSpinlockWord{}.with_locked(1).raw();
constexpr std::uint32_t PENDING_VAL = QSpinlockWord{}.with_pending().raw();
constexpr std::uint32_t LOCKED_PENDING_MASK =
    QSpinlockWord{}.with_locked(0xFF).with_pending().raw();
constexpr std::uint32_t TAIL_MASK = ~LOCKED_PENDING_MASK;

static_assert(hw::smp::MAX_CPUS <= QSpinlock::MAX_CPUS, "the tail cannot name every CPU");
static_assert(QSpinlock::MAX_CPUS ==
              QSpinlockWord{}.with_tail_cpu_plus_one(0xFFFF'FFFFu).get_tail_cpu_plus_one());
static_assert(QSpinlock::MAX_NESTING <= 4, "the tail has two bits for the node index");

constexpr std::uint32_t PENDING_LOOPS = 512;

[[nodiscard]] constexpr std::uint32_t encode_tail(const std::uint32_t cpu,
                                                  const std::uint32_t idx) noexcept {
  return QSpinlockWord{}.with_tail_cpu_plus_one(cpu + 1u).with_tail_idx(idx).raw();
}

[[nodiscard]] McsNode* decode_tail(const std::uint32_t raw) noexcept {
  const QSpinlockWord word{raw};
  return &hw::percpu::cpu_area(word.get_tail_cpu_plus_one() - 1u)->qnodes[word.get_tail_idx()];
}

// Waits until `done(value)` holds for the word and returns that value.
template <typename Pred>
  requires requires(Pred& p, std::uint32_t v) {
    { p(v) } -> std::convertible_to<bool>;
  }
[[nodiscard]] std::uint32_t wait_until(std::atomic<std::uint32_t>& word, Pred&& done,
                                       const std::memory_order order) noexcept {
  std::uint32_t val = word.load(order);
  while (!done(val)) {
    detail::wait_monitor(&word, val);
    val = word.load(order);
  }

  return val;
}
}  // namespace

bool QSpinlock::try_lock() noexcept {
  std::uint32_t val = m_val.load(std::memory_order_relaxed);
  return val == 0 && m_val.compare_exchange_strong(val, LOCKED_VAL, std::memory_order_acquire,
                                                   std::memory_order_relaxed);
}

void QSpinlock::lock() noexcept {
  std::uint32_t val = 0;
  if (m_val.compare_exchange_strong(val, LOCKED_VAL, std::memory_order_acquire,
                                    std::memory_order_relaxed)) [[likely]] {
    return;
  }

  slow_path_lock(val);
}

void QSpinlock::unlock() noexcept {
  // Nobody but the holder touches the locked byte, so this cannot disturb the other fields.
  m_val.fetch_sub(LOCKED_VAL, std::memory_order_release);
}

void QSpinlock::slow_path_lock(std::uint32_t val) noexcept {
  // Pending set but no owner means a waiter is in the middle of taking the lock. Give it a
  // moment instead of queueing behind a lock that is about to change hands anyway.
  if (val == PENDING_VAL) {
    for (std::uint32_t loops = PENDING_LOOPS; val == PENDING_VAL && loops > 0; --loops) {
      hw::pause();
      val = m_val.load(std::memory_order_relaxed);
    }
  }

  // With only an owner and nobody waiting, try to become the pending waiter. It spins on the
  // lock word directly, which saves the queue node round trip for the common two-CPU case.
  if (!QSpinlockWord{val}.has_waiters()) {
    const QSpinlockWord prev{m_val.fetch_or(PENDING_VAL, std::memory_order_acquire)};

    if (!prev.has_waiters()) {
      if (prev.is_locked()) {
        (void)wait_until(
            m_val, [](const std::uint32_t v) { return !QSpinlockWord{v}.is_locked(); },
            std::memory_order_acquire);
      }

      // pending=1, locked=0 -> pending=0, locked=1 in one step. Nothing else can set the
      // locked byte while pending is set, and the tail may change concurrently, hence an add.
      m_val.fetch_add(LOCKED_VAL - PENDING_VAL, std::memory_order_relaxed);
      return;
    }

    // Lost the race to someone else. Take our pending bit back, if it was ours, and queue.
    if (!prev.get_pending()) {
      m_val.fetch_and(~PENDING_VAL, std::memory_order_relaxed);
    }
  }

  queue_and_lock();
}

void QSpinlock::queue_and_lock() noexcept {
  KASSERT(!hw::percpu::can_sleep());
  hw::PerCpu* self = hw::percpu::self();
  McsNode* nodes = self->qnodes.data();

  // Only accessed on this CPU; an IRQ may nest and restore count before returning.
  const std::uint32_t idx = nodes[0].count.load(std::memory_order_relaxed);
  nodes[0].count.store(idx + 1u, std::memory_order_relaxed);
  std::atomic_signal_fence(std::memory_order_seq_cst);

  const auto release_node = [&] {
    std::atomic_signal_fence(std::memory_order_seq_cst);
    nodes[0].count.store(idx, std::memory_order_relaxed);
  };

  if (idx >= MAX_NESTING) [[unlikely]] {
    // Nested deeper than we have nodes for. Rare enough that plain spinning will do.
    while (!try_lock()) {
      hw::pause();
    }

    release_node();
    return;
  }

  McsNode* node = &nodes[idx];
  const std::uint32_t tail = encode_tail(hw::percpu::id(), idx);

  node->locked.store(0, std::memory_order_relaxed);
  node->next.store(nullptr, std::memory_order_relaxed);

  // The lock may have become free while we were getting here.
  if (try_lock()) {
    release_node();
    return;
  }

  // Become the new tail. Release publishes the node initialisation to whoever finds the node
  // through the lock word; acquire lets us use the previous tail's node.
  std::uint32_t old = m_val.load(std::memory_order_relaxed);
  while (!m_val.compare_exchange_weak(old, (old & LOCKED_PENDING_MASK) | tail,
                                      std::memory_order_acq_rel, std::memory_order_relaxed)) {
  }

  McsNode* next = nullptr;
  if (QSpinlockWord{old}.has_tail()) {
    decode_tail(old)->next.store(node, std::memory_order_release);

    // Wait to be handed the front of the queue, spinning on our own cache line.
    (void)wait_until(
        node->locked, [](const std::uint32_t v) { return v != 0; }, std::memory_order_acquire);
    next = node->next.load(std::memory_order_acquire);
  }

  std::uint32_t val = wait_until(
      m_val, [](const std::uint32_t v) { return !QSpinlockWord{v}.locked_or_pending(); },
      std::memory_order_acquire);

  // Retry while still the tail if a transient pending waiter raced with our CAS.
  while ((val & TAIL_MASK) == tail) {
    if (m_val.compare_exchange_strong(val, LOCKED_VAL, std::memory_order_relaxed,
                                      std::memory_order_acquire)) {
      release_node();
      return;
    }

    if ((val & TAIL_MASK) == tail && QSpinlockWord{val}.locked_or_pending()) {
      val = wait_until(
          m_val, [](const std::uint32_t v) { return !QSpinlockWord{v}.locked_or_pending(); },
          std::memory_order_acquire);
    }
  }

  // Others queued behind us. The locked byte is ours to set, then the front of the queue goes
  // to our successor, who may not have finished linking itself in yet.
  m_val.fetch_or(LOCKED_VAL, std::memory_order_relaxed);

  while (!next) {
    hw::pause();
    next = node->next.load(std::memory_order_acquire);
  }

  next->locked.store(1, std::memory_order_release);
  release_node();
}
}  // namespace kernel::utils
