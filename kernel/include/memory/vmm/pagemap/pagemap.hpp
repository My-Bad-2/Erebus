#pragma once

#include <atomic>
#include <cstdint>
#include <expected>

#include "active_pcid.hpp"
#include "features.hpp"
#include "memory/memory.hpp"
#include "pte.hpp"
#include "utils/locks/locks.hpp"

namespace kernel::memory::vmm {
namespace detail {
struct PageMap1G;
struct WalkOps;
}  // namespace detail

struct TranslationResult {
  PhysicalAddress phys_address;  // Physical address of the byte that was looked up.
  AccessFlags flags;
  CacheMode cache;
  PageSize mapped_size;  // Size of the leaf that maps it.
  std::uint8_t pkey;
};

class PageMap {
  friend struct RollbackGuard;
  friend struct detail::PageMap1G;
  friend struct detail::WalkOps;

  PhysicalAddress m_root_phys;
  hw::ActivePcidTracker m_cpu_tracker;
  std::uint64_t m_generation;
  utils::TicketSpinlock m_shatter_lock{};
  std::uint8_t m_lvls{0};

  static inline PhysicalAddress s_kernel_root{};
  static inline PageMap* s_kernel_map{nullptr};
  static inline std::atomic<std::uint64_t> s_next_generation{1};

  static constexpr std::uint32_t MAX_PAGE_ENTRIES = 512;
  static constexpr std::uint32_t KERNEL_HALF_START = MAX_PAGE_ENTRIES / 2;

  // Frees a table that is out of the tree once no walker can still be in it.
  static void free_table_later(PhysicalAddress table) noexcept;

  static constexpr std::size_t level_coverage(const std::uint8_t lvl) noexcept {
    return PAGE_SIZE << ((lvl - 1) * 9);
  }

  struct Probe {
    PageTableEntry* entry;
    std::uint8_t level;
    PTEntry value;
  };

  static AccessFlags extract_flags(const PTEntry& schema) noexcept;
  static CacheMode extract_cache(const PTEntry& schema, bool is_huge) noexcept;

  [[nodiscard]] static AccessFlags leaf_flags(VirtualAddress virt, AccessFlags flags) noexcept;
  [[nodiscard]] bool is_valid_range(VirtualAddress virt, std::size_t size_bytes) const noexcept;

  template <std::uint8_t Levels>
  [[nodiscard]] Probe probe_impl(VirtualAddress virt) const noexcept;
  [[nodiscard]] Probe probe(VirtualAddress virt) const noexcept;

  std::expected<void, Error> shatter_huge_page(PageTableEntry* pte, VirtualAddress virt,
                                               std::uint8_t curr_lvl) noexcept;
  template <std::uint8_t Levels>
  [[nodiscard]] std::expected<PageTableEntry*, Error> walk_impl(VirtualAddress virt, bool alloc,
                                                                PageSize target_size) noexcept;
  [[nodiscard]] std::expected<PageTableEntry*, Error> walk(VirtualAddress virt, bool alloc,
                                                           PageSize target_size) noexcept;

  [[nodiscard]] bool clear_if_leaf(VirtualAddress virt, PhysicalAddress phys,
                                   PageSize size) noexcept;
  [[nodiscard]] bool clear_if_1gb_emulated(VirtualAddress virt, PhysicalAddress phys) noexcept;
  [[nodiscard]] std::expected<void, Error> map_1gb_as_2mb(VirtualAddress virt, PhysicalAddress phys,
                                                          AccessFlags flags, CacheMode cache,
                                                          std::uint8_t pkey) noexcept;
  [[nodiscard]] std::expected<void, Error> map_1gb_native(VirtualAddress virt, PhysicalAddress phys,
                                                          AccessFlags flags, CacheMode cache,
                                                          std::uint8_t pkey) noexcept;
  [[nodiscard]] std::expected<PhysicalAddress, Error> unmap_1gb_as_2mb(
      VirtualAddress virt) noexcept;
  [[nodiscard]] std::expected<PhysicalAddress, Error> unmap_1gb_native(
      VirtualAddress virt) noexcept;
  [[nodiscard]] std::expected<void, Error> remap_1gb_as_2mb(VirtualAddress virt,
                                                            PhysicalAddress new_phys,
                                                            AccessFlags flags, CacheMode cache,
                                                            std::uint8_t pkey) noexcept;
  [[nodiscard]] std::expected<void, Error> remap_1gb_native(VirtualAddress virt,
                                                            PhysicalAddress new_phys,
                                                            AccessFlags flags, CacheMode cache,
                                                            std::uint8_t pkey) noexcept;

 public:
  [[nodiscard]] PhysicalAddress root_phys() const noexcept { return m_root_phys; }
  [[nodiscard]] std::uint64_t cr3_base() const noexcept { return m_root_phys.value(); }

  [[nodiscard]] hw::ActivePcidTracker& cpu_tracker() noexcept { return m_cpu_tracker; }
  [[nodiscard]] const hw::ActivePcidTracker& cpu_tracker() const noexcept { return m_cpu_tracker; }

  [[nodiscard]] std::uint64_t generation() const noexcept { return m_generation; }

  [[nodiscard]] bool is_kernel() const noexcept {
    return has_root() && m_root_phys == s_kernel_root;
  }

  // False if the constructor found no memory for the top-level table. Such a map maps nothing
  // and may only be destroyed: AddressSpace::create() turns it into OutOfMemory.
  [[nodiscard]] bool has_root() const noexcept {
    return m_root_phys.value() != 0 && m_cpu_tracker.valid();
  }

  [[nodiscard]] static PageMap* kernel() noexcept { return s_kernel_map; }

  explicit PageMap() noexcept;

  // Requires: the calling thread can wait for other CPUs.
  ~PageMap() noexcept;

  PageMap(const PageMap&) = delete;
  PageMap& operator=(const PageMap&) = delete;

  [[nodiscard]] std::expected<void, Error> map(VirtualAddress virt, PhysicalAddress phys,
                                               AccessFlags flags,
                                               CacheMode cache = CacheMode::WriteBack,
                                               std::uint8_t pkey = 0,
                                               PageSize size = PageSize::Size4K) noexcept;
  [[nodiscard]] std::expected<PhysicalAddress, Error> unmap(
      VirtualAddress virt, PageSize size = PageSize::Size4K) noexcept;

  [[nodiscard]] bool unmap_if(VirtualAddress virt, PhysicalAddress phys, PageSize size) noexcept;
  [[nodiscard]] bool clear_if(VirtualAddress virt, PhysicalAddress phys, PageSize size) noexcept;
  [[nodiscard]] std::expected<void, Error> remap(VirtualAddress virt, PhysicalAddress new_phys,
                                                 AccessFlags flags,
                                                 CacheMode cache = CacheMode::WriteBack,
                                                 std::uint8_t pkey = 0,
                                                 PageSize size = PageSize::Size4K) noexcept;
  [[nodiscard]] std::optional<TranslationResult> translate(VirtualAddress virt) const noexcept;

  [[nodiscard]] std::expected<void, Error> map_range(VirtualAddress start_virt,
                                                     PhysicalAddress start_phys,
                                                     std::size_t size_bytes, AccessFlags flags,
                                                     CacheMode cache = CacheMode::WriteBack,
                                                     std::uint8_t pkey = 0) noexcept;
  [[nodiscard]] std::expected<void, Error> unmap_range(VirtualAddress start_virt,
                                                       std::size_t size_bytes) noexcept;
  [[nodiscard]] std::expected<void, Error> remap_range(VirtualAddress start_virt,
                                                       PhysicalAddress start_phys,
                                                       std::size_t size_bytes, AccessFlags flags,
                                                       CacheMode cache = CacheMode::WriteBack,
                                                       std::uint8_t pkey = 0) noexcept;

  [[nodiscard]] std::expected<void, Error> protect_virtual_range(VirtualAddress start_virt,
                                                                 std::size_t size_bytes,
                                                                 AccessFlags flags,
                                                                 bool flush = true) noexcept;
  void write_protect_range(VirtualAddress start_virt, std::size_t size_bytes) noexcept;
  [[nodiscard]] std::expected<void, Error> alias_virtual_range(VirtualAddress src_virt,
                                                               VirtualAddress dest_virt,
                                                               std::size_t size_bytes) noexcept;
  [[nodiscard]] std::expected<void, Error> move_virtual_range(VirtualAddress src_virt,
                                                              VirtualAddress dest_virt,
                                                              std::size_t size_bytes) noexcept;
};

void early_initialize_hw() noexcept;
void initialize_hw() noexcept;
void patch_static_calls() noexcept;
}  // namespace kernel::memory::vmm
