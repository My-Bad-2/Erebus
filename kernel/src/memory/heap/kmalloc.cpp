#include <algorithm>
#include <bit>
#include <maths.hpp>
#include <new>

#include "hal/smp/smp.hpp"
#include "internal.hpp"
#include "memory/pmm/bootstrap.hpp"
#include "memory/shrinker.hpp"
#include "utils/logger.hpp"

namespace kernel::memory::heap {
namespace detail {
KmemCache* g_kmalloc_caches[NUM_KMALLOC_CACHES] = {nullptr};
}  // namespace detail

namespace {
using namespace detail;

std::size_t shrink_heap(const std::uint32_t node_id, void*) noexcept {
  return shrink_node(node_id);
}

Shrinker g_heap_shrinker{&shrink_heap, nullptr};

[[nodiscard]] constexpr std::uint32_t size_to_index(const std::size_t size) noexcept {
  if (size <= MIN_ALLOC_SIZE) {
    return 0;
  }

  return std::countr_zero(std::bit_ceil(size)) - KMALLOC_MIN_SHIFT;
}
}  // namespace

void initialize() noexcept {
  const std::uint32_t total_cpus = hw::smp::possible_cpus();
  const std::uint32_t total_numa_nodes = pmm::g_topology.active_nodes();

  constexpr std::size_t CACHE_LINE = std::hardware_destructive_interference_size;
  const std::size_t cpu_bytes = klib::maths::align_up(sizeof(CpuCache) * total_cpus, CACHE_LINE);
  const std::size_t node_bytes =
      klib::maths::align_up(sizeof(NodeCache) * total_numa_nodes, CACHE_LINE);
  const std::size_t per_cache_bytes = sizeof(KmemCache) + cpu_bytes + node_bytes;

  // The three caches that allocate cache descriptors cannot allocate their own, so they are
  // carved out of one block taken straight from the PMM. That block is never freed.
  std::uint8_t order = 0;
  while ((PAGE_SIZE << order) < per_cache_bytes * 3) {
    order++;
  }

  const auto boot_phys = pmm::alloc_pages(pmm::PageMobility::Unmovable, order);
  if (!boot_phys) {
    utils::logger::fatal("Failed to allocate boot page for kmem cache!\n");
  }

  char* cursor = DirectMap::phys_to_virt(*boot_phys).as<char>();

  const auto carve_bootstrap_cache = [&](const std::uint32_t obj_size) -> KmemCache* {
    char* cache_mem = cursor;
    cursor += sizeof(KmemCache);
    auto* cpus = reinterpret_cast<CpuCache*>(cursor);
    cursor += cpu_bytes;
    auto* nodes = reinterpret_cast<NodeCache*>(cursor);
    cursor += node_bytes;

    const std::span cpu_span(cpus, total_cpus);
    std::uninitialized_default_construct(cpu_span.begin(), cpu_span.end());

    const std::span node_span(nodes, total_numa_nodes);
    std::uninitialized_default_construct(node_span.begin(), node_span.end());

    // All three object sizes are multiples of the cache line, so no extra alignment is needed.
    return new (cache_mem) KmemCache(obj_size, obj_size, slab_order_for(obj_size), CacheFlags::None,
                                     nullptr, cpu_span, node_span);
  };

  g_meta_cache = carve_bootstrap_cache(sizeof(KmemCache));
  g_meta_cpu_array = carve_bootstrap_cache(sizeof(CpuCache) * total_cpus);
  g_meta_node_array = carve_bootstrap_cache(sizeof(NodeCache) * total_numa_nodes);

  for (KmemCache* cache : {g_meta_cache, g_meta_cpu_array, g_meta_node_array}) {
    KmemCache::add_to_cache_list(cache);
  }

  for (std::uint32_t i = 0; i < NUM_KMALLOC_CACHES; ++i) {
    const std::uint32_t size = 1u << (i + KMALLOC_MIN_SHIFT);

    if (auto cache = KmemCache::create(size, sizeof(void*))) {
      g_kmalloc_caches[i] = *cache;
    } else {
      utils::logger::fatal("Failed to allocate generic caches for Kmalloc!\n");
    }
  }

  register_shrinker(g_heap_shrinker);
}

void* kmalloc(const std::size_t size, const std::size_t alignment) noexcept {
  if (size == 0 || !std::has_single_bit(alignment)) [[unlikely]] {
    return nullptr;
  }

  // kmalloc caches are powers of two and their slabs are aligned to their size, so rounding the
  // size up to the alignment is enough to get an aligned object.
  const std::size_t required_size = std::max(size, alignment);
  if (required_size <= (std::size_t{1} << KMALLOC_MAX_SHIFT)) [[likely]] {
    const auto res = g_kmalloc_caches[size_to_index(required_size)]->alloc();
    return res ? *res : nullptr;
  }

  if (required_size > (PAGE_SIZE << pmm::MAX_ORDER)) [[unlikely]] {
    return nullptr;
  }

  // Too big for the caches: take whole pages. Buddy blocks are aligned to their size as well.
  const std::size_t page_count = klib::maths::div_round_up(required_size, PAGE_SIZE);
  const auto order = static_cast<std::uint8_t>(std::countr_zero(std::bit_ceil(page_count)));

  const auto raw_page = pmm::alloc_pages(pmm::PageMobility::Unmovable, order);
  if (!raw_page) [[unlikely]] {
    return nullptr;
  }

  // A null cache is how kfree() recognises a page allocation.
  pmm::Page* page = pmm::phys_to_page(*raw_page);
  page->slub.cache = nullptr;

  return page_to_virt(page);
}

void kfree(void* ptr) noexcept {
  if (!ptr) [[unlikely]] {
    return;
  }

  const pmm::Page* page = virt_to_page(ptr);
  if (!page) [[unlikely]] {
    utils::logger::warn("kfree: Attempted to free an unmapped or invalid pointer {}\n", ptr);
    return;
  }

  if (KmemCache* cache = page->slub.cache) [[likely]] {
    cache->free(ptr);
  } else {
    pmm::free_pages(pmm::page_to_phys(page), page->get_order());
  }
}

void* krealloc(void* ptr, const std::size_t new_size, const std::size_t align) noexcept {
  if (!std::has_single_bit(align)) [[unlikely]] {
    return nullptr;
  }

  if (ptr == nullptr) {
    return kmalloc(new_size, align);
  }

  if (new_size == 0) {
    kfree(ptr);
    return nullptr;
  }

  const pmm::Page* page = virt_to_page(ptr);
  if (!page) [[unlikely]] {
    return nullptr;
  }

  const KmemCache* old_cache = page->slub.cache;
  const std::size_t old_size = old_cache ? old_cache->obj_size() : (PAGE_SIZE << page->get_order());

  if (new_size <= old_size && klib::maths::is_aligned(reinterpret_cast<std::uintptr_t>(ptr), align))
      [[likely]] {
    return ptr;
  }

  void* new_ptr = kmalloc(new_size, align);
  if (!new_ptr) {
    return nullptr;
  }

  klib::memcpy(new_ptr, ptr, std::min(old_size, new_size));
  kfree(ptr);
  return new_ptr;
}
}  // namespace kernel::memory::heap

using namespace kernel::memory::heap;

[[nodiscard]] void* operator new(const std::size_t size) {
  void* ptr = kmalloc(size);
  if (!ptr) [[unlikely]] {
    kernel::utils::logger::fatal("Out of memory in operator new");
  }

  return ptr;
}

[[nodiscard]] void* operator new[](const std::size_t size) {
  void* ptr = kmalloc(size);
  if (!ptr) [[unlikely]] {
    kernel::utils::logger::fatal("Out of memory in operator new[]");
  }

  return ptr;
}

[[nodiscard]] void* operator new(const std::size_t size, const std::nothrow_t&) noexcept {
  return kmalloc(size);
}

[[nodiscard]] void* operator new[](const std::size_t size, const std::nothrow_t&) noexcept {
  return kmalloc(size);
}

[[nodiscard]] void* operator new(const std::size_t size, std::align_val_t alignment) {
  void* ptr = kmalloc(size, static_cast<std::size_t>(alignment));
  if (!ptr) [[unlikely]] {
    kernel::utils::logger::fatal("Out of memory in aligned operator new");
  }

  return ptr;
}

[[nodiscard]] void* operator new[](const std::size_t size, std::align_val_t alignment) {
  void* ptr = kmalloc(size, static_cast<std::size_t>(alignment));
  if (!ptr) [[unlikely]] {
    kernel::utils::logger::fatal("Out of memory in aligned operator new[]");
  }

  return ptr;
}

[[nodiscard]] void* operator new(const std::size_t size, std::align_val_t alignment,
                                 const std::nothrow_t&) noexcept {
  return kmalloc(size, static_cast<std::size_t>(alignment));
}

[[nodiscard]] void* operator new[](const std::size_t size, std::align_val_t alignment,
                                   const std::nothrow_t&) noexcept {
  return kmalloc(size, static_cast<std::size_t>(alignment));
}

void operator delete(void* ptr) noexcept { kfree(ptr); }
void operator delete[](void* ptr) noexcept { kfree(ptr); }

void operator delete(void* ptr, const std::size_t size) noexcept {
  if (ptr == nullptr) [[unlikely]] {
    return;
  }

  if (size > 0 && size <= (std::size_t{1} << KMALLOC_MAX_SHIFT)) [[likely]] {
    g_kmalloc_caches[size_to_index(size)]->free(ptr);
    return;
  }

  kfree(ptr);
}

void operator delete[](void* ptr, const std::size_t size) noexcept { ::operator delete(ptr, size); }

void operator delete(void* ptr, std::align_val_t /* alignment */) noexcept { kfree(ptr); }
void operator delete[](void* ptr, std::align_val_t /* alignment */) noexcept { kfree(ptr); }

void operator delete(void* ptr, const std::size_t size, const std::align_val_t alignment) noexcept {
  if (ptr == nullptr) [[unlikely]] {
    return;
  }

  const auto align = static_cast<std::size_t>(alignment);
  const std::size_t required = std::max(size, align);
  if (std::has_single_bit(align) && required > 0 &&
      required <= (std::size_t{1} << KMALLOC_MAX_SHIFT)) [[likely]] {
    g_kmalloc_caches[size_to_index(required)]->free(ptr);
    return;
  }

  kfree(ptr);
}

void operator delete[](void* ptr, const std::size_t size,
                       const std::align_val_t alignment) noexcept {
  ::operator delete(ptr, size, alignment);
}
