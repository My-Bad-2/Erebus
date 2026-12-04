#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include "memory/quota.hpp"
#include "memory/vmm/pagemap/flags.hpp"
#include "memory/vmm/pagemap/tlb.hpp"
#include "utils/bplus_tree.hpp"
#include "utils/lock.hpp"

namespace kernel::memory::vmm {
enum class VMAType : std::uint8_t {
  Anonymous,
  FileBacked,
  SharedIPC,
  HardwareMMIO,
};

enum class NUMAPolicy : std::uint8_t {
  StrictLocal = 0,
  Interleave = 1,
  FirstTouch = 2,
};

class VMAFlags {
  std::uint64_t m_data;

 public:
  constexpr explicit VMAFlags(const std::uint64_t val = 0) : m_data(val) {}
  [[nodiscard]] std::uint64_t raw() const noexcept { return m_data; }

  void clear() noexcept { m_data = 0; }

  BF_RW(AccessFlags, access, 0, 16)
  BF_RW(CacheMode, cache, 16, 3)
  BF_RW(PageSize, page_size, 19, 2)
  BF_RW(VMAType, type, 21, 4)
  BF_RW(NUMAPolicy, numa, 25, 3)

  BF_BIT_RW(is_locked, 28)  // Excluded from swap
  BF_BIT_RW(is_wired, 29)   // Pinned in memory and never faulted in (MMIO, aliases)

  BF_RW(std::uint8_t, pkey, 30, 4)  // Protection key
};

class AddressSpace;

struct alignas(std::hardware_destructive_interference_size) VMArea {
  VirtualAddress start;
  VirtualAddress end;

  VMObject* vm_object;
  std::size_t object_offset;
  VMAFlags flags;

  AddressSpace* space;  // The address space it is part of.

  VMArea* next_vma;
  VMArea* prev_vma;

  // In vm_object's list of mappings, under its lock.
  VMArea* next_mapping;
  VMArea* prev_mapping;

  std::uint32_t preferred_numa_node;
  std::uint32_t fault_count;

  [[nodiscard]] bool contains(const VirtualAddress addr) const noexcept {
    return addr.value() >= start.value() && addr.value() < end.value();
  }

  [[nodiscard]] std::size_t size_bytes() const noexcept { return end.value() - start.value(); }
  [[nodiscard]] std::size_t page_bytes() const noexcept {
    return get_page_bytes(flags.get_page_size());
  }

  [[nodiscard]] std::optional<VirtualAddress> address_of(const std::size_t index) const noexcept {
    const std::size_t pages = size_bytes() / page_bytes();
    if (index < object_offset || index - object_offset >= pages) {
      return std::nullopt;
    }

    return start + static_cast<VirtualAddress::OffsetType>((index - object_offset) * page_bytes());
  }
};

class AddressSpace {
  static inline heap::KmemCache* s_vma_cache = nullptr;

  static constexpr std::size_t MAX_STACK_BYTES = 4 * PAGE_SIZE_2MB;

  // m_as_lock already serializes every access, so the tree goes without a lock of its own.
  utils::BPlusTree<std::uint64_t, VMArea*, 256, utils::NullLock> m_vma_tree;

  VMArea* m_vma_list_head{nullptr};
  VMArea* m_vma_list_tail{nullptr};

  PageMap m_pagemap;
  mutable utils::RWLock m_as_lock;

  // Whether faults may take the lock-free path (docs/memory.md). Starts closed: nobody faults in
  // a new address space, so filling it in need not wait.
  std::atomic<bool> m_fast_faults{false};

  // Held by a writer from before it closes the fast path until it is done, so that writers take
  // turns and a fault can tell whether one is about. Faults never wait for it.
  utils::QSpinlock m_writers{};

  // What every writer holds: m_writers, the fast path closed and waited out, then m_as_lock
  // exclusively. Preemption is off throughout, as for the lock alone.
  class [[nodiscard]] WriteGuard {
   public:
    explicit WriteGuard(AddressSpace& space) noexcept;
    ~WriteGuard() noexcept;

    WriteGuard(const WriteGuard&) = delete;
    WriteGuard& operator=(const WriteGuard&) = delete;

   private:
    AddressSpace& m_space;
  };

  // Opens the fast path, unless a writer is about. Requires: m_as_lock is held shared.
  void open_fast_faults() noexcept;

  // Where find_free_gap() hands out addresses: [start, limit), next try at bump.
  struct Region {
    VirtualAddress start;
    VirtualAddress limit;
    VirtualAddress bump;
  };

  Region m_heap_region;
  Region m_mmap_region;

  // What memory filled in on demand here counts against. See set_quota().
  QuotaRef m_quota{};

  [[nodiscard]] static VMArea* allocate_vma() noexcept;
  static void release_vma(VMArea* vma) noexcept;

  [[nodiscard]] VMArea* find_vma(VirtualAddress addr) const noexcept;
  [[nodiscard]] bool range_is_free(VirtualAddress start, VirtualAddress end) const noexcept;
  [[nodiscard]] VirtualAddress first_fit(VirtualAddress from, VirtualAddress limit,
                                         std::size_t size_bytes,
                                         std::size_t alignment) const noexcept;
  [[nodiscard]] VirtualAddress find_free_gap(std::size_t size_bytes, std::size_t alignment,
                                             bool is_heap = false) noexcept;
  void link_vma(VMArea* new_vma) noexcept;
  void unlink_vma(VMArea* vma) noexcept;
  void release_vma_locked(VMArea* vma) noexcept;
  auto split_vma(VMArea* vma, VirtualAddress split_point) noexcept -> std::expected<VMArea*, Error>;
  [[nodiscard]] auto isolate_range(VirtualAddress start, VirtualAddress end) noexcept
      -> std::expected<VMArea*, Error>;

  [[nodiscard]] static bool can_merge(const VMArea* left, const VMArea* right) noexcept;
  void absorb_next(VMArea* left) noexcept;
  void coalesce_range(VMArea* last, VirtualAddress start) noexcept;

  [[nodiscard]] auto expand_stack_locked(VirtualAddress fault_addr) noexcept
      -> std::expected<VMArea*, Error>;

  // Requires: writers kept out, by m_as_lock or by the fast path being open in the caller's read
  // section (see handle_page_fault()).
  [[nodiscard]] auto resolve_vma_fault_locked(VMArea* vma, VirtualAddress fault_addr,
                                              AccessFlags fault_type) noexcept
      -> std::expected<void, Error>;

  // resolve_vma_fault_locked() that also waits for a moving page to land.
  // Requires: as for that, and not in a read section, which the move waits for.
  [[nodiscard]] auto resolve_vma_fault_waiting(VMArea* vma, VirtualAddress fault_addr,
                                               AccessFlags fault_type) noexcept
      -> std::expected<void, Error>;

  // handle_page_fault(), but saying WouldBlock for a page that is moving rather than retrying.
  [[nodiscard]] auto handle_page_fault_once(VirtualAddress fault_addr,
                                            AccessFlags fault_type) noexcept
      -> std::expected<void, Error>;

  // Direct compaction for a fault at fault_addr that found no free block for its huge page.
  // Returns whether there is one now, which is worth another try.
  [[nodiscard]] bool compact_for(VirtualAddress fault_addr) const noexcept;

  // The zone an object made here takes its pages from. Kernel memory never moves: code runs on it
  // and points into it with nothing that a move could fix up, so only user memory is Movable.
  [[nodiscard]] pmm::PageMobility object_mobility() const noexcept {
    return m_heap_region.start.is_upper_half() ? pmm::PageMobility::Unmovable
                                               : pmm::PageMobility::Movable;
  }

  // Where the byte at addr is in the direct map, faulted in for access first if need be.
  // Requires: as for resolve_vma_fault_locked(), for as long as the pointer is used.
  [[nodiscard]] auto reach_locked(VMArea* vma, VirtualAddress addr, AccessFlags access) noexcept
      -> std::expected<std::byte*, Error>;

  // Runs use on the direct-map view of the page at addr, with writers kept out from before
  // the page is looked up until use returns. See write_bytes().
  template <typename Use>
  [[nodiscard]] auto with_page(VirtualAddress addr, AccessFlags access, Use&& use) noexcept
      -> std::expected<void, Error>;

 public:
  // Check pagemap().has_root() before using one made this way; create() does that for you.
  explicit AddressSpace(VirtualAddress base_addr) noexcept;
  ~AddressSpace() noexcept;

  // An address space on the heap, to give back with destroy(). OutOfMemory if there was no memory
  // for it or its top-level page table.
  [[nodiscard]] static std::expected<AddressSpace*, Error> create(
      VirtualAddress base_addr) noexcept;
  static void destroy(AddressSpace* space) noexcept;

  AddressSpace(const AddressSpace&) = delete;
  AddressSpace& operator=(const AddressSpace&) = delete;

  static void initialize() noexcept;
  [[nodiscard]] PageMap& pagemap() noexcept { return m_pagemap; }

  // Requires: nothing was allocated yet.
  void set_quota(Quota* const quota) noexcept { m_quota = QuotaRef::share(quota); }
  [[nodiscard]] Quota* quota() const noexcept { return m_quota.get(); }

  [[nodiscard]] auto alloc(std::size_t size_bytes, AccessFlags access,
                           CacheMode cache = CacheMode::WriteBack,
                           PageSize page_size = PageSize::Size4K, VMAType type = VMAType::Anonymous,
                           std::uint8_t pkey = 0, VirtualAddress hint = VirtualAddress{}) noexcept
      -> std::expected<VirtualAddress, Error>;

  [[nodiscard]] auto free(VirtualAddress addr) noexcept -> std::expected<void, Error>;
  [[nodiscard]] auto free_if_object(VirtualAddress addr, const VMObject* expected_obj) noexcept
      -> std::expected<void, Error>;
  [[nodiscard]] auto free_containing(VirtualAddress addr) noexcept -> std::expected<void, Error>;

  [[nodiscard]] auto realloc(VirtualAddress old_addr, std::size_t new_size) noexcept
      -> std::expected<VirtualAddress, Error>;
  [[nodiscard]] auto protect(VirtualAddress addr, std::size_t size_bytes,
                             AccessFlags new_flags) noexcept -> std::expected<void, Error>;

  auto map_mmio(PhysicalAddress phys_base, std::size_t size_bytes,
                AccessFlags access = AccessFlags::Read | AccessFlags::Write | AccessFlags::Mmio,
                CacheMode cache = CacheMode::Uncacheable, PageSize page_size = PageSize::Size4K,
                std::uint8_t pkey = 0, VirtualAddress hint = VirtualAddress{}) noexcept
      -> std::expected<VirtualAddress, Error>;

  [[nodiscard]] auto lock_memory(VirtualAddress addr, std::size_t size_bytes) noexcept
      -> std::expected<void, Error>;
  [[nodiscard]] auto unlock_memory(VirtualAddress addr, std::size_t size_bytes) noexcept
      -> std::expected<void, Error>;

  [[nodiscard]] auto clone_into(AddressSpace& child) noexcept -> std::expected<void, Error>;
  [[nodiscard]] auto map_object(VMObject* existing_obj, std::size_t size_bytes,
                                std::size_t obj_offset_pages, AccessFlags access,
                                CacheMode cache = CacheMode::WriteBack,
                                PageSize page_size = PageSize::Size4K,
                                VMAType type = VMAType::SharedIPC, std::uint8_t pkey = 0,
                                VirtualAddress hint = VirtualAddress{}) noexcept
      -> std::expected<VirtualAddress, Error>;

  [[nodiscard]] auto create_alias(VirtualAddress addr, std::size_t size_bytes,
                                  AccessFlags alias_flags) noexcept
      -> std::expected<VirtualAddress, Error>;
  [[nodiscard]] auto destroy_alias(const VirtualAddress alias_addr) noexcept
      -> std::expected<void, Error> {
    return free(alias_addr);
  }

  [[nodiscard]] auto evict_page(VirtualAddress addr) noexcept -> std::expected<void, Error>;
  [[nodiscard]] auto handle_page_fault(VirtualAddress fault_addr, AccessFlags fault_type) noexcept
      -> std::expected<void, Error>;
  [[nodiscard]] auto write_bytes(VirtualAddress dest, std::span<const std::byte> bytes) noexcept
      -> std::expected<void, Error>;
  [[nodiscard]] auto read_bytes(VirtualAddress src, std::span<std::byte> out) noexcept
      -> std::expected<void, Error>;

  template <typename Func>
    requires std::invocable<Func, const VMArea&>
  void for_each_vma(Func&& callback) const noexcept {
    utils::SharedPreemptGuard guard(m_as_lock);

    for (const VMArea* curr = m_vma_list_head; curr; curr = curr->next_vma) {
      callback(*curr);
    }
  }
};

AddressSpace* kernel_space() noexcept;

using UserSpaceLookup = AddressSpace* (*)() noexcept;
void set_user_space_lookup(UserSpaceLookup lookup) noexcept;
[[nodiscard]] std::expected<VirtualAddress, Error> map_device_registers(PhysicalAddress phys,
                                                                        std::size_t size) noexcept;
[[nodiscard]] bool is_kernel_device(PhysicalAddress phys, std::size_t size) noexcept;
}  // namespace kernel::memory::vmm
