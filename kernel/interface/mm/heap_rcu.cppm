module;

#include <macros/assert.hpp>

export module erebus.kernel:heap_rcu;

export import erebus.base;
export import erebus.containers;
import erebus.libc;
import std;
export import :base;
export import :hal_cpu_io;
export import :hal_patch_irq;
export import :hal_core;
export import :hal_drivers;
export import :vm;
export import :thread;
export import :percpu;
export import :pagemap_detail;
export import :sched_core;
export import :sched_sync;

export namespace kernel::memory::heap {
enum class CacheFlags : std::uint8_t {
  None = 0,
  RedZone = 1 << 0,  // Guard word after every object, checked on free (catches overruns).
  Poison = 1 << 1,   // Fill freed objects with a pattern, checked on alloc (catches UAF).
};
}  // namespace kernel::memory::heap

export template <>
struct erebus::enable_bitmask_ops<kernel::memory::heap::CacheFlags> : std::true_type {};

export namespace kernel::memory::heap {
using klib::has_flag;

struct alignas(std::hardware_destructive_interference_size) CpuCache {
  void* local_freelist{nullptr};  // Objects of `page` freed by this CPU.
  char* bump_ptr{nullptr};        // Next never-used object of `page`.
  std::uintptr_t slab_base{1};    // Virtual base of `page`, or 1 when inactive.
  std::uint16_t bump_left{0};     // Never-used objects left after `bump_ptr`.

  std::uint8_t partial_count{0};
  pmm::Page* page{nullptr};         // Active (frozen) slab.
  pmm::Page* cpu_partial{nullptr};  // Frozen slabs with remote frees, linked by next_partial.

  static constexpr std::uint8_t MAX_CPU_PARTIAL = 4;

  [[nodiscard, gnu::always_inline]] void* alloc(std::uint32_t object_size,
                                                std::uint32_t free_offset) noexcept {
    if (void* obj = local_freelist) [[likely]] {
      local_freelist = *reinterpret_cast<void**>(static_cast<char*>(obj) + free_offset);
      if (local_freelist) {
        __builtin_prefetch(static_cast<char*>(local_freelist) + free_offset, 1, 0);
      }

      return obj;
    }

    if (bump_left > 0) [[likely]] {
      void* obj = bump_ptr;
      bump_ptr += object_size;
      bump_left--;
      if (bump_left > 0) {
        __builtin_prefetch(bump_ptr, 1, 0);
      }

      return obj;
    }

    return nullptr;
  }
};

struct alignas(std::hardware_destructive_interference_size) NodeCache {
  utils::QSpinlock lock;
  std::uint32_t num_partial{0};
  pmm::Page* partial_head{nullptr};  // Mostly empty slabs, the best ones to allocate from.
  pmm::Page* partial_tail{nullptr};  // Mostly full slabs.

  static constexpr std::uint32_t MIN_PARTIAL_PAGES = 8;
};

class alignas(std::hardware_destructive_interference_size) KmemCache {
  std::span<CpuCache> m_cpu_caches;
  std::uintptr_t m_slab_mask;
  std::uint32_t m_size;         // Stride between objects: obj_size + red zone / link, aligned.
  std::uint32_t m_free_offset;  // Offset of intrusive freelist pointer (after obj when ctor set).
  std::uint32_t m_size_recip;   // ceil(2^32 / m_size) for division-free index_of().
  std::uint32_t m_obj_size;     // Size the user asked for.
  std::uint8_t m_order;         // Slab size is PAGE_SIZE << m_order.
  CacheFlags m_flags;

  std::span<NodeCache> m_node_caches;
  std::atomic<KmemCache*> m_next_cache{nullptr};
  void (*m_ctor)(void*);

  static constexpr std::uint8_t POISON_FREE_BYTE = 0x6B;
  static constexpr std::uint64_t REDZONE_MAGIC = 0xDEADBEEFCAFEBABE;

  [[nodiscard, gnu::always_inline]] void** free_link(void* obj) const noexcept {
    return reinterpret_cast<void**>(static_cast<char*>(obj) + m_free_offset);
  }

  [[nodiscard, gnu::cold, gnu::noinline]] std::expected<void*, Error> refill(
      CpuCache& cpu) noexcept;
  [[gnu::cold, gnu::noinline]] void free_slow(void* obj, std::uint32_t cpu_id) noexcept;
  [[nodiscard]] void* claim_remote_objects(CpuCache& cpu, pmm::Page* page) const noexcept;
  [[nodiscard]] std::expected<pmm::Page*, Error> new_slab() noexcept;
  void deactivate_slab(CpuCache& cpu) noexcept;
  void release_slab(pmm::Page* page) const noexcept;

  void publish_partial(pmm::Page* page) noexcept;
  [[nodiscard]] pmm::Page* pop_from_node_partial(std::uint32_t node_id) noexcept;
  static void link_partial_locked(NodeCache& node, pmm::Page* slab, bool front) noexcept;
  static void unlink_partial_locked(NodeCache& node, pmm::Page* slab) noexcept;

  // What shrink_node() is made of. The flushes run on every CPU of the node, with interrupts off.
  void flush_cpu_partials_local() noexcept;
  static void flush_cpu_partials_of(void* cache) noexcept;
  static void flush_every_cpu_partial(void*) noexcept;
  void unfreeze(pmm::Page* slab) noexcept;
  [[nodiscard]] std::size_t trim_node(std::uint32_t node_id) noexcept;

  static void add_to_cache_list(KmemCache* cache) noexcept;

  // Calls fn on every cache there is. Requires: in an RCU read section. Only slub.cpp uses it.
  template <typename Fn>
  static void for_each_cache(Fn&& fn) noexcept;

  friend std::size_t shrink_node(std::uint32_t node_id) noexcept;
  friend void initialize() noexcept;

  [[nodiscard]] pmm::Page* slab_of(const void* obj) const noexcept;
  [[nodiscard]] std::uint16_t index_of(const pmm::Page* slab, const void* obj) const noexcept;
  [[nodiscard]] void* object_at(const pmm::Page* slab, std::uint16_t idx) const noexcept;

 public:
  constexpr KmemCache(std::uint32_t obj_size, std::uint32_t size, std::uint8_t order,
                      CacheFlags flags, void (*ctor)(void*), std::span<CpuCache> cpus,
                      std::span<NodeCache> nodes, std::uint32_t free_offset = 0) noexcept
      : m_cpu_caches(cpus),
        m_slab_mask(~((std::uintptr_t{1} << (12 + order)) - 1)),
        m_size(size),
        m_free_offset(free_offset),
        m_size_recip(static_cast<std::uint32_t>(((std::uint64_t{1} << 32) + size - 1) / size)),
        m_obj_size(obj_size),
        m_order(order),
        m_flags(flags),
        m_node_caches(nodes),
        m_ctor(ctor) {}

  KmemCache(const KmemCache&) = delete;
  KmemCache& operator=(const KmemCache&) = delete;

  [[nodiscard]] static std::expected<KmemCache*, Error> create(
      std::uint32_t obj_size, std::uint32_t alignment, CacheFlags flags = CacheFlags::None,
      void (*ctor)(void*) = nullptr) noexcept;

  // Requires: no CPU is using the cache any more. Objects still allocated are leaked (and
  // reported). The caller is not in an RCU read section, which that would wait for.
  void destroy() noexcept;

  // Requires: the calling thread can wait for other CPUs, and the cache stays alive meanwhile.
  std::size_t shrink_node(std::uint32_t node_id) noexcept;

  [[nodiscard]] std::uint32_t size() const noexcept { return m_size; }
  [[nodiscard]] std::uint32_t obj_size() const noexcept { return m_obj_size; }

  [[nodiscard, gnu::always_inline]] std::expected<void*, Error> alloc() noexcept {
    utils::IrqDisableGuard irq_guard;
    CpuCache& cpu = m_cpu_caches[hw::percpu::id()];

    if (void* obj = cpu.alloc(m_size, m_free_offset)) [[likely]] {
      if (has_flag(m_flags, CacheFlags::Poison)) [[unlikely]] {
        check_poison(obj);
      }

      return obj;
    }

    auto obj = refill(cpu);
    if (obj && has_flag(m_flags, CacheFlags::Poison)) [[unlikely]] {
      check_poison(*obj);
    }

    return obj;
  }

  [[gnu::always_inline]] void free(void* obj) noexcept {
    if (static_cast<std::uint8_t>(m_flags) != 0) [[unlikely]] {
      check_redzone(obj);
      apply_poison(obj);
    }

    utils::IrqDisableGuard irq_guard;
    std::uint32_t cpu_id = hw::percpu::id();
    CpuCache& cpu = m_cpu_caches[cpu_id];

    if ((reinterpret_cast<std::uintptr_t>(obj) & m_slab_mask) == cpu.slab_base) [[likely]] {
      *free_link(obj) = cpu.local_freelist;
      cpu.local_freelist = obj;
      return;
    }

    free_slow(obj, cpu_id);
  }

  void apply_poison(void* obj) const noexcept {
    if (!has_flag(m_flags, CacheFlags::Poison)) {
      return;
    }

    // The first word is the free list link, so it cannot carry the pattern.
    if (m_obj_size > sizeof(void*)) {
      std::memset(static_cast<char*>(obj) + sizeof(void*), POISON_FREE_BYTE,
                  m_obj_size - sizeof(void*));
    }
  }

  void check_poison(void* obj) const noexcept {
    if (!has_flag(m_flags, CacheFlags::Poison)) {
      return;
    }

    std::size_t payload = m_obj_size > sizeof(void*) ? m_obj_size - sizeof(void*) : 0;
    const auto* mem = static_cast<const std::uint8_t*>(obj) + sizeof(void*);

    for (std::size_t i = 0; i < payload; ++i) {
      if (mem[i] != POISON_FREE_BYTE) [[unlikely]] {
        utils::logger::fatal("KmemCache: Use-After-Free detected at {} (offset {})\n", obj,
                             i + sizeof(void*));
      }
    }
  }

  // The guard word sits right after the object, so it is unaligned whenever obj_size is not a
  // multiple of 8.
  void setup_redzone(void* obj) const noexcept {
    if (!has_flag(m_flags, CacheFlags::RedZone)) {
      return;
    }

    constexpr std::uint64_t magic = REDZONE_MAGIC;
    std::memcpy(static_cast<char*>(obj) + m_obj_size, &magic, sizeof(magic));
  }

  void check_redzone(void* obj) const noexcept {
    if (!has_flag(m_flags, CacheFlags::RedZone)) {
      return;
    }

    std::uint64_t magic;
    std::memcpy(&magic, static_cast<const char*>(obj) + m_obj_size, sizeof(magic));
    if (magic != REDZONE_MAGIC) [[unlikely]] {
      utils::logger::fatal("KmemCache: Buffer overflow detected (Redzone corrupted) at {}\n", obj);
    }
  }
};

void initialize() noexcept;

// Requires: the calling thread can wait for other CPUs.
std::size_t shrink_node(std::uint32_t node_id) noexcept;
[[nodiscard]] void* kmalloc(std::size_t size, std::size_t alignment = sizeof(void*)) noexcept;
void kfree(void* obj) noexcept;
void kfree_sized(void* obj, std::size_t size) noexcept;
void kfree_sized_aligned(void* obj, std::size_t size, std::size_t alignment) noexcept;
[[nodiscard]] void* krealloc(void* ptr, std::size_t new_size,
                             std::size_t align = sizeof(void*)) noexcept;
}  // namespace kernel::memory::heap

export namespace kernel::utils {
struct KmallocAllocator {
  [[nodiscard, gnu::always_inline]] void* allocate(std::size_t bytes,
                                                   std::size_t alignment) noexcept {
    return memory::heap::kmalloc(bytes, alignment);
  }

  [[gnu::always_inline]] void deallocate(void* ptr, std::size_t bytes,
                                         std::size_t alignment) noexcept {
    if (ptr != nullptr) {
      ::operator delete(ptr, bytes, std::align_val_t{alignment});
    }
  }
};

struct SlabAllocator {
  template <std::size_t Bytes, std::size_t Align>
  [[nodiscard]] static memory::heap::KmemCache* cache_for() noexcept {
    static constinit std::atomic<memory::heap::KmemCache*> s_cache{nullptr};

    if (auto* cache = s_cache.load(std::memory_order_acquire)) [[likely]] {
      return cache;
    }

    auto created = memory::heap::KmemCache::create(static_cast<std::uint32_t>(Bytes),
                                                   static_cast<std::uint32_t>(Align));
    if (!created) {
      return nullptr;
    }

    memory::heap::KmemCache* expected = nullptr;
    if (!s_cache.compare_exchange_strong(expected, *created, std::memory_order_acq_rel,
                                         std::memory_order_acquire)) {
      (*created)->destroy();
      return expected;
    }

    return *created;
  }

  [[nodiscard, gnu::always_inline]] void* allocate(std::size_t bytes,
                                                   std::size_t alignment) noexcept {
    return KmallocAllocator{}.allocate(bytes, alignment);
  }

  [[gnu::always_inline]] void deallocate(void* ptr, std::size_t bytes,
                                         std::size_t alignment) noexcept {
    KmallocAllocator{}.deallocate(ptr, bytes, alignment);
  }

  template <std::size_t Bytes, std::size_t Align>
  [[nodiscard, gnu::always_inline]] bool prepare_fixed() noexcept {
    return cache_for<Bytes, Align>() != nullptr;
  }

  template <std::size_t Bytes, std::size_t Align>
  [[nodiscard, gnu::always_inline]] void* allocate_fixed() noexcept {
    auto* cache = cache_for<Bytes, Align>();
    if (!cache) [[unlikely]] {
      return nullptr;
    }

    auto mem = cache->alloc();
    return mem ? *mem : nullptr;
  }

  template <std::size_t Bytes, std::size_t Align>
  [[gnu::always_inline]] void deallocate_fixed(void* ptr) noexcept {
    cache_for<Bytes, Align>()->free(ptr);
  }
};

template <typename Lock>
struct PreemptRwLock {
  Lock lock{};

  struct ReadGuard : SharedPreemptGuard<Lock> {
    [[gnu::always_inline]] explicit ReadGuard(PreemptRwLock& p) noexcept
        : SharedPreemptGuard<Lock>(p.lock) {}
  };

  struct WriteGuard : ExclusivePreemptGuard<Lock> {
    [[gnu::always_inline]] explicit WriteGuard(PreemptRwLock& p) noexcept
        : ExclusivePreemptGuard<Lock>(p.lock) {}
  };
};

template <typename Lock>
using LockPolicy =
    std::conditional_t<std::is_same_v<Lock, NullLock>, klib::NoLock, PreemptRwLock<Lock>>;

template <klib::BTreeKey K, klib::BTreeValue V,
          std::size_t NodeBytes = std::hardware_destructive_interference_size,
          typename Lock = RWLock, klib::Allocator Alloc = SlabAllocator>
using BPlusTree = klib::BPlusTree<K, V, NodeBytes, Alloc, LockPolicy<Lock>>;

template <klib::HashMapKey K, typename V, std::size_t NumShards = 64,
          klib::Allocator Alloc = KmallocAllocator, typename Lock = RWLock>
using FastHashMap = klib::FastHashMap<K, V, NumShards, Alloc, LockPolicy<Lock>>;

static_assert(klib::Allocator<KmallocAllocator>);
static_assert(klib::Allocator<SlabAllocator>);
static_assert(klib::FixedSizeAllocator<SlabAllocator, 64, 64>);
static_assert(klib::RwLockPolicy<PreemptRwLock<RWLock>>);
}  // namespace kernel::utils

export namespace kernel::utils::rcu {
using RetireFn = void (*)(void* arg) noexcept;

// Requires: the heap works. Called once, on the BSP.
void initialize() noexcept;

[[gnu::always_inline]] inline void note_quiescent_state() noexcept {
  KASSERT(!hw::percpu::in_rcu_read());
}

class [[nodiscard]] ReadGuard {
 public:
  [[gnu::always_inline]] ReadGuard() noexcept {
    KASSERT(hw::percpu::rcu_depth() < hw::percpu::RCU_DEPTH_MASK);
    hw::percpu::rcu_read_lock();
  }

  [[gnu::always_inline]] ~ReadGuard() noexcept { hw::percpu::rcu_read_unlock(); }

  ReadGuard(const ReadGuard&) = delete ("RCU ReadGuard cannot be copied");
  ReadGuard& operator=(const ReadGuard&) = delete ("RCU ReadGuard cannot be copied");
  ReadGuard(ReadGuard&&) = delete ("RCU ReadGuard cannot be moved");
  ReadGuard& operator=(ReadGuard&&) = delete ("RCU ReadGuard cannot be moved");
};

// Requires: ptr came from the heap (kmalloc(), a KmemCache or `new`) and is unreachable for new
// readers. Not from an NMI.
void retire_raw(void* ptr) noexcept;

// Requires: not from an NMI.
void call_after_grace_period(RetireFn fn, void* arg) noexcept;

template <typename T>
void retire(T* ptr) noexcept {
  static_assert(std::is_nothrow_destructible_v<T>,
                "RCU-retired types must be nothrow destructible");

  if (ptr == nullptr) [[unlikely]] {
    return;
  }

  auto* object = const_cast<std::remove_cv_t<T>*>(ptr);
  if constexpr (std::is_trivially_destructible_v<T>) {
    retire_raw(object);
  } else {
    call_after_grace_period(
        [](void* raw) noexcept {
          auto* doomed = static_cast<std::remove_cv_t<T>*>(raw);
          std::destroy_at(doomed);
          memory::heap::kfree(doomed);
        },
        object);
  }
}

void flush_local_batch() noexcept;

// Requires: the caller is not in a read section, which would wait for itself. Interrupt handlers
// are.
void synchronize() noexcept;
inline void synchronize_expedited() noexcept { synchronize(); }

// Requires: the calling thread can sleep.
void barrier() noexcept;

// Requires: the calling thread can sleep.
std::size_t drain_reclaimable() noexcept;

struct Stats {
  std::uint64_t objects_retired{0};    // Objects and callbacks handed over.
  std::uint64_t objects_reclaimed{0};  // Of those, freed or called.
  std::uint64_t fastpath_batches{0};   // Sealed with nobody reading: nothing to wait for.
  std::uint64_t hyaline_batches{0};    // Sealed with readers to wait for.
  std::uint64_t synchronizes{0};       // Calls to synchronize() that finished.
};

[[nodiscard]] Stats stats() noexcept;
}  // namespace kernel::utils::rcu

export namespace kernel::utils::rcu::detail {
struct Entry {
  RetireFn fn;
  void* arg;
};

struct Waiter {
  std::uint32_t cpu;
  std::uint64_t reader;
};

struct alignas(std::hardware_destructive_interference_size) RetireBatch {
  static constexpr std::uint16_t CAPACITY = 48;
  static constexpr std::uint32_t INLINE_WAITERS = 6;

  RetireBatch* next{nullptr};  // In a queue, or on the way to being freed.
  std::uint64_t sequence{0};   // Its place among the batches of its CPU, from 1.
  std::uint16_t count{0};
  std::uint16_t callbacks{0};  // Entries with a function, which can only run in a DPC.
  std::uint32_t waiter_count{0};
  Waiter* waiters{nullptr};  // inline_waiters, or an array from the heap.

  std::array<Entry, CAPACITY> entries;
  std::array<Waiter, INLINE_WAITERS> inline_waiters;

  [[nodiscard]] constexpr bool empty() const noexcept { return count == 0; }
  [[nodiscard]] constexpr bool full() const noexcept { return count == CAPACITY; }
  [[nodiscard]] constexpr bool frees_only() const noexcept { return callbacks == 0; }
};

struct BatchQueue {
  RetireBatch* head{nullptr};
  RetireBatch* tail{nullptr};

  [[nodiscard]] constexpr bool empty() const noexcept { return head == nullptr; }

  void push_back(RetireBatch* batch) noexcept {
    KASSERT(batch != nullptr);
    batch->next = nullptr;
    (tail != nullptr ? tail->next : head) = batch;
    tail = batch;
  }

  [[nodiscard]] RetireBatch* pop_front() noexcept {
    RetireBatch* batch = head;
    if (batch != nullptr) {
      head = batch->next;
      if (head == nullptr) {
        tail = nullptr;
      }

      batch->next = nullptr;
    }

    return batch;
  }
};

struct alignas(std::hardware_destructive_interference_size) CpuState {
  RetireBatch* current{nullptr};  // Being filled. Null if allocating one failed.
  RetireBatch* spare{nullptr};    // So that sealing seldom has to wait for the slab allocator.
  BatchQueue waiting{};           // Sealed, with readers left to wait for.
  BatchQueue ready{};             // Done waiting, with callbacks to run.
  BatchQueue deferred_seal{};     // Detached from current, waiting to capture readers.
  bool reclaiming{false};         // A DPC/drainer is running a batch it took off `ready`.
  std::uint64_t sealed{0};        // Batches sealed so far.
  std::uint64_t sealing{0};       // Detached batches not yet appended to waiting.

  hw::timer::Timer timer{};  // Seals and looks again while anything waits.
  sched::Dpc dpc{};          // Runs what is on `ready`.

  // Written by the CPU alone, and read by anyone.
  std::atomic<std::uint64_t> completed{0};  // Batches reclaimed, all of them up to this one.
  std::atomic<std::uint64_t> retired{0};
  std::atomic<std::uint64_t> reclaimed{0};
  std::atomic<std::uint64_t> fastpath_batches{0};
  std::atomic<std::uint64_t> hyaline_batches{0};
  std::atomic<std::uint64_t> synchronizes{0};
};
}  // namespace kernel::utils::rcu::detail

export namespace kernel::utils::rcu {
template <typename Guard>
concept ReadLockWitness = std::same_as<std::remove_cvref_t<Guard>, ReadGuard> ||
                          requires { std::remove_cvref_t<Guard>::is_rcu_read_guard_witness(); };

template <typename T>
class Ptr {
  std::atomic<T*> m_ptr{nullptr};

 public:
  constexpr Ptr() noexcept = default;
  constexpr explicit Ptr(T* initial) noexcept : m_ptr(initial) {}

  Ptr(const Ptr&) = delete ("RCU Ptr cannot be copied");
  Ptr& operator=(const Ptr&) = delete ("RCU Ptr cannot be copied");
  Ptr(Ptr&&) = delete ("RCU Ptr cannot be moved");
  Ptr& operator=(Ptr&&) = delete ("RCU Ptr cannot be moved");

  template <ReadLockWitness Guard>
  [[nodiscard, gnu::always_inline]] T* load(const Guard&) const noexcept {
    return m_ptr.load(std::memory_order_acquire);
  }

  [[nodiscard, gnu::always_inline]] T* load_writer_locked() const noexcept {
    return m_ptr.load(std::memory_order_relaxed);
  }

  [[gnu::always_inline]] void store(T* desired) noexcept {
    m_ptr.store(desired, std::memory_order_release);
  }

  [[nodiscard, gnu::always_inline]] T* exchange(T* desired) noexcept {
    return m_ptr.exchange(desired, std::memory_order_acq_rel);
  }

  [[nodiscard, gnu::always_inline]] bool compare_exchange_weak(T*& expected, T* desired) noexcept {
    return m_ptr.compare_exchange_weak(expected, desired, std::memory_order_acq_rel,
                                       std::memory_order_acquire);
  }

  [[nodiscard, gnu::always_inline]] bool compare_exchange_strong(T*& expected,
                                                                 T* desired) noexcept {
    return m_ptr.compare_exchange_strong(expected, desired, std::memory_order_acq_rel,
                                         std::memory_order_acquire);
  }

  void replace_and_retire(T* desired) noexcept { retire(exchange(desired)); }
};
}  // namespace kernel::utils::rcu
