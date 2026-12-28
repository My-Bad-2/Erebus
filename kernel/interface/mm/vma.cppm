module;

#include <macros/bitfield.hpp>

export module erebus.kernel:vma;

import std;
export import :base;
export import :vm;
export import :thread;
export import :percpu;
export import :pagemap_detail;
export import :sched_core;
export import :sched_sync;
export import :heap_rcu;
export import :pmm;

export namespace kernel::memory {
class Shrinker {
 public:
  using Callback = std::size_t (*)(std::uint32_t node_id, void* context) noexcept;

  constexpr Shrinker(Callback callback, void* context) noexcept
      : m_callback(callback), m_context(context) {}

  Shrinker(const Shrinker&) = delete;
  Shrinker& operator=(const Shrinker&) = delete;

 private:
  friend void register_shrinker(Shrinker& shrinker) noexcept;
  friend void unregister_shrinker(const Shrinker& shrinker) noexcept;
  friend std::size_t run_shrinkers(std::uint32_t node_id) noexcept;

  Callback m_callback;
  void* m_context;

  // The next one in the registry. Walks follow it without a lock, so one that was taken off keeps
  // pointing on to the rest until unregister_shrinker() is done waiting.
  utils::rcu::Ptr<Shrinker> m_next{};
};

void register_shrinker(Shrinker& shrinker) noexcept;

// Requires: the caller can sleep, and is not a shrinker: a walk would be waiting for itself.
void unregister_shrinker(const Shrinker& shrinker) noexcept;

// Requires: the calling thread can sleep.
std::size_t run_shrinkers(std::uint32_t node_id) noexcept;
}  // namespace kernel::memory

export namespace kernel::memory::vmm {
enum class IoPteFormat : std::uint8_t {
  IntelSecondLevel,
  FirstStage,  // The CPU's own format: VT-d first stage, AMD-Vi guest (v2) tables.
  AmdV1,
};

enum class IoAccess : std::uint8_t {
  Read = 1u << 0,
  Write = 1u << 1,
  ReadWrite = Read | Write,
};

class IoPageTable {
  PhysicalAddress m_root{};
  IoPteFormat m_format;
  std::uint8_t m_levels;
  bool m_coherent;
  mutable utils::QSpinlock m_lock{};

  template <IoPteFormat Fmt, bool Coherent>
  friend struct IoPageTableOps;

  IoPageTable(IoPteFormat format, std::uint8_t levels, bool coherent) noexcept
      : m_format(format), m_levels(levels), m_coherent(coherent) {}

  void free_tree(PhysicalAddress table, std::uint8_t level) noexcept;

 public:
  [[nodiscard]] static std::expected<IoPageTable*, Error> create(IoPteFormat format,
                                                                 std::uint8_t levels,
                                                                 bool coherent) noexcept;

  // Requires: no IOMMU walks the tree anymore.
  ~IoPageTable() noexcept;

  IoPageTable(const IoPageTable&) = delete;
  IoPageTable& operator=(const IoPageTable&) = delete;

  [[nodiscard]] PhysicalAddress root() const noexcept { return m_root; }
  [[nodiscard]] std::uint8_t levels() const noexcept { return m_levels; }
  [[nodiscard]] std::uint64_t limit() const noexcept {
    return std::uint64_t{1} << (12 + 9 * m_levels);
  }

  [[nodiscard]] std::expected<void, Error> map(std::uint64_t iova, PhysicalAddress phys,
                                               std::size_t bytes, IoAccess access) noexcept;
  std::size_t unmap(std::uint64_t iova, std::size_t bytes) noexcept;
  [[nodiscard]] std::optional<PhysicalAddress> translate(std::uint64_t iova) const noexcept;
};
}  // namespace kernel::memory::vmm

export namespace kernel::memory::vmm {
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
    return PhysicalAddress{reinterpret_cast<std::uintptr_t>(token) & ~1ul};
  }

  [[nodiscard]] static PhysToken* pack(PhysicalAddress addr) noexcept {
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
  void commit_less(std::size_t bytes) noexcept { m_commit.shrink(bytes); }
  [[nodiscard]] std::expected<void, Error> commit_more(std::size_t bytes) noexcept {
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

namespace rmap {
[[nodiscard]] std::expected<void, Error> unmap_object_range(VMObject* owner, std::size_t first_page,
                                                            std::size_t pages,
                                                            bool discard_pages) noexcept;
}  // namespace rmap
}  // namespace kernel::memory::vmm

export namespace kernel::memory::vmm {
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
  constexpr explicit VMAFlags(std::uint64_t val = 0) : m_data(val) {}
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

  [[nodiscard]] bool contains(VirtualAddress addr) const noexcept {
    return addr.value() >= start.value() && addr.value() < end.value();
  }

  [[nodiscard]] std::size_t size_bytes() const noexcept { return end.value() - start.value(); }
  [[nodiscard]] std::size_t page_bytes() const noexcept {
    return get_page_bytes(flags.get_page_size());
  }

  [[nodiscard]] std::optional<VirtualAddress> address_of(std::size_t index) const noexcept {
    std::size_t pages = size_bytes() / page_bytes();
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
  void set_quota(Quota* quota) noexcept { m_quota = QuotaRef::share(quota); }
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
  [[nodiscard]] auto destroy_alias(VirtualAddress alias_addr) noexcept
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
