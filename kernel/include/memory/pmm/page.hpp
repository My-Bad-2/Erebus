#pragma once

#include <atomic>
#include <bit>
#include <bitfield.hpp>
#include <cstdint>

#include "hal/hal.hpp"

namespace kernel::memory::heap {
struct SlabState {
  std::uint16_t remote_head_idx;  // First object on the remote free list, or 0xFFFF if empty.
  std::uint16_t in_use;           // Objects not on the remote free list (live or CPU-owned).
  std::uint16_t frozen : 1;       // Set while a CPU owns the slab (active or CPU-partial).
  std::uint16_t total : 15;       // Number of objects the slab holds.
  std::uint16_t generation;       // ABA tag, bumped by every successful update.
};
static_assert(sizeof(SlabState) == sizeof(std::uint64_t));

class KmemCache;
}  // namespace kernel::memory::heap

namespace kernel::memory::vmm {
class VMObject;
}  // namespace kernel::memory::vmm

namespace kernel::memory::pmm {
inline constexpr std::uint8_t MAX_ORDER = 18;

enum class PageState : std::uint8_t {
  Active = 0,
  Standby = 1,
  Modified = 2,
  Free = 3,
  Zeroed = 4,
  Bad = 5,
  Isolated = 6,
};

enum class PageMobility : std::uint8_t {
  Unmovable = 0,
  Movable = 1,
  Reclaimable = 2,
};

class Flags {
  std::uint32_t m_data;

 public:
  constexpr explicit Flags(const std::uint32_t val = 0) : m_data(val) {}
  [[nodiscard]] std::uint32_t raw() const noexcept { return m_data; }

  BF_RW(PageState, state, 0, 3)
  BF_RW(PageMobility, mobility, 3, 2)
  BF_RW(std::uint8_t, order, 5, 5)  // Buddy order of the block this frame heads (0-18)
  BF_BIT_RW(object, 10)             // Heads a page of a VM object: the `object` union is valid
};

class Topology {
  std::uint64_t m_data;

 public:
  constexpr explicit Topology(const std::uint64_t val = 0) : m_data(val) {}
  [[nodiscard]] std::uint64_t raw() const noexcept { return m_data; }

  BF_RW(std::uint32_t, numa_node, 0, 32)
  BF_RW(std::uint32_t, cpu_id, 32, 32)
};

struct alignas(64) Page {
  std::atomic<std::uint32_t> ref_count;
  std::atomic<std::uint32_t> flags;
  std::atomic<std::uint64_t> topology;

  union {
    struct {
      std::atomic<std::uint64_t> state;  // Packed heap::SlabState.
      heap::KmemCache* cache;            // Owning cache. Valid in *every* frame of a slab.
      Page* prev_partial;                // Node partial list linkage (head frame only).
      Page* next_partial;                // Node or CPU partial list linkage (head frame only).
      bool on_node_list;                 // Linked into a node partial list (node lock held).
    } slub;

    struct {
      Page* next;
      Page* prev;
    } buddy;

    struct {
      vmm::VMObject* owner;  // The object whose page this is.
      std::uint64_t index;   // Which page of it.
    } object;
  };

  void inc_ref() noexcept { ref_count.fetch_add(1, std::memory_order_relaxed); }

  [[nodiscard]] bool try_get_ref() noexcept {
    std::uint32_t current = ref_count.load(std::memory_order_relaxed);
    while (current != 0) {
      if (ref_count.compare_exchange_weak(current, current + 1, std::memory_order_acquire,
                                          std::memory_order_relaxed)) {
        return true;
      }
    }

    return false;
  }

  void set_object(vmm::VMObject* const owner, const std::uint64_t index) noexcept {
    object.owner = owner;
    object.index = index;
    update<Flags>(flags, [](Flags& f) { f.set_object(); });
  }

  void clear_object() noexcept {
    update<Flags>(flags, [](Flags& f) { f.set_object(false); });
  }

  [[nodiscard]] bool is_object() const noexcept {
    return Flags{flags.load(std::memory_order_acquire)}.get_object();
  }

  [[nodiscard]] bool dec_ref_and_test() noexcept {
    return ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1;
  }

  [[nodiscard]] std::uint32_t get_ref() const noexcept {
    return ref_count.load(std::memory_order_relaxed);
  }

  [[nodiscard]] std::uint8_t get_order() const noexcept {
    return Flags{flags.load(std::memory_order_relaxed)}.get_order();
  }

  void set_order(const std::uint8_t order) noexcept {
    update<Flags>(flags, [order](Flags& f) { f.set_order(order); });
  }

  [[nodiscard]] PageState get_state() const noexcept {
    return Flags{flags.load(std::memory_order_relaxed)}.get_state();
  }

  void set_state(const PageState new_state) noexcept {
    update<Flags>(flags, [new_state](Flags& f) { f.set_state(new_state); });
  }

  [[nodiscard]] PageMobility get_mobility() const noexcept {
    return Flags{flags.load(std::memory_order_relaxed)}.get_mobility();
  }

  void set_mobility(const PageMobility mobility) noexcept {
    update<Flags>(flags, [mobility](Flags& f) { f.set_mobility(mobility); });
  }

  [[nodiscard]] std::uint32_t get_numa_node() const noexcept {
    return Topology{topology.load(std::memory_order_relaxed)}.get_numa_node();
  }

  void set_numa_node(const std::uint32_t numa_id) noexcept {
    update<Topology>(topology, [numa_id](Topology& t) { t.set_numa_node(numa_id); });
  }

  void set_cpu_owner(const std::uint32_t cpu_id) noexcept {
    update<Topology>(topology, [cpu_id](Topology& t) { t.set_cpu_id(cpu_id); });
  }

  void setup_buddy_metadata(const PageState state, const PageMobility mobility,
                            const std::uint8_t order, const std::uint32_t node) noexcept {
    update<Flags>(flags, [&](Flags& f) {
      f.set_state(state);
      f.set_mobility(mobility);
      f.set_order(order);
      f.clear_object();
    });
    set_numa_node(node);
  }

  [[nodiscard]] bool try_update_slub_state(heap::SlabState& expected,
                                           const heap::SlabState desired) noexcept {
    auto old_val = std::bit_cast<std::uint64_t>(expected);
    const auto new_val = std::bit_cast<std::uint64_t>(desired);
    if (slub.state.compare_exchange_weak(old_val, new_val, std::memory_order_acq_rel,
                                         std::memory_order_relaxed)) [[likely]] {
      return true;
    }

    expected = std::bit_cast<heap::SlabState>(old_val);
    return false;
  }

  [[nodiscard]] heap::SlabState read_slub_state() const noexcept {
    return std::bit_cast<heap::SlabState>(slub.state.load(std::memory_order_acquire));
  }

 private:
  // The flag words are shared between the allocator (under a zone lock) and lock-free readers,
  // so every read-modify-write goes through a CAS loop.
  template <typename Schema, typename Word, typename Fn>
  static void update(std::atomic<Word>& word, Fn&& fn) noexcept {
    Word current = word.load(std::memory_order_relaxed);
    Word desired;
    do {
      Schema schema{current};
      fn(schema);
      desired = schema.raw();
    } while (!word.compare_exchange_weak(current, desired, std::memory_order_release,
                                         std::memory_order_relaxed));
  }
};
static_assert(sizeof(Page) == 64, "the vmemmap layout assumes 64-byte page descriptors");
}  // namespace kernel::memory::pmm
