#include "core/cspace.hpp"

#include <bit>
#include <memory>

#include "memory/heap.hpp"
#include "utils/assert.hpp"
#include "utils/logger.hpp"

namespace kernel::core::ipc {
namespace {
memory::heap::KmemCache* g_node_cache = nullptr;

[[nodiscard]] constexpr std::uint16_t next_generation(const std::uint16_t current) noexcept {
  const auto next = static_cast<std::uint16_t>((current + 1) & CapId::MAX_GEN);
  return next == 0 ? 1 : next;
}

[[nodiscard]] CapTableNode* allocate_node() noexcept {
  void* memory = nullptr;
  if (g_node_cache != nullptr) [[likely]] {
    if (const auto got = g_node_cache->alloc()) {
      memory = *got;
    }
  } else {
    memory = memory::heap::kmalloc(sizeof(CapTableNode), alignof(CapTableNode));
  }

  return memory != nullptr ? std::construct_at(static_cast<CapTableNode*>(memory)) : nullptr;
}

using Guard = utils::IrqSaveGuard<utils::QSpinlock>;
}  // namespace

void CSpace::initialize_cache() noexcept {
  if (g_node_cache != nullptr) {
    return;
  }

  const auto cache = memory::heap::KmemCache::create(sizeof(CapTableNode), alignof(CapTableNode));
  if (!cache) {
    utils::logger::fatal("Capabilities: no cache for CSpace tables: {:#x}\n",
                         std::to_underlying(cache.error()));
  }

  g_node_cache = *cache;
}

CSpace::~CSpace() noexcept {
  clear();

  for (std::uint32_t n = 0; n < m_node_count; ++n) {
    memory::heap::kfree(m_nodes[n].exchange(nullptr));
  }
}

std::expected<CSpace::Reservation, Error> CSpace::reserve_locked() noexcept {
  if (m_cleared) [[unlikely]] {
    return std::unexpected(Error::InvalidState);
  }

  std::uint32_t n = MAX_NODES;
  for (std::uint32_t w = 0; w < m_room.size(); ++w) {
    if (m_room[w] != 0) {
      n = w * 64 + static_cast<std::uint32_t>(std::countr_zero(m_room[w]));
      break;
    }
  }

  if (n == MAX_NODES) {
    if (m_node_count == MAX_NODES) [[unlikely]] {
      return std::unexpected(Error::OutOfMemory);
    }

    // A CSpace user code made pays for its table as it grows, a node at a time. Nodes stay until
    // the CSpace goes, and so does what they were charged.
    if (const auto charged = charge_more(sizeof(CapTableNode)); !charged) [[unlikely]] {
      return std::unexpected(charged.error());
    }

    CapTableNode* node = allocate_node();
    if (node == nullptr) [[unlikely]] {
      uncharge(sizeof(CapTableNode));
      return std::unexpected(Error::OutOfMemory);
    }

    n = m_node_count++;
    if (n == 0) {
      node->used[0] = 1;
    }

    m_nodes[n].store(node);
    m_room[n / 64] |= std::uint64_t{1} << (n % 64);
  }

  CapTableNode& node = *m_nodes[n].load_writer_locked();
  std::uint32_t slot = SLOTS_PER_NODE;
  for (std::uint32_t w = 0; w < CapTableNode::WORDS; ++w) {
    if (const std::uint64_t free = ~node.used[w]; free != 0) {
      slot = w * 64 + static_cast<std::uint32_t>(std::countr_zero(free));
      node.used[w] |= std::uint64_t{1} << (slot % 64);
      break;
    }
  }

  KASSERT(slot < SLOTS_PER_NODE);  // it was on m_room
  bool full = true;
  for (const std::uint64_t word : node.used) {
    full &= word == ~std::uint64_t{0};
  }

  if (full) {
    m_room[n / 64] &= ~(std::uint64_t{1} << (n % 64));
  }

  std::uint16_t generation = node.slots[slot].generation.load(std::memory_order_relaxed);
  if (generation == 0) {
    generation = 1;
    node.slots[slot].generation.store(1, std::memory_order_relaxed);
  }

  return Reservation{
      .node = &node,
      .slot = slot,
      .generation = generation,
      .index = (n << NODE_BITS) | slot,
  };
}

void CSpace::unreserve_locked(const Reservation& reservation) noexcept {
  const std::uint32_t n = reservation.index >> NODE_BITS;
  reservation.node->used[reservation.slot / 64] &= ~(std::uint64_t{1} << (reservation.slot % 64));
  m_room[n / 64] |= std::uint64_t{1} << (n % 64);
}

void CSpace::publish_locked(const Reservation& reservation, CapType type, CapRights rights,
                            CapFlags flags, std::uint64_t badge, std::uint64_t epoch,
                            const CapObject* object) noexcept {
  CapSlot& slot = reservation.node->slots[reservation.slot];
  slot.badge.store(badge, std::memory_order_relaxed);
  slot.epoch.store(epoch, std::memory_order_relaxed);

  slot.header.store(CapHeader::make(type, rights, flags, reservation.generation, object).raw(),
                    std::memory_order_release);
  m_active.store(m_active.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

void CSpace::empty_slot_locked(CapTableNode& node, std::uint32_t slot) noexcept {
  CapSlot& entry = node.slots[slot];
  entry.header.store(0, std::memory_order_relaxed);
  std::atomic_thread_fence(std::memory_order_release);
  entry.badge.store(0, std::memory_order_relaxed);

  const std::uint16_t gen = next_generation(entry.generation.load(std::memory_order_relaxed));
  entry.generation.store(gen, std::memory_order_relaxed);

  node.used[slot / 64] &= ~(std::uint64_t{1} << (slot % 64));
  m_active.store(m_active.load(std::memory_order_relaxed) - 1, std::memory_order_relaxed);
}

std::expected<CSpace::Taken, Error> CSpace::take_locked(CapId id, bool allow_revoked) noexcept {
  const std::uint32_t index = id.get_index();
  const std::uint16_t generation = id.get_generation();
  if (index == 0 || index >= MAX_CAPACITY || generation == 0) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  const std::uint32_t n = index >> NODE_BITS;
  CapTableNode* node = m_nodes[n].load_writer_locked();
  const std::uint32_t slot = index & (SLOTS_PER_NODE - 1);
  if (node == nullptr || node->slots[slot].generation.load(std::memory_order_relaxed) != generation)
      [[unlikely]] {
    return std::unexpected(Error::NotFound);
  }

  const CapSlot& entry = node->slots[slot];
  const CapHeader header{entry.header.load(std::memory_order_relaxed)};
  if (header.is_null()) [[unlikely]] {
    return std::unexpected(Error::NotFound);
  }

  const std::uint64_t epoch = entry.epoch.load(std::memory_order_relaxed);
  if (!allow_revoked && !has_cap_flag(header.get_flags(), CapFlags::Original) &&
      epoch != header.object()->epoch()) [[unlikely]] {
    return std::unexpected(Error::NotFound);
  }

  const Taken taken{
      .header = header,
      .badge = entry.badge.load(std::memory_order_relaxed),
      .epoch = epoch,
  };

  empty_slot_locked(*node, slot);
  m_room[n / 64] |= std::uint64_t{1} << (n % 64);
  return taken;
}

std::expected<CapId, Error> CSpace::insert(CapObject& object, CapRights rights, CapFlags flags,
                                           std::uint64_t badge) noexcept {
  if (object.cap_type() == CapType::Null || &object == this ||
      !CapHeader::is_representable(&object)) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  const CapFlags final_flags = badge != 0 ? flags | CapFlags::Badged : flags;
  Guard guard{m_lock};
  const auto reservation = reserve_locked();
  if (!reservation) [[unlikely]] {
    return std::unexpected(reservation.error());
  }

  object.add_ref();
  object.add_cap();
  publish_locked(*reservation, object.cap_type(), rights, final_flags, badge, object.epoch(),
                 &object);
  return CapId::make(reservation->index, reservation->generation);
}

std::expected<CapId, Error> CSpace::mint_masked(CapId src, CSpace& dest, CapRights rights,
                                                bool mask_rights, std::uint64_t badge,
                                                CapFlags extra) const noexcept {
  CapEntry source;
  std::uint64_t epoch;
  {
    const utils::rcu::ReadGuard rcu;
    const auto found = lookup_with_epoch(src, rcu);
    if (!found) [[unlikely]] {
      return std::unexpected(found.error());
    }

    source = found->entry;
    if (has_cap_flag(source.flags(), CapFlags::OneShot)) [[unlikely]] {
      return std::unexpected(Error::InvalidArgument);
    }

    if (!mask_rights && !has_rights(source.rights(), rights)) [[unlikely]] {
      return std::unexpected(Error::PrivilegeEscalationDetected);
    }

    if (badge != 0 && badge != source.badge) {
      if (!has_rights(source.rights(), CapRights::Mint)) [[unlikely]] {
        return std::unexpected(Error::AccessDenied);
      }

      if (has_cap_flag(source.flags(), CapFlags::Badged)) [[unlikely]] {
        return std::unexpected(Error::SecurityViolation);
      }
    }

    // Derived sources inherit their slot epoch so a concurrent revoke still invalidates them.
    if (has_cap_flag(source.flags(), CapFlags::Original)) {
      epoch = source.object()->epoch();
    } else {
      epoch = found->epoch;
    }

    if (!source.object()->try_add_ref()) [[unlikely]] {
      return std::unexpected(Error::NotFound);
    }
  }

  CapObject* object = source.object();
  if (object == &dest) [[unlikely]] {
    object->release_ref();
    return std::unexpected(Error::InvalidArgument);
  }

  const CapRights final_rights = mask_rights ? (source.rights() & rights) : rights;
  const std::uint64_t final_badge = badge != 0 ? badge : source.badge;
  CapFlags flags =
      (source.flags() & ~(CapFlags::Original | CapFlags::Pinned)) | (extra & CapFlags::Pinned);
  if (final_badge != 0) {
    flags = flags | CapFlags::Badged;
  }

  {
    Guard guard{dest.m_lock};
    if (const auto reservation = dest.reserve_locked()) [[likely]] {
      object->add_cap();
      dest.publish_locked(*reservation, source.type(), final_rights, flags, final_badge, epoch,
                          object);
      return CapId::make(reservation->index, reservation->generation);
    } else {
      object->release_ref();
      return std::unexpected(reservation.error());
    }
  }
}

std::expected<CapId, Error> CSpace::mint(CapId src, CSpace& dest, CapRights rights,
                                         std::uint64_t badge, CapFlags extra) const noexcept {
  return mint_masked(src, dest, rights, false, badge, extra);
}

std::expected<CapId, Error> CSpace::mint_with_mask(CapId src, CSpace& dest, CapRights mask,
                                                   std::uint64_t badge) const noexcept {
  return mint_masked(src, dest, mask, true, badge, CapFlags::None);
}

std::expected<CapId, Error> CSpace::copy(CapId src, CSpace& dest, CapRights mask) const noexcept {
  return mint_masked(src, dest, mask, true, 0, CapFlags::None);
}

std::expected<CapId, Error> CSpace::move(CapId src, CSpace& dest) noexcept {
  const std::uint32_t index = src.get_index();
  const std::uint16_t generation = src.get_generation();
  if (index == 0 || index >= MAX_CAPACITY || generation == 0) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  // Acquire both CSpace locks once in address order (or once for self-move) so source lookup,
  // validation, destination reservation, and transfer execute atomically.
  struct DualGuard {
    utils::QSpinlock& first;
    utils::QSpinlock* second;
    hw::RFlags flags;

    DualGuard(utils::QSpinlock& a, utils::QSpinlock& b) noexcept
        : first(reinterpret_cast<std::uintptr_t>(&a) <= reinterpret_cast<std::uintptr_t>(&b) ? a
                                                                                             : b),
          second(&a == &b ? nullptr : (&first == &a ? &b : &a)),
          flags(hw::irq::save()) {
      first.lock();
      if (second != nullptr) {
        second->lock();
      }
    }

    ~DualGuard() noexcept {
      if (second != nullptr) {
        second->unlock();
      }
      first.unlock();
      hw::irq::restore(flags);
    }
  } guard{m_lock, dest.m_lock};

  const std::uint32_t n = index >> NODE_BITS;
  CapTableNode* const node = m_nodes[n].load_writer_locked();
  const std::uint32_t slot_idx = index & (SLOTS_PER_NODE - 1);
  if (node == nullptr ||
      node->slots[slot_idx].generation.load(std::memory_order_relaxed) != generation) [[unlikely]] {
    return std::unexpected(Error::NotFound);
  }

  const CapSlot& entry = node->slots[slot_idx];
  const CapHeader header{entry.header.load(std::memory_order_relaxed)};
  if (header.is_null()) [[unlikely]] {
    return std::unexpected(Error::NotFound);
  }

  if (has_cap_flag(header.get_flags(), CapFlags::Pinned)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  const CapObject* const object = header.object();
  if (object == &dest) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  const std::uint64_t epoch = entry.epoch.load(std::memory_order_relaxed);
  if (!has_cap_flag(header.get_flags(), CapFlags::Original) && epoch != object->epoch())
      [[unlikely]] {
    return std::unexpected(Error::NotFound);
  }

  const auto reserved = dest.reserve_locked();
  if (!reserved) [[unlikely]] {
    return std::unexpected(reserved.error());
  }

  const std::uint64_t badge = entry.badge.load(std::memory_order_relaxed);
  empty_slot_locked(*node, slot_idx);
  m_room[n / 64] |= std::uint64_t{1} << (n % 64);

  dest.publish_locked(*reserved, header.get_type(), header.get_rights(), header.get_flags(), badge,
                      epoch, object);
  return CapId::make(reserved->index, reserved->generation);
}

std::expected<void, Error> CSpace::remove(CapId id) noexcept {
  const std::uint32_t index = id.get_index();
  const std::uint16_t generation = id.get_generation();
  if (index == 0 || index >= MAX_CAPACITY || generation == 0) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  std::expected<Taken, Error> taken;
  {
    Guard guard{m_lock};
    const CapTableNode* node = m_nodes[index >> NODE_BITS].load_writer_locked();
    const std::uint32_t slot = index & (SLOTS_PER_NODE - 1);
    if (node == nullptr ||
        node->slots[slot].generation.load(std::memory_order_relaxed) != generation) [[unlikely]] {
      return std::unexpected(Error::NotFound);
    }

    const CapHeader header{node->slots[slot].header.load(std::memory_order_relaxed)};
    if (!header.is_null() && has_cap_flag(header.get_flags(), CapFlags::Pinned)) [[unlikely]] {
      return std::unexpected(Error::AccessDenied);
    }

    taken = take_locked(id, true);
  }

  if (!taken) [[unlikely]] {
    return std::unexpected(taken.error());
  }

  CapObject* object = taken->header.object();
  object->drop_cap();
  object->release_ref();
  return {};
}

std::expected<CapEntry, Error> CSpace::take_one_shot(CapId id, CapType type,
                                                     CapRights required) noexcept {
  const std::uint32_t index = id.get_index();
  const std::uint16_t generation = id.get_generation();
  if (index == 0 || index >= MAX_CAPACITY || generation == 0) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  std::expected<Taken, Error> taken;
  {
    Guard guard{m_lock};
    const CapTableNode* node = m_nodes[index >> NODE_BITS].load_writer_locked();
    const std::uint32_t slot = index & (SLOTS_PER_NODE - 1);
    if (node == nullptr ||
        node->slots[slot].generation.load(std::memory_order_relaxed) != generation) {
      return std::unexpected(Error::NotFound);
    }

    const CapSlot& entry = node->slots[slot];
    const CapHeader header{entry.header.load(std::memory_order_relaxed)};
    if (header.is_null()) [[unlikely]] {
      return std::unexpected(Error::NotFound);
    }

    const std::uint64_t epoch = entry.epoch.load(std::memory_order_relaxed);
    if (!has_cap_flag(header.get_flags(), CapFlags::Original) && epoch != header.object()->epoch())
        [[unlikely]] {
      return std::unexpected(Error::NotFound);
    }

    if (header.get_type() != type || !has_cap_flag(header.get_flags(), CapFlags::OneShot))
        [[unlikely]] {
      return std::unexpected(Error::InvalidArgument);
    }

    if (!has_rights(header.get_rights(), required)) [[unlikely]] {
      return std::unexpected(Error::AccessDenied);
    }

    taken = take_locked(id, true);
  }

  if (!taken) [[unlikely]] {
    return std::unexpected(taken.error());
  }

  taken->header.object()->drop_cap();
  return CapEntry{.header = taken->header, .badge = taken->badge};
}

std::expected<std::uint32_t, Error> CSpace::revoke(const CapId id) noexcept {
  CapRef<CapObject> retained;
  std::uint64_t new_epoch;
  {
    const utils::rcu::ReadGuard rcu;
    const auto entry = lookup(id, rcu, CapRights::Revoke);
    if (!entry) [[unlikely]] {
      return std::unexpected(entry.error());
    }

    if (!has_cap_flag(entry->flags(), CapFlags::Original)) [[unlikely]] {
      return std::unexpected(Error::AccessDenied);
    }

    CapObject* raw = entry->object();
    if (!raw->try_add_ref()) [[unlikely]] {
      return std::unexpected(Error::NotFound);
    }

    retained = CapRef<CapObject>::adopt(raw);
    new_epoch = retained->bump_epoch();
  }

  std::uint32_t total_removed = 0;
  for (std::uint32_t n = 0;; ++n) {
    std::uint32_t node_removed = 0;
    {
      Guard guard{m_lock};
      if (n >= m_node_count) {
        break;
      }

      CapTableNode& node = *m_nodes[n].load_writer_locked();
      for (std::uint32_t slot = 0; slot < SLOTS_PER_NODE; ++slot) {
        const CapSlot& entry = node.slots[slot];
        const CapHeader header{entry.header.load(std::memory_order_relaxed)};
        if (header.is_null() || header.object() != retained.get() ||
            has_cap_flag(header.get_flags(), CapFlags::Original) ||
            entry.epoch.load(std::memory_order_relaxed) == new_epoch) {
          continue;
        }

        empty_slot_locked(node, slot);
        m_room[n / 64] |= std::uint64_t{1} << (n % 64);
        ++node_removed;
      }
    }

    total_removed += node_removed;
    for (std::uint32_t i = 0; i < node_removed; ++i) {
      retained->drop_cap();
      retained->release_ref();
    }
  }

  return total_removed;
}

void CSpace::clear() noexcept {
  constexpr std::uint32_t BATCH = 32;
  std::array<CapObject*, BATCH> batch{};

  std::uint32_t n = 0;
  std::uint32_t slot = 0;
  while (true) {
    std::uint32_t count = 0;
    {
      Guard guard{m_lock};
      m_cleared = true;
      for (; n < m_node_count && count < BATCH; slot = 0, ++n) {
        CapTableNode& node = *m_nodes[n].load_writer_locked();
        for (; slot < SLOTS_PER_NODE && count < BATCH; ++slot) {
          const CapHeader header{node.slots[slot].header.load(std::memory_order_relaxed)};
          if (!header.is_null()) {
            batch[count++] = header.object();
            empty_slot_locked(node, slot);
          }
        }

        if (slot < SLOTS_PER_NODE) {
          break;
        }
      }
    }

    if (count == 0) {
      return;
    }

    for (std::uint32_t i = 0; i < count; ++i) {
      batch[i]->drop_cap();
      batch[i]->release_ref();
    }
  }
}

std::expected<void, Error> CSpace::copy_into(CSpace& dest) const noexcept {
  KASSERT(&dest != this);

  auto error = Error::Success;
  for (std::uint32_t n = 0; error == Error::Success; ++n) {
    // A node at a time, so that interrupts are not off for the whole of a big table.
    Guard guard{m_lock};
    if (n >= m_node_count) {
      break;
    }

    Guard dest_guard{dest.m_lock};
    error = copy_node_locked(n, dest);
  }

  if (error != Error::Success) [[unlikely]] {
    dest.clear();
    return std::unexpected(error);
  }

  return {};
}

Error CSpace::copy_node_locked(std::uint32_t n, CSpace& dest) const noexcept {
  if (m_cleared || dest.m_cleared || dest.m_node_count != n) [[unlikely]] {
    return Error::InvalidState;
  }

  if (const auto charged = dest.charge_more(sizeof(CapTableNode)); !charged) [[unlikely]] {
    return charged.error();
  }

  CapTableNode* copy = allocate_node();
  if (copy == nullptr) [[unlikely]] {
    dest.uncharge(sizeof(CapTableNode));
    return Error::OutOfMemory;
  }

  const CapTableNode& node = *m_nodes[n].load_writer_locked();
  std::uint32_t copied = 0;
  for (std::uint32_t i = 0; i < SLOTS_PER_NODE; ++i) {
    const CapSlot& src_slot = node.slots[i];
    const std::uint16_t generation = src_slot.generation.load(std::memory_order_relaxed);
    const CapHeader header{src_slot.header.load(std::memory_order_relaxed)};
    if (header.is_null()) {
      copy->slots[i].generation.store(generation, std::memory_order_relaxed);
      continue;
    }

    // Skip revoked derived slots and one-shot capabilities; advance generation on skipped slots so
    // stale IDs remain invalid.
    const std::uint64_t slot_epoch = src_slot.epoch.load(std::memory_order_relaxed);
    const bool revoked = !has_cap_flag(header.get_flags(), CapFlags::Original) &&
                         slot_epoch != header.object()->epoch();
    if (has_cap_flag(header.get_flags(), CapFlags::OneShot) || revoked) {
      copy->slots[i].generation.store(next_generation(generation), std::memory_order_relaxed);
      continue;
    }

    // The slot's reference keeps the object there to take another. A derived capability keeps its
    // epoch; a copy of an original gets the current one.
    CapObject* object = header.object();
    object->add_ref();
    object->add_cap();

    const std::uint64_t epoch =
        has_cap_flag(header.get_flags(), CapFlags::Original) ? object->epoch() : slot_epoch;
    copy->slots[i].generation.store(generation, std::memory_order_relaxed);
    copy->slots[i].epoch.store(epoch, std::memory_order_relaxed);
    copy->slots[i].badge.store(src_slot.badge.load(std::memory_order_relaxed),
                               std::memory_order_relaxed);
    copy->slots[i].header.store(
        CapHeader::make(header.get_type(), header.get_rights(),
                        header.get_flags() & ~CapFlags::Original, generation, object)
            .raw(),
        std::memory_order_relaxed);
    copy->used[i / 64] |= std::uint64_t{1} << (i % 64);
    ++copied;
  }

  // Slot 0 of node 0 would be the null ID, so it is never handed out, here as anywhere.
  if (n == 0) {
    copy->used[0] |= 1;
  }

  bool full = true;
  for (const std::uint64_t word : copy->used) {
    full &= word == ~std::uint64_t{0};
  }

  // Published whole: the store is a release, and lookups load the node with an acquire.
  dest.m_nodes[n].store(copy);
  dest.m_node_count = n + 1;
  if (!full) {
    dest.m_room[n / 64] |= std::uint64_t{1} << (n % 64);
  }

  dest.m_active.store(dest.m_active.load(std::memory_order_relaxed) + copied,
                      std::memory_order_relaxed);
  return Error::Success;
}
}  // namespace kernel::core::ipc
