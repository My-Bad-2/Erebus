#include <algorithm>
#include <limits>
#include <new>

#include "hal/smp/ipi.hpp"
#include "hal/smp/smp.hpp"
#include "internal.hpp"
#include "memory/pmm/bootstrap.hpp"
#include "utils/logger.hpp"
#include "utils/maths.hpp"
#include "utils/rcu/rcu.hpp"

namespace kernel::memory::heap {
namespace {
using namespace detail;

[[nodiscard]] bool is_on_node(const std::uint32_t cpu, const void* node_id) noexcept {
  return hw::smp::entry(cpu).numa_node == *static_cast<const std::uint32_t*>(node_id);
}

// Runs fn(arg) on every CPU of the node, this one included if it is one of them, the way an IPI
// would: with interrupts off.
void run_on_node_cpus(std::uint32_t node_id, const hw::ipi::Function fn, void* arg) noexcept {
  hw::percpu::preempt_disable();
  (void)hw::ipi::call_many(&is_on_node, &node_id, fn, arg, hw::ipi::Wait::Yes);

  if (hw::percpu::numa_node_id() == node_id) {
    utils::IrqDisableGuard irq_guard;
    fn(arg);
  }

  hw::percpu::preempt_enable();
}
}  // namespace

namespace detail {
KmemCache* g_meta_cache = nullptr;
KmemCache* g_meta_cpu_array = nullptr;
KmemCache* g_meta_node_array = nullptr;
utils::QSpinlock g_cache_list_lock{};
std::atomic<KmemCache*> g_cache_list{nullptr};
}  // namespace detail

template <typename Fn>
void KmemCache::for_each_cache(Fn&& fn) noexcept {
  for (KmemCache* cache = g_cache_list.load(std::memory_order_acquire); cache != nullptr;
       cache = cache->m_next_cache.load(std::memory_order_acquire)) {
    fn(*cache);
  }
}

void KmemCache::add_to_cache_list(KmemCache* cache) noexcept {
  utils::PreemptGuard guard{g_cache_list_lock};

  // Linked in before it is published, with a release, so a shrink that finds it finds all of it.
  cache->m_next_cache.store(g_cache_list.load(std::memory_order_relaxed),
                            std::memory_order_relaxed);
  g_cache_list.store(cache, std::memory_order_release);
}

std::expected<KmemCache*, Error> KmemCache::create(std::uint32_t obj_size, std::uint32_t alignment,
                                                   CacheFlags flags, void (*ctor)(void*)) noexcept {
  if (obj_size == 0 || !std::has_single_bit(alignment)) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  // Poisoning would wipe out the constructed state the next alloc() expects to find.
  if (ctor) {
    flags = flags & ~CacheFlags::Poison;
  }

  std::uint64_t end = obj_size;
  if (has_flag(flags, CacheFlags::RedZone)) {
    end += sizeof(std::uint64_t);
  }

  // Put the freelist link outside constructed objects so free() never overwrites ctor state.
  std::uint64_t free_offset = 0;
  if (ctor) {
    free_offset = utils::maths::align_up(end, alignof(void*));
    end = free_offset + sizeof(void*);
  }

  const std::uint64_t align = std::max<std::uint64_t>(alignment, sizeof(void*));
  const auto aligned_size = utils::maths::align_up_checked(end, align);
  if (!aligned_size || *aligned_size > std::numeric_limits<std::uint32_t>::max()) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  const std::uint64_t size64 = *aligned_size;
  const std::uint8_t order = slab_order_for(size64);
  if (order > pmm::MAX_ORDER || ((PAGE_SIZE << order) / size64) > 0x7FFF) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  const auto cache_mem = g_meta_cache->alloc();
  if (!cache_mem) [[unlikely]] {
    return std::unexpected(Error::OutOfMemory);
  }

  const auto cpu_mem = g_meta_cpu_array->alloc();
  if (!cpu_mem) [[unlikely]] {
    g_meta_cache->free(*cache_mem);
    return std::unexpected(Error::OutOfMemory);
  }

  const auto node_mem = g_meta_node_array->alloc();
  if (!node_mem) [[unlikely]] {
    g_meta_cpu_array->free(*cpu_mem);
    g_meta_cache->free(*cache_mem);
    return std::unexpected(Error::OutOfMemory);
  }

  const std::span cpu_span(static_cast<CpuCache*>(*cpu_mem), hw::smp::possible_cpus());
  std::uninitialized_default_construct(cpu_span.begin(), cpu_span.end());

  const std::span node_span(static_cast<NodeCache*>(*node_mem), pmm::g_topology.active_nodes());
  std::uninitialized_default_construct(node_span.begin(), node_span.end());

  auto* cache =
      new (*cache_mem) KmemCache(obj_size, static_cast<std::uint32_t>(size64), order, flags, ctor,
                                 cpu_span, node_span, static_cast<std::uint32_t>(free_offset));
  add_to_cache_list(cache);
  return cache;
}

void KmemCache::destroy() noexcept {
  // Off the list first, so that no shrink starts on what is about to go away. A shrink that is at
  // it goes on from it to the rest, so its own link stays as it is.
  {
    utils::PreemptGuard guard{g_cache_list_lock};
    std::atomic<KmemCache*>* link = &g_cache_list;
    for (KmemCache* at = link->load(std::memory_order_relaxed); at != nullptr;
         at = link->load(std::memory_order_relaxed)) {
      if (at == this) {
        link->store(m_next_cache.load(std::memory_order_relaxed), std::memory_order_release);
        break;
      }

      link = &at->m_next_cache;
    }
  }

  // A shrink that found it is in a read section that started before it was taken off.
  utils::rcu::synchronize();
  utils::IrqDisableGuard irq_guard;

  // Slabs that still hold live objects are leaked rather than freed: handing them back to the
  // PMM would turn the caller's bug into silent memory corruption.
  std::uint64_t live_objects = 0;
  const auto release_if_unused = [&](pmm::Page* slab, const std::uint32_t live) {
    if (live == 0) {
      release_slab(slab);
    } else {
      live_objects += live;
    }
  };

  for (CpuCache& cpu : m_cpu_caches) {
    if (pmm::Page* slab = cpu.page) {
      std::uint32_t owned = cpu.bump_left;
      for (void* obj = cpu.local_freelist; obj; obj = *free_link(obj)) {
        ++owned;
      }

      release_if_unused(slab, slab->read_slub_state().in_use - owned);
    }

    for (pmm::Page* slab = cpu.cpu_partial; slab;) {
      pmm::Page* next = slab->slub.next_partial;
      release_if_unused(slab, slab->read_slub_state().in_use);
      slab = next;
    }

    cpu = CpuCache{};
  }

  for (NodeCache& node : m_node_caches) {
    // Detach the whole list first; slabs go back to the PMM without the node lock held.
    pmm::Page* slab = nullptr;
    {
      utils::NakedGuard guard{node.lock};
      slab = node.partial_head;
      node.partial_head = node.partial_tail = nullptr;
      node.num_partial = 0;
    }

    while (slab) {
      pmm::Page* next = slab->slub.next_partial;
      slab->slub.on_node_list = false;
      release_if_unused(slab, slab->read_slub_state().in_use);
      slab = next;
    }
  }

  if (live_objects > 0) [[unlikely]] {
    // The leaked slabs still point at this cache, so it has to stay alive too.
    utils::logger::warn("KmemCache: destroyed with {} live objects, leaking the cache\n",
                        live_objects);
    return;
  }

  g_meta_cpu_array->free(m_cpu_caches.data());
  g_meta_node_array->free(m_node_caches.data());
  g_meta_cache->free(this);
}

void* CpuCache::alloc(const std::uint32_t object_size, const std::uint32_t free_offset) noexcept {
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

pmm::Page* KmemCache::slab_of(const void* obj) const noexcept {
  const auto phys = DirectMap::virt_to_phys(VirtualAddress{obj});
  if (!phys) [[unlikely]] {
    utils::logger::fatal("KmemCache: {} is not a heap pointer\n", obj);
  }

  // Slabs are buddy blocks and therefore aligned to their own size.
  const std::uint64_t pfn = phys->value() >> PAGE_SHIFT_4KB;
  return pmm::pfn_to_page(pfn & ~((1ul << m_order) - 1));
}

std::uint16_t KmemCache::index_of(const pmm::Page* slab, const void* obj) const noexcept {
  return static_cast<std::uint16_t>((static_cast<const char*>(obj) - page_to_virt(slab)) / m_size);
}

void* KmemCache::object_at(const pmm::Page* slab, const std::uint16_t idx) const noexcept {
  return page_to_virt(slab) + (static_cast<std::size_t>(idx) * m_size);
}

void* KmemCache::claim_remote_objects(CpuCache& cpu, pmm::Page* slab) const noexcept {
  SlabState state = slab->read_slub_state();
  SlabState new_state;

  do {
    if (state.remote_head_idx == SLUB_NO_IDX) {
      return nullptr;
    }

    // Everything that was on the remote list now belongs to this CPU, so by the accounting
    // invariant every object of the slab counts as in use again.
    new_state = state;
    new_state.remote_head_idx = SLUB_NO_IDX;
    new_state.in_use = state.total;
    new_state.frozen = 1;
    new_state.generation++;
  } while (!slab->try_update_slub_state(state, new_state));

  void* obj = object_at(slab, state.remote_head_idx);
  cpu.local_freelist = *free_link(obj);
  return obj;
}

std::expected<pmm::Page*, Error> KmemCache::new_slab() noexcept {
  const auto phys = pmm::alloc_pages(pmm::PageMobility::Unmovable, m_order);
  if (!phys) [[unlikely]] {
    return std::unexpected(Error::OutOfMemory);
  }

  pmm::Page* slab = pmm::phys_to_page(*phys);
  const auto total = static_cast<std::uint16_t>((PAGE_SIZE << m_order) / m_size);

  char* obj = page_to_virt(slab);
  for (std::uint16_t i = 0; i < total; ++i, obj += m_size) {
    if (m_ctor) {
      m_ctor(obj);
    } else {
      apply_poison(obj);
    }

    setup_redzone(obj);
  }

  // kfree() can be handed a pointer into any frame of the slab and finds the cache from there.
  for (std::size_t i = 0; i < (1ul << m_order); ++i) {
    slab[i].slub.cache = this;
  }

  slab->slub.prev_partial = nullptr;
  slab->slub.next_partial = nullptr;
  slab->slub.on_node_list = false;

  const SlabState init_state = {
      .remote_head_idx = SLUB_NO_IDX,
      .in_use = total,
      .frozen = 1,
      .total = total,
      .generation = 0,
  };

  slab->slub.state.store(std::bit_cast<std::uint64_t>(init_state), std::memory_order_relaxed);

  return slab;
}

std::expected<void*, Error> KmemCache::refill(CpuCache& cpu) noexcept {
  // Other CPUs may have freed objects into the active slab since we last looked.
  if (cpu.page) {
    if (void* obj = claim_remote_objects(cpu, cpu.page)) {
      return obj;
    }

    deactivate_slab(cpu);
  }

  pmm::Page* slab = cpu.cpu_partial;
  if (slab) [[likely]] {
    cpu.cpu_partial = slab->slub.next_partial;
    cpu.partial_count--;
  } else {
    slab = pop_from_node_partial(hw::percpu::numa_node_id());
  }

  if (slab) {
    // Partial slabs always have objects on their remote list (in_use < total), and nobody but
    // the owner can take them off. Now that we own it, an empty list means broken bookkeeping.
    void* obj = claim_remote_objects(cpu, slab);
    if (!obj) [[unlikely]] {
      utils::logger::fatal("KmemCache: Pulled a completely full page from partial list!\n");
    }

    cpu.page = slab;
    cpu.bump_ptr = nullptr;
    cpu.bump_left = 0;
    return obj;
  }

  const auto fresh = new_slab();
  if (!fresh) [[unlikely]] {
    return std::unexpected(fresh.error());
  }

  const SlabState state = (*fresh)->read_slub_state();
  char* first = page_to_virt(*fresh);

  cpu.page = *fresh;
  cpu.local_freelist = nullptr;
  cpu.bump_ptr = first + m_size;
  cpu.bump_left = state.total - 1;
  return first;
}

void KmemCache::free(void* obj) noexcept {
  check_redzone(obj);
  apply_poison(obj);

  pmm::Page* slab = slab_of(obj);

  utils::IrqDisableGuard irq_guard;
  CpuCache& cpu = m_cpu_caches[hw::percpu::id()];

  // Our own active slab: no atomics needed, the object just goes on the local free list.
  if (slab == cpu.page) [[likely]] {
    *free_link(obj) = cpu.local_freelist;
    cpu.local_freelist = obj;
    return;
  }

  const std::uint16_t obj_idx = index_of(slab, obj);
  SlabState state = slab->read_slub_state();

  // Unlocked fast path when the slab stays frozen or stays strictly partial.
  while (state.frozen || (state.in_use > 1 && state.in_use < state.total)) {
    *free_link(obj) =
        (state.remote_head_idx != SLUB_NO_IDX) ? object_at(slab, state.remote_head_idx) : nullptr;

    SlabState new_state = state;
    new_state.remote_head_idx = obj_idx;
    new_state.in_use--;
    new_state.generation++;

    if (slab->try_update_slub_state(state, new_state)) {
      return;
    }
  }

  // Unfrozen boundary transitions (full->partial or 1->0) serialize against trim_node() and
  // pop_from_node_partial() under node.lock so the slab cannot be freed out from under us.
  NodeCache& node = m_node_caches[slab->get_numa_node()];
  pmm::Page* to_release = nullptr;
  {
    utils::NakedGuard node_guard{node.lock};
    state = slab->read_slub_state();
    SlabState new_state;

    do {
      *free_link(obj) =
          (state.remote_head_idx != SLUB_NO_IDX) ? object_at(slab, state.remote_head_idx) : nullptr;

      new_state = state;
      new_state.remote_head_idx = obj_idx;
      new_state.in_use--;
      new_state.generation++;
    } while (!slab->try_update_slub_state(state, new_state));

    if (!new_state.frozen) {
      if (state.in_use == state.total) {
        if (new_state.in_use == 0 && node.num_partial >= NodeCache::MIN_PARTIAL_PAGES) {
          to_release = slab;
        } else {
          link_partial_locked(node, slab, mostly_empty(new_state));
        }
      } else if (new_state.in_use == 0 && slab->slub.on_node_list &&
                 node.num_partial > NodeCache::MIN_PARTIAL_PAGES) {
        unlink_partial_locked(node, slab);
        to_release = slab;
      }
    }
  }

  if (to_release != nullptr) {
    release_slab(to_release);
  }
}

void KmemCache::deactivate_slab(CpuCache& cpu) noexcept {
  pmm::Page* slab = cpu.page;
  if (!slab) {
    return;
  }

  // Chain the local free list and the unused bump region into one list that is spliced onto
  // the slab's remote list below.
  void* chain_head = nullptr;
  void* chain_tail = nullptr;
  std::uint16_t owned = 0;

  for (void* obj = cpu.local_freelist; obj; obj = *free_link(obj)) {
    chain_head = chain_head ? chain_head : obj;
    chain_tail = obj;
    ++owned;
  }

  char* bump = cpu.bump_ptr;
  for (std::uint16_t i = 0; i < cpu.bump_left; ++i, bump += m_size) {
    if (chain_tail) {
      *free_link(chain_tail) = bump;
    } else {
      chain_head = bump;
    }

    chain_tail = bump;
    ++owned;
  }

  cpu.page = nullptr;
  cpu.local_freelist = nullptr;
  cpu.bump_ptr = nullptr;
  cpu.bump_left = 0;

  const std::uint16_t head_idx = chain_head ? index_of(slab, chain_head) : SLUB_NO_IDX;

  SlabState state = slab->read_slub_state();
  SlabState new_state;
  bool to_cpu_partial;

  do {
    new_state = state;

    if (chain_tail) {
      *free_link(chain_tail) =
          (state.remote_head_idx != SLUB_NO_IDX) ? object_at(slab, state.remote_head_idx) : nullptr;
      new_state.remote_head_idx = head_idx;
    }

    new_state.in_use = state.in_use - owned;

    // A partially used slab is worth keeping close; it stays frozen on this CPU's list.
    to_cpu_partial = new_state.in_use > 0 && new_state.in_use < new_state.total &&
                     cpu.partial_count < CpuCache::MAX_CPU_PARTIAL;
    new_state.frozen = to_cpu_partial ? 1 : 0;
    new_state.generation++;
  } while (!slab->try_update_slub_state(state, new_state));

  if (to_cpu_partial) {
    slab->slub.next_partial = cpu.cpu_partial;
    cpu.cpu_partial = slab;
    cpu.partial_count++;
  } else if (new_state.in_use < new_state.total) {
    // Partial or empty. publish_partial() decides whether an empty slab is worth keeping.
    publish_partial(slab);
  }
}

void KmemCache::release_slab(pmm::Page* slab) const noexcept {
  pmm::free_pages(pmm::page_to_phys(slab), m_order);
}

void KmemCache::link_partial_locked(NodeCache& node, pmm::Page* slab, const bool front) noexcept {
  if (front) {
    slab->slub.prev_partial = nullptr;
    slab->slub.next_partial = node.partial_head;

    if (node.partial_head) {
      node.partial_head->slub.prev_partial = slab;
    } else {
      node.partial_tail = slab;
    }

    node.partial_head = slab;
  } else {
    slab->slub.prev_partial = node.partial_tail;
    slab->slub.next_partial = nullptr;

    if (node.partial_tail) {
      node.partial_tail->slub.next_partial = slab;
    } else {
      node.partial_head = slab;
    }

    node.partial_tail = slab;
  }

  slab->slub.on_node_list = true;
  node.num_partial++;
}

void KmemCache::publish_partial(pmm::Page* slab) noexcept {
  NodeCache& node = m_node_caches[slab->get_numa_node()];
  bool release = false;

  {
    utils::NakedGuard guard(node.lock);

    // Frees keep landing while we wait for the lock, so look at the state again. Nobody else
    // can claim the slab: it is unfrozen and not on any list yet.
    const SlabState state = slab->read_slub_state();
    if (state.in_use == 0 && node.num_partial >= NodeCache::MIN_PARTIAL_PAGES) {
      release = true;
    } else {
      link_partial_locked(node, slab, mostly_empty(state));
    }
  }

  // Give the slab back after dropping the node lock: the PMM takes zone locks of its own.
  if (release) {
    release_slab(slab);
  }
}

void KmemCache::unlink_partial_locked(NodeCache& node, pmm::Page* slab) noexcept {
  if (slab->slub.prev_partial) {
    slab->slub.prev_partial->slub.next_partial = slab->slub.next_partial;
  } else {
    node.partial_head = slab->slub.next_partial;
  }

  if (slab->slub.next_partial) {
    slab->slub.next_partial->slub.prev_partial = slab->slub.prev_partial;
  } else {
    node.partial_tail = slab->slub.prev_partial;
  }

  slab->slub.next_partial = nullptr;
  slab->slub.prev_partial = nullptr;
  slab->slub.on_node_list = false;
  node.num_partial--;
}

void KmemCache::unfreeze(pmm::Page* slab) noexcept {
  SlabState state = slab->read_slub_state();
  SlabState new_state;

  do {
    new_state = state;
    new_state.frozen = 0;
    new_state.generation++;
  } while (!slab->try_update_slub_state(state, new_state));

  // From here on it is like any slab nobody owns, and frees go by the rules for those. Being on
  // no list, a partial one is ours to publish; a full one waits for the free that changes that.
  if (new_state.in_use < new_state.total) {
    publish_partial(slab);
  }
}

void KmemCache::flush_cpu_partials_local() noexcept {
  CpuCache& cpu = m_cpu_caches[hw::percpu::id()];
  pmm::Page* slab = std::exchange(cpu.cpu_partial, nullptr);
  cpu.partial_count = 0;

  while (slab != nullptr) {
    pmm::Page* next = slab->slub.next_partial;
    unfreeze(slab);
    slab = next;
  }
}

void KmemCache::flush_cpu_partials_of(void* cache) noexcept {
  static_cast<KmemCache*>(cache)->flush_cpu_partials_local();
}

void KmemCache::flush_every_cpu_partial(void*) noexcept {
  // A section of its own, though an IPI is dispatched in one and the sender is in one too: this
  // also runs on the sender's CPU, called directly.
  utils::rcu::ReadGuard rcu;
  for_each_cache([](KmemCache& cache) { cache.flush_cpu_partials_local(); });
}

std::size_t KmemCache::trim_node(const std::uint32_t node_id) noexcept {
  NodeCache& node = m_node_caches[node_id];
  pmm::Page* empty = nullptr;
  std::size_t count = 0;

  {
    utils::IrqSaveGuard guard{node.lock};

    // Nobody allocates from a slab on the list, and a slab with nothing in use gets no frees, so
    // what is empty here stays empty.
    for (pmm::Page* slab = node.partial_head; slab != nullptr;) {
      pmm::Page* next = slab->slub.next_partial;

      if (slab->read_slub_state().in_use == 0) {
        unlink_partial_locked(node, slab);
        slab->slub.next_partial = empty;
        empty = slab;
        ++count;
      }

      slab = next;
    }
  }

  while (empty != nullptr) {
    pmm::Page* next = empty->slub.next_partial;
    empty->slub.next_partial = nullptr;
    release_slab(empty);
    empty = next;
  }

  return count << m_order;
}

std::size_t KmemCache::shrink_node(const std::uint32_t node_id) noexcept {
  if (node_id >= m_node_caches.size()) [[unlikely]] {
    return 0;
  }

  run_on_node_cpus(node_id, &flush_cpu_partials_of, this);
  return trim_node(node_id);
}

std::size_t shrink_node(const std::uint32_t node_id) noexcept {
  if (node_id >= pmm::g_topology.active_nodes()) [[unlikely]] {
    return 0;
  }

  // The whole of it in one read section: a cache that is destroyed meanwhile waits for it, and
  // one that is made meanwhile may or may not be trimmed, which is just as good.
  utils::rcu::ReadGuard rcu;

  run_on_node_cpus(node_id, &KmemCache::flush_every_cpu_partial, nullptr);

  std::size_t pages = 0;
  KmemCache::for_each_cache([&](KmemCache& cache) { pages += cache.trim_node(node_id); });
  return pages;
}

pmm::Page* KmemCache::pop_from_node_partial(const std::uint32_t node_id) noexcept {
  NodeCache& node = m_node_caches[node_id];
  utils::NakedGuard guard(node.lock);

  pmm::Page* slab = node.partial_head;
  if (slab) {
    node.partial_head = slab->slub.next_partial;

    if (node.partial_head) [[likely]] {
      node.partial_head->slub.prev_partial = nullptr;
    } else {
      node.partial_tail = nullptr;
    }

    slab->slub.next_partial = nullptr;
    slab->slub.prev_partial = nullptr;
    slab->slub.on_node_list = false;
    node.num_partial--;
  }

  return slab;
}
}  // namespace kernel::memory::heap
