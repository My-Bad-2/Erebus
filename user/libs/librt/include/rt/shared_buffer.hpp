#pragma once

#include <array>
#include <containers/avl_tree.hpp>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <new>
#include <utility>

#include "rt/rpc.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"
#include "sys/syscalls.hpp"

namespace user::rt {
struct RegisterBufferReq {
  std::uint64_t size_bytes{0};
  std::uint8_t writable{0};
  std::array<std::uint8_t, 7> reserved{};
};
static_assert(rpc::Payload<RegisterBufferReq>);

struct BufferReply {
  std::uint32_t buf_id{0};
};
static_assert(rpc::Payload<BufferReply>);

struct BufferIdReq {
  std::uint32_t buf_id{0};
};
static_assert(rpc::Payload<BufferIdReq>);

struct SharedBufferSlot : ulib::AvlNode {
  std::uint64_t owner_badge{0};
  std::uint32_t id{0};
  sys::CapId vmo{sys::NULL_CAP};
  std::byte* ptr{nullptr};
  std::size_t size{0};
  bool writable{false};
};

class SharedBufferTable {
  struct Traits {
    [[nodiscard]] static bool less(const SharedBufferSlot& a, const SharedBufferSlot& b) noexcept {
      return a.owner_badge != b.owner_badge ? a.owner_badge < b.owner_badge : a.id < b.id;
    }
  };

  using Tree = ulib::AvlTree<SharedBufferSlot, Traits>;

  Tree m_tree{};
  std::size_t m_count{0};
  std::uint32_t m_next_id{1};

  [[nodiscard]] std::uint32_t alloc_id(std::uint64_t owner) noexcept {
    while (true) {
      const std::uint32_t id = m_next_id++;
      if (id != 0 && find(owner, id) == nullptr) {
        return id;
      }
    }
  }

  static void release_slot(SharedBufferSlot* slot) noexcept {
    if (slot->ptr != nullptr) {
      (void)sys::mem::unmap(slot->ptr);
    }

    if (!slot->vmo.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, slot->vmo);
    }

    delete slot;
  }

 public:
  SharedBufferTable() noexcept = default;
  SharedBufferTable(const SharedBufferTable&) = delete;
  SharedBufferTable& operator=(const SharedBufferTable&) = delete;

  ~SharedBufferTable() noexcept { clear(); }

  [[nodiscard]] std::size_t size() const noexcept { return m_count; }

  [[nodiscard]] SharedBufferSlot* find(std::uint64_t owner, std::uint32_t id) noexcept {
    struct Key {
      std::uint64_t badge;
      std::uint32_t id;
    } const key{owner, id};

    SharedBufferSlot* slot =
        m_tree.lower_bound(key, [](const SharedBufferSlot& item, const Key& k) noexcept {
          return item.owner_badge != k.badge ? item.owner_badge < k.badge : item.id < k.id;
        });
    return (slot != nullptr && slot->owner_badge == owner && slot->id == id) ? slot : nullptr;
  }

  // Consumes `vmo` (removes it on failure). Caller checks capacity/quota before calling.
  [[nodiscard]] sys::Result<SharedBufferSlot*> insert(std::uint64_t owner, sys::CapId vmo,
                                                      std::uint64_t size_bytes,
                                                      bool writable) noexcept {
    auto* slot = new (std::nothrow_t{}) SharedBufferSlot{};
    if (slot == nullptr) [[unlikely]] {
      (void)sys::cap::remove(sys::NULL_CAP, vmo);
      return std::unexpected(sys::Error::OutOfMemory);
    }

    const auto access = writable ? sys::AccessFlags::ReadWrite : sys::AccessFlags::Read;
    const std::size_t pages = static_cast<std::size_t>(size_bytes / sys::PAGE_SIZE);
    const auto mapped = sys::mem::map_object(vmo, access, 0, pages);
    if (!mapped) [[unlikely]] {
      delete slot;
      (void)sys::cap::remove(sys::NULL_CAP, vmo);
      return std::unexpected(mapped.error());
    }

    slot->owner_badge = owner;
    slot->id = alloc_id(owner);
    slot->vmo = vmo;
    slot->ptr = static_cast<std::byte*>(*mapped);
    slot->size = static_cast<std::size_t>(size_bytes);
    slot->writable = writable;

    m_tree.insert(*slot);
    ++m_count;
    return slot;
  }

  void erase(SharedBufferSlot* slot) noexcept {
    m_tree.erase(*slot);
    --m_count;
    release_slot(slot);
  }

  template <typename BeforeErase>
  void release_owner(std::uint64_t owner, BeforeErase&& before_erase) noexcept {
    while (true) {
      SharedBufferSlot* slot =
          m_tree.lower_bound(owner, [](const SharedBufferSlot& item, std::uint64_t key) noexcept {
            return item.owner_badge < key;
          });
      if (slot == nullptr || slot->owner_badge != owner) {
        break;
      }

      before_erase(slot);
      erase(slot);
    }
  }

  void clear() noexcept {
    while (SharedBufferSlot* slot = m_tree.first()) {
      m_tree.erase(*slot);
      release_slot(slot);
    }

    m_count = 0;
  }
};
}  // namespace user::rt
