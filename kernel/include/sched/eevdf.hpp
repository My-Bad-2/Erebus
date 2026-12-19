#pragma once

#include <containers/avl_tree.hpp>
#include <cstddef>
#include <cstdint>

namespace kernel::sched {
inline constexpr std::uint32_t NICE_0_WEIGHT = 1024;
inline constexpr std::uint64_t DEFAULT_SLICE_NS = 2'000'000;
inline constexpr std::uint64_t MIN_SLICE_NS = 250'000;
inline constexpr std::uint64_t MAX_SLICE_NS = 100'000'000;
inline constexpr std::uint64_t MAX_LAG_SLICES = 2;

class Entity : public klib::AvlNode {
  friend class EevdfQueue;

  // Fixed point format of m_rate.
  static constexpr std::uint32_t RATE_SHIFT = 32;

  std::uint64_t m_subtree_min_vruntime{0};

  std::uint32_t m_weight{NICE_0_WEIGHT};
  std::uint64_t m_rate{std::uint64_t{1} << RATE_SHIFT};  // 32.32 fixed point NICE_0 / weight.
  std::uint64_t m_slice_ns{DEFAULT_SLICE_NS};

  std::uint64_t m_vruntime{0};
  std::uint64_t m_vdeadline{0};
  std::int64_t m_vlag{0};  // What the entity left its last queue with.

  // A multiplication instead of a division by the weight, as this runs on every charge.
  [[nodiscard]] constexpr std::uint64_t to_virtual(const std::uint64_t ns) const noexcept {
    return static_cast<std::uint64_t>((static_cast<unsigned __int128>(ns) * m_rate) >> RATE_SHIFT);
  }

  [[nodiscard]] constexpr std::uint64_t to_real(const std::uint64_t virtual_ns) const noexcept {
    return static_cast<std::uint64_t>((static_cast<unsigned __int128>(virtual_ns) * m_weight) /
                                      NICE_0_WEIGHT);
  }

 public:
  constexpr Entity() noexcept = default;

  Entity(const Entity&) = delete;
  Entity& operator=(const Entity&) = delete;

  [[nodiscard]] constexpr std::uint32_t weight() const noexcept { return m_weight; }
  [[nodiscard]] constexpr std::uint64_t slice_ns() const noexcept { return m_slice_ns; }
  [[nodiscard]] constexpr std::uint64_t vruntime() const noexcept { return m_vruntime; }
  [[nodiscard]] constexpr std::uint64_t vdeadline() const noexcept { return m_vdeadline; }
  [[nodiscard]] constexpr std::int64_t vlag() const noexcept { return m_vlag; }

  // Requires: the entity is on no queue.
  constexpr void set_weight(const std::uint32_t weight) noexcept {
    const std::uint32_t next = weight != 0 ? weight : 1;

    m_vlag = static_cast<std::int64_t>(static_cast<__int128>(m_vlag) * m_weight / next);
    m_weight = next;
    m_rate = (std::uint64_t{NICE_0_WEIGHT} << RATE_SHIFT) / m_weight;
  }

  // Requires: the entity is on no queue.
  constexpr void set_slice_ns(const std::uint64_t slice_ns) noexcept {
    if (slice_ns < MIN_SLICE_NS) {
      m_slice_ns = MIN_SLICE_NS;
    } else if (slice_ns > MAX_SLICE_NS) {
      m_slice_ns = MAX_SLICE_NS;
    } else {
      m_slice_ns = slice_ns;
    }
  }

  [[nodiscard]] constexpr bool is_queued() const noexcept { return in_tree(); }
};

class EevdfQueue {
  // By deadline, each node also knowing the lowest virtual runtime below it.
  struct TreeTraits {
    [[nodiscard]] static bool less(const Entity& a, const Entity& b) noexcept {
      return a.m_vdeadline < b.m_vdeadline;
    }

    static bool update(Entity& entity) noexcept;
  };

  using Tree = klib::AvlTree<Entity, TreeTraits>;

  Tree m_tree{};
  Entity* m_current{nullptr};
  Entity* m_leftmost{nullptr};  // Earliest-deadline node in m_tree for O(1) pick().

  // Sum of weight * vruntime over the tree and the current entity, the numerator of V. A full 128
  // bits, since that is what the product of a large weight and a large virtual runtime can reach.
  unsigned __int128 m_weighted_vruntime{0};
  std::uint64_t m_total_weight{0};
  std::uint32_t m_queued{0};

  // V for when nobody is here to define it, so that time does not start over on an empty queue.
  std::uint64_t m_last_virtual_time{0};

  [[nodiscard]] bool is_eligible_at(std::uint64_t vruntime) const noexcept;

  void account_join(const Entity& entity) noexcept;

  // Where a joining entity starts: its lag back, and into the average.
  void place(Entity& entity) noexcept;
  void account_leave(Entity& entity) noexcept;

  void insert_tree(Entity& entity) noexcept {
    m_tree.insert(entity);
    if (m_leftmost == nullptr || TreeTraits::less(entity, *m_leftmost)) {
      m_leftmost = &entity;
    }
  }

  void erase_tree(Entity& entity) noexcept {
    if (m_leftmost == &entity) {
      m_leftmost = Tree::next(entity);
    }

    m_tree.erase(entity);
  }

 public:
  constexpr EevdfQueue() noexcept = default;

  EevdfQueue(const EevdfQueue&) = delete;
  EevdfQueue& operator=(const EevdfQueue&) = delete;

  [[nodiscard]] std::uint64_t virtual_time() const noexcept;
  [[nodiscard]] bool is_eligible(const Entity& entity) const noexcept;
  void enqueue(Entity& entity) noexcept;

  // What enqueue() and then set_current() do, without the trip through the tree, if the entity is
  // eligible once it's in; if not, it's just enqueued. Requires: nothing is running.
  [[nodiscard]] bool enqueue_as_current(Entity& entity) noexcept;
  void dequeue(Entity& entity) noexcept;

  // Requires: nothing is running.
  void set_current(Entity& entity) noexcept;
  void requeue_current() noexcept;
  void retire_current() noexcept;
  bool charge(std::uint64_t delta_ns) noexcept;
  void yield_current() const noexcept;
  void reweight(Entity& entity, std::uint32_t weight) noexcept;

  [[nodiscard]] Entity* pick() noexcept;
  [[nodiscard]] bool preempts_current(const Entity& entity) const noexcept;
  [[nodiscard]] std::uint64_t slice_left_ns() const noexcept;
  [[nodiscard]] Entity* current() const noexcept { return m_current; }
  [[nodiscard]] std::uint32_t queued() const noexcept { return m_queued; }
  [[nodiscard]] std::uint64_t total_weight() const noexcept { return m_total_weight; }

  template <typename Self>
  [[nodiscard]] auto* latest(this Self& self) noexcept {
    return self.m_tree.last();
  }

  [[nodiscard]] static Entity* before(Entity* entity) noexcept { return Tree::prev(*entity); }
  [[nodiscard]] static const Entity* before(const Entity* entity) noexcept {
    return Tree::prev(*entity);
  }

  template <typename Self, typename Pred>
    requires requires(Pred& pred, const Entity& e) {
      { pred(e) } -> std::convertible_to<bool>;
    }
  [[nodiscard]] auto find_latest(this Self& self, Pred&& pred, std::uint32_t budget) noexcept
      -> std::conditional_t<std::is_const_v<Self>, const Entity*, Entity*> {
    for (auto* entity = self.latest(); entity != nullptr && budget > 0;
         entity = before(entity), --budget) {
      if (pred(*entity)) {
        return entity;
      }
    }

    return nullptr;
  }

  [[nodiscard]] bool is_consistent() const noexcept;
};
}  // namespace kernel::sched
