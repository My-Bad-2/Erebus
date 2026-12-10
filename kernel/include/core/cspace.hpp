#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <expected>

#include "core/cap.hpp"
#include "core/errors.hpp"
#include "utils/lock.hpp"
#include "utils/rcu/rcu.hpp"
#include "utils/rcu/rcu_ptr.hpp"

namespace kernel::core::ipc {
struct alignas(32) CapSlot {
  std::atomic<std::uint64_t> header{0};
  std::atomic<std::uint64_t> badge{0};
  std::atomic<std::uint64_t> epoch{0};  // See CapObject::epoch().
  std::atomic<std::uint16_t> generation{0};
};
static_assert(sizeof(CapSlot) == 32);

struct alignas(std::hardware_destructive_interference_size) CapTableNode {
  static constexpr std::uint32_t SLOTS = 256;
  static constexpr std::uint32_t WORDS = SLOTS / 64;

  std::array<CapSlot, SLOTS> slots{};
  // Separate cache line so slot allocations/empties do not false-share with lookup reads on
  // slots[0..1].
  alignas(std::hardware_destructive_interference_size)
      std::array<std::uint64_t, WORDS> used{};  // Under the CSpace's lock. Taken slots are set.
};

class alignas(std::hardware_destructive_interference_size) CSpace final
    : public TypedCapObject<CSpace, CapType::CSpace> {
 public:
  static constexpr std::uint32_t NODE_BITS = 8;
  static constexpr std::uint32_t SLOTS_PER_NODE = CapTableNode::SLOTS;
  static constexpr std::uint32_t MAX_NODES = 256;
  static constexpr std::uint32_t MAX_CAPACITY = MAX_NODES * SLOTS_PER_NODE;

  constexpr CSpace() noexcept = default;

  ~CSpace() noexcept;

  static void initialize_cache() noexcept;

  [[nodiscard]] std::uint32_t active_count() const noexcept {
    return m_active.load(std::memory_order_relaxed);
  }

  [[nodiscard, gnu::always_inline]] std::expected<CapEntry, Error> lookup(
      CapId id, const utils::rcu::ReadGuard& rcu,
      CapRights required = CapRights::None) const noexcept {
    const auto res = lookup_with_epoch(id, rcu, required);
    if (!res) [[unlikely]] {
      return std::unexpected(res.error());
    }

    return res->entry;
  }

  template <typename T>
  [[nodiscard]] std::expected<Held<T>, Error> acquire(
      CapId id, CapRights required = CapRights::None) const noexcept {
    const utils::rcu::ReadGuard rcu;
    const auto entry = lookup(id, rcu, required);
    if (!entry) [[unlikely]] {
      return std::unexpected(entry.error());
    }

    if (entry->type() != T::TYPE) [[unlikely]] {
      return std::unexpected(Error::InvalidArgument);
    }

    T* object = entry->as<T>();
    if (!object->try_add_ref()) [[unlikely]] {
      return std::unexpected(Error::NotFound);
    }

    return Held<T>{.object = CapRef<T>::adopt(object),
                   .rights = entry->rights(),
                   .flags = entry->flags(),
                   .badge = entry->badge};
  }

  [[nodiscard]] std::expected<CapId, Error> insert(CapObject& object, CapRights rights,
                                                   CapFlags flags = CapFlags::Original,
                                                   std::uint64_t badge = 0) noexcept;

  [[nodiscard]] std::expected<CapId, Error> mint(CapId src, CSpace& dest, CapRights rights,
                                                 std::uint64_t badge = 0,
                                                 CapFlags extra = CapFlags::None) const noexcept;

  [[nodiscard]] std::expected<CapId, Error> mint_with_mask(CapId src, CSpace& dest, CapRights mask,
                                                           std::uint64_t badge = 0) const noexcept;
  [[nodiscard]] std::expected<CapId, Error> copy(CapId src, CSpace& dest,
                                                 CapRights mask = CapRights::All) const noexcept;
  [[nodiscard]] std::expected<CapId, Error> move(CapId src, CSpace& dest) noexcept;
  [[nodiscard]] std::expected<void, Error> remove(CapId id) noexcept;
  [[nodiscard]] std::expected<std::uint32_t, Error> revoke(CapId id) noexcept;

  template <typename T>
  [[nodiscard]] std::expected<Held<T>, Error> consume(
      CapId id, CapRights required = CapRights::None) noexcept {
    const auto taken = take_one_shot(id, T::TYPE, required);
    if (!taken) [[unlikely]] {
      return std::unexpected(taken.error());
    }

    return Held<T>{
        .object = CapRef<T>::adopt(static_cast<T*>(taken->object())),
        .rights = taken->rights(),
        .flags = taken->flags(),
        .badge = taken->badge,
    };
  }

  void clear() noexcept;

  // Requires: dest is new and empty, and nothing else uses it until this returns.
  [[nodiscard]] std::expected<void, Error> copy_into(CSpace& dest) const noexcept;

 private:
  // A slot taken under the lock but not filled in yet.
  struct Reservation {
    CapTableNode* node;
    std::uint32_t slot;
    std::uint16_t generation;
    std::uint32_t index;
  };

  struct LookupResult {
    CapEntry entry;
    std::uint64_t epoch;
  };

  [[nodiscard, gnu::always_inline]] std::expected<LookupResult, Error> lookup_with_epoch(
      CapId id, [[maybe_unused]] const utils::rcu::ReadGuard& rcu,
      CapRights required = CapRights::None) const noexcept {
    const std::uint32_t index = id.get_index();
    const std::uint16_t generation = id.get_generation();
    if (index == 0 || index >= MAX_CAPACITY || generation == 0) [[unlikely]] {
      return std::unexpected(Error::InvalidArgument);
    }

    const CapTableNode* node = m_nodes[index >> NODE_BITS].load(rcu);
    if (node == nullptr) [[unlikely]] {
      return std::unexpected(Error::NotFound);
    }

    const std::uint32_t i = index & (SLOTS_PER_NODE - 1);
    const CapSlot& slot = node->slots[i];
    const std::uint64_t raw = slot.header.load(std::memory_order_acquire);
    const CapHeader header{raw};
    if (header.is_null() || header.get_gen_low() != (generation & 0xFu) ||
        slot.generation.load(std::memory_order_relaxed) != generation) [[unlikely]] {
      return std::unexpected(Error::NotFound);
    }

    const std::uint64_t badge = slot.badge.load(std::memory_order_relaxed);
    const std::uint64_t epoch = slot.epoch.load(std::memory_order_relaxed);

    // Re-check header and generation together so an ABA slot reuse cannot slip past the fence.
    std::atomic_thread_fence(std::memory_order_acquire);
    if (slot.header.load(std::memory_order_relaxed) != raw ||
        slot.generation.load(std::memory_order_relaxed) != generation) [[unlikely]] {
      return std::unexpected(Error::NotFound);
    }

    if (!has_cap_flag(header.get_flags(), CapFlags::Original) && epoch != header.object()->epoch())
        [[unlikely]] {
      return std::unexpected(Error::NotFound);
    }

    if (!has_rights(header.get_rights(), required)) [[unlikely]] {
      return std::unexpected(Error::AccessDenied);
    }

    return LookupResult{.entry = CapEntry{.header = header, .badge = badge}, .epoch = epoch};
  }

  // What a slot held, once emptied: the slot's reference and capability go to whoever emptied it.
  struct Taken {
    CapHeader header;
    std::uint64_t badge;
    std::uint64_t epoch;
  };

  [[nodiscard]] std::expected<CapId, Error> mint_masked(CapId src, CSpace& dest, CapRights rights,
                                                        bool mask_rights, std::uint64_t badge,
                                                        CapFlags extra) const noexcept;
  [[nodiscard]] std::expected<Reservation, Error> reserve_locked() noexcept;
  void unreserve_locked(const Reservation& reservation) noexcept;
  void publish_locked(const Reservation& reservation, CapType type, CapRights rights,
                      CapFlags flags, std::uint64_t badge, std::uint64_t epoch,
                      const CapObject* object) noexcept;
  [[nodiscard]] std::expected<Taken, Error> take_locked(CapId id,
                                                        bool allow_revoked = false) noexcept;
  void empty_slot_locked(CapTableNode& node, std::uint32_t slot) noexcept;

  // Copies node n into dest, which has every node before it already. Both locks are held.
  [[nodiscard]] Error copy_node_locked(std::uint32_t n, CSpace& dest) const noexcept;

  [[nodiscard]] std::expected<CapEntry, Error> take_one_shot(CapId id, CapType type,
                                                             CapRights required) noexcept;

  // Lookup-hot m_nodes comes first so writers mutating m_lock/m_active do not contend with
  // concurrent RCU lookups.
  std::array<utils::rcu::Ptr<CapTableNode>, MAX_NODES> m_nodes{};

  alignas(std::hardware_destructive_interference_size) mutable utils::QSpinlock m_lock{};
  bool m_cleared{false};
  std::uint32_t m_node_count{0};
  std::array<std::uint64_t, MAX_NODES / 64> m_room{};
  std::atomic<std::uint32_t> m_active{0};
};
}  // namespace kernel::core::ipc
