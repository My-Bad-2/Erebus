#pragma once

#include <atomic>
#include <expected>

#include "memory/heap.hpp"
#include "memory/pmm.hpp"
#include "memory/quota.hpp"
#include "memory/vmm/pagemap/flags.hpp"
#include "ref_counter.hpp"
#include "utils/hashmap.hpp"

namespace kernel::memory::vmm {
enum class VMAType : std::uint8_t;
struct VMArea;

namespace rmap {
class Walker;
}  // namespace rmap

class VMObject {
  RefCount m_refs;
  VMAType m_type;
  PageSize m_page_size;
  pmm::PageMobility m_mobility;
  std::atomic<bool> m_pinned{false};
  std::atomic<std::size_t> m_max_pages;

  // Pages missing here are looked up in the parent.
  VMObject* m_shadow_parent{nullptr};

  // Physical addresses are stored with bit 0 set, so frame 0 isn't mistaken for "not present".
  struct PhysToken {};
  utils::FastHashMap<std::uint64_t, PhysToken, 4> m_pages;

  // For an object made for user code: all it may come to hold, counted until it is gone.
  QuotaCharge m_commit{};

  // Under m_lock: the VMAs that map this object, and the shadows made from it.
  mutable utils::QSpinlock m_lock;
  VMArea* m_mappings{nullptr};
  VMObject* m_children{nullptr};
  VMObject* m_next_sibling{nullptr};  // In the parent's list, under the parent's lock.
  VMObject* m_prev_sibling{nullptr};

  static inline heap::KmemCache* s_cache = nullptr;

  // What a slot holds while its page moves: odd, like every token, and never a page address.
  [[nodiscard]] static PhysToken* migrating() noexcept {
    return reinterpret_cast<PhysToken*>(std::uintptr_t{3});
  }

  [[nodiscard]] static PhysicalAddress unpack(const PhysToken* token) noexcept {
    return PhysicalAddress{reinterpret_cast<std::uintptr_t>(token) & ~std::uintptr_t{1}};
  }

  [[nodiscard]] static PhysToken* pack(const PhysicalAddress addr) noexcept {
    return reinterpret_cast<PhysToken*>(addr.value() | 1);
  }

  // What lookup_local() and lookup_inherited() can find.
  struct Slot {
    enum class State : std::uint8_t { Absent, Present, Migrating } state;
    PhysicalAddress page;
  };

  VMObject(VMAType type, PageSize page_size, std::size_t max_pages,
           pmm::PageMobility mobility) noexcept;
  ~VMObject() noexcept;

  [[nodiscard]] std::uint8_t page_order() const noexcept;
  [[nodiscard]] Slot lookup_local(std::size_t page_offset) const noexcept;
  [[nodiscard]] Slot lookup_inherited(std::size_t page_offset) const noexcept;
  [[nodiscard]] std::expected<PhysicalAddress, Error> install(std::size_t page_offset,
                                                              PhysicalAddress page) noexcept;

  // The last reference went: lets go of the pages and the parent now, and of the memory once
  // nobody can be looking at it.
  void release() noexcept;

  friend class rmap::Walker;

 public:
  VMObject(const VMObject&) = delete;
  VMObject& operator=(const VMObject&) = delete;

  static void initialize_cache() noexcept;

  [[nodiscard]] static VMObject* create(
      VMAType type, PageSize page_size, std::size_t max_pages,
      pmm::PageMobility mobility = pmm::PageMobility::Movable) noexcept;

  // Requires: the caller holds a reference already.
  void add_ref() noexcept { m_refs.add_ref(); }
  [[nodiscard]] bool try_add_ref() noexcept { return m_refs.try_add_ref(); }
  void drop_ref() noexcept;

  void expand_max_pages(std::size_t new_max_pages) noexcept;
  void adopt_commit(QuotaCharge&& charge) noexcept { m_commit = std::move(charge); }
  void commit_less(const std::size_t bytes) noexcept { m_commit.shrink(bytes); }
  [[nodiscard]] std::expected<void, Error> commit_more(const std::size_t bytes) noexcept {
    return m_commit.grow(bytes);
  }

  [[nodiscard]] VMObject* shadow_parent() const noexcept { return m_shadow_parent; }
  [[nodiscard]] PageSize page_size() const noexcept { return m_page_size; }
  [[nodiscard]] pmm::PageMobility mobility() const noexcept { return m_mobility; }

  void pin() noexcept;
  [[nodiscard]] bool pinned() const noexcept { return m_pinned.load(std::memory_order_acquire); }
  [[nodiscard]] VMObject* create_shadow_clone() noexcept;
  [[nodiscard]] std::expected<PhysicalAddress, Error> get_page(std::size_t page_offset) noexcept;
  [[nodiscard]] std::expected<PhysicalAddress, Error> resolve_cow_fault(
      std::size_t page_offset) noexcept;

  // Requires: the VMA's range is set, and its address space's writer is held.
  void attach(VMArea* vma) noexcept;

  // Requires: nothing of the VMA is mapped anymore, as a walker that cannot find it would leave
  // what is.
  void detach(VMArea* vma) noexcept;

  // Requires: vma is attached here, and its address space's writer is held.
  void move_mapping(VMArea* vma, VirtualAddress start, VirtualAddress end,
                    std::size_t object_offset) const noexcept;
  void split_mapping(VMArea* lower, VMArea* upper, VirtualAddress split_point) noexcept;
  void hand_mapping_to_shadow(VMArea* vma, VMObject* shadow) noexcept;
};
}  // namespace kernel::memory::vmm
