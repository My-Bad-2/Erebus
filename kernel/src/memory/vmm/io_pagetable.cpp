#include "memory/vmm/io_pagetable.hpp"

#include <algorithm>
#include <math/maths.hpp>
#include <new>
#include <utility>

#include "hal/hal.hpp"
#include "memory/memory.hpp"
#include "memory/pmm.hpp"

namespace kernel::memory::vmm {
namespace {
constexpr std::size_t ENTRIES = 512;
constexpr std::uint64_t ADDRESS_MASK = 0x000FFFFFFFFFF000ul;

// Intel second-level entries.
constexpr std::uint64_t VTD_READ = 1ull << 0;
constexpr std::uint64_t VTD_WRITE = 1ull << 1;

// First-stage entries, in the CPU's format (VT-d first stage, AMD-Vi v2). Requests come without
// supervisor privilege, so every level is a user page. Accessed and dirty are set up front: the
// IOMMU would write them back. Such tables can't refuse reads.
constexpr std::uint64_t FS_PRESENT = 1ul << 0;
constexpr std::uint64_t FS_WRITE = 1ul << 1;
constexpr std::uint64_t FS_USER = 1ul << 2;
constexpr std::uint64_t FS_ACCESSED = 1ul << 5;
constexpr std::uint64_t FS_DIRTY = 1ul << 6;

// AMD-Vi v1 entries.
constexpr std::uint64_t AMD_PRESENT = 1ul << 0;
constexpr unsigned AMD_NEXT_LEVEL_SHIFT = 9;
constexpr std::uint64_t AMD_READ = 1ul << 61;
constexpr std::uint64_t AMD_WRITE = 1ul << 62;

[[nodiscard]] constexpr bool has(IoAccess access, IoAccess bit) noexcept {
  return (std::to_underlying(access) & std::to_underlying(bit)) != 0;
}

[[nodiscard]] constexpr std::size_t index_at(std::uint64_t iova, std::uint8_t level) noexcept {
  return (iova >> (12 + 9 * (level - 1))) & (ENTRIES - 1);
}

[[nodiscard]] std::uint64_t* table_at(PhysicalAddress table) noexcept {
  return DirectMap::phys_to_virt(table).as<std::uint64_t>();
}

template <IoPteFormat Fmt>
[[nodiscard]] constexpr std::uint64_t make_table_entry(PhysicalAddress table,
                                                       std::uint8_t level) noexcept {
  if constexpr (Fmt == IoPteFormat::IntelSecondLevel) {
    return (table.value() & ADDRESS_MASK) | VTD_READ | VTD_WRITE;
  } else if constexpr (Fmt == IoPteFormat::FirstStage) {
    return (table.value() & ADDRESS_MASK) | FS_PRESENT | FS_WRITE | FS_USER | FS_ACCESSED;
  } else {
    return (table.value() & ADDRESS_MASK) | AMD_PRESENT |
           (static_cast<std::uint64_t>(level - 1) << AMD_NEXT_LEVEL_SHIFT) | AMD_READ | AMD_WRITE;
  }
}

template <IoPteFormat Fmt>
[[nodiscard]] constexpr std::uint64_t make_leaf_entry(PhysicalAddress page,
                                                      IoAccess access) noexcept {
  const bool read = has(access, IoAccess::Read);
  const bool write = has(access, IoAccess::Write);
  if constexpr (Fmt == IoPteFormat::IntelSecondLevel) {
    return (page.value() & ADDRESS_MASK) | (read ? VTD_READ : 0) | (write ? VTD_WRITE : 0);
  } else if constexpr (Fmt == IoPteFormat::FirstStage) {
    return (page.value() & ADDRESS_MASK) | FS_PRESENT | FS_USER | FS_ACCESSED |
           (write ? FS_WRITE | FS_DIRTY : 0);
  } else {
    return (page.value() & ADDRESS_MASK) | AMD_PRESENT | (read ? AMD_READ : 0) |
           (write ? AMD_WRITE : 0);
  }
}

template <IoPteFormat Fmt>
[[nodiscard]] constexpr bool is_present(std::uint64_t entry) noexcept {
  if constexpr (Fmt == IoPteFormat::IntelSecondLevel) {
    return (entry & (VTD_READ | VTD_WRITE)) != 0;
  } else if constexpr (Fmt == IoPteFormat::FirstStage) {
    return (entry & FS_PRESENT) != 0;
  } else {
    return (entry & AMD_PRESENT) != 0;
  }
}

[[nodiscard]] bool is_present_dyn(IoPteFormat fmt, std::uint64_t entry) noexcept {
  switch (fmt) {
    case IoPteFormat::IntelSecondLevel:
      return is_present<IoPteFormat::IntelSecondLevel>(entry);
    case IoPteFormat::FirstStage:
      return is_present<IoPteFormat::FirstStage>(entry);
    case IoPteFormat::AmdV1:
      return is_present<IoPteFormat::AmdV1>(entry);
  }
  return false;
}

template <bool Coherent>
class FlushBatch {
  std::uintptr_t m_page{0};
  std::uintptr_t m_min{0};
  std::uintptr_t m_max{0};

 public:
  void add(const void* entry) noexcept {
    if constexpr (!Coherent) {
      const auto addr = reinterpret_cast<std::uintptr_t>(entry);
      const auto page = klib::maths::align_down(addr, std::uintptr_t{PAGE_SIZE});

      if (m_min == 0 || page != m_page) {
        commit();
        m_page = page;
        m_min = addr;
        m_max = addr + sizeof(std::uint64_t);
      } else {
        m_min = std::min(m_min, addr);
        m_max = std::max(m_max, addr + sizeof(std::uint64_t));
      }
    }
  }

  void commit() noexcept {
    if constexpr (!Coherent) {
      if (m_min < m_max) {
        hw::cache_flush_range(reinterpret_cast<const void*>(m_min), m_max - m_min);
        m_min = 0;
        m_max = 0;
      }
    }
  }
};
}  // namespace

template <IoPteFormat Fmt, bool Coherent>
struct IoPageTableOps {
  static std::expected<PhysicalAddress, Error> new_table() noexcept {
    const auto table = pmm::alloc_pages_zeroed(pmm::PageMobility::Unmovable, 0);
    if (!table) [[unlikely]] {
      return std::unexpected(Error::OutOfMemory);
    }

    if constexpr (!Coherent) {
      hw::cache_flush_range(table_at(*table), PAGE_SIZE);
    }
    return *table;
  }

  static std::uint64_t* walk(const IoPageTable& tree, std::uint64_t iova, bool make,
                             std::uint8_t* stopped_level = nullptr) noexcept {
    PhysicalAddress table = tree.m_root;
    for (std::uint8_t level = tree.m_levels; level > 1; --level) {
      std::uint64_t& entry = table_at(table)[index_at(iova, level)];
      if (!is_present<Fmt>(entry)) {
        if (!make) {
          if (stopped_level != nullptr) {
            *stopped_level = level;
          }
          return nullptr;
        }

        const auto next = new_table();
        if (!next) [[unlikely]] {
          return nullptr;
        }

        entry = make_table_entry<Fmt>(*next, level);
        if constexpr (!Coherent) {
          hw::cache_flush_range(&entry, sizeof(entry));
        }
      }

      table = PhysicalAddress{entry & ADDRESS_MASK};
    }

    return &table_at(table)[index_at(iova, 1)];
  }

  static std::size_t unmap_locked(const IoPageTable& tree, std::uint64_t start,
                                  std::uint64_t end) noexcept {
    FlushBatch<Coherent> batch{};
    std::size_t pages = 0;

    for (std::uint64_t addr = start; addr < end;) {
      std::uint8_t stopped_level = 1;
      std::uint64_t* base_leaf = walk(tree, addr, false, &stopped_level);
      if (base_leaf == nullptr) {
        const std::uint64_t step = std::uint64_t{PAGE_SIZE} << (9 * (stopped_level - 1));
        addr = std::min(end, klib::maths::align_down(addr, step) + step);
        continue;
      }

      const std::size_t idx1 = index_at(addr, 1);
      const std::size_t rem_pages = static_cast<std::size_t>((end - addr) >> PAGE_SHIFT_4KB);
      const std::size_t chunk_pages = std::min(rem_pages, ENTRIES - idx1);
      for (std::size_t k = 0; k < chunk_pages; ++k) {
        if (is_present<Fmt>(base_leaf[k])) {
          base_leaf[k] = 0;
          batch.add(&base_leaf[k]);
          ++pages;
        }
      }

      addr += static_cast<std::uint64_t>(chunk_pages) << PAGE_SHIFT_4KB;
    }

    batch.commit();
    return pages;
  }

  static std::expected<void, Error> map(const IoPageTable& tree, std::uint64_t iova,
                                        PhysicalAddress phys, std::size_t bytes,
                                        IoAccess access) noexcept {
    const utils::PreemptGuard guard{tree.m_lock};
    FlushBatch<Coherent> batch{};

    for (std::size_t done = 0; done < bytes;) {
      const std::uint64_t addr = iova + done;
      std::uint64_t* base_leaf = walk(tree, addr, true);
      if (base_leaf == nullptr) [[unlikely]] {
        batch.commit();
        (void)unmap_locked(tree, iova, addr);
        return std::unexpected(Error::OutOfMemory);
      }

      const std::size_t idx1 = index_at(addr, 1);
      const std::size_t rem_pages = (bytes - done) >> PAGE_SHIFT_4KB;
      const std::size_t chunk_pages = std::min(rem_pages, ENTRIES - idx1);
      for (std::size_t k = 0; k < chunk_pages; ++k) {
        if (is_present<Fmt>(base_leaf[k])) [[unlikely]] {
          batch.commit();
          (void)unmap_locked(tree, iova, addr + (k << PAGE_SHIFT_4KB));
          return std::unexpected(Error::AlreadyMapped);
        }

        base_leaf[k] = make_leaf_entry<Fmt>(phys + done + (k << PAGE_SHIFT_4KB), access);
        batch.add(&base_leaf[k]);
      }

      done += chunk_pages << PAGE_SHIFT_4KB;
    }

    batch.commit();
    return {};
  }

  static std::size_t unmap(const IoPageTable& tree, std::uint64_t start,
                           std::uint64_t end) noexcept {
    const utils::PreemptGuard guard{tree.m_lock};
    return unmap_locked(tree, start, end);
  }

  static std::optional<PhysicalAddress> translate(const IoPageTable& tree,
                                                  std::uint64_t iova) noexcept {
    const utils::PreemptGuard guard{tree.m_lock};
    const std::uint64_t* leaf = walk(tree, iova, false);
    if (leaf == nullptr || !is_present<Fmt>(*leaf)) {
      return std::nullopt;
    }

    return PhysicalAddress{(*leaf & ADDRESS_MASK) | (iova & (PAGE_SIZE - 1))};
  }
};

namespace {
template <typename Fn>
decltype(auto) dispatch(IoPteFormat fmt, bool coherent, Fn&& fn) noexcept {
  switch (fmt) {
    case IoPteFormat::IntelSecondLevel:
      return coherent
                 ? fn(std::type_identity<IoPageTableOps<IoPteFormat::IntelSecondLevel, true>>{})
                 : fn(std::type_identity<IoPageTableOps<IoPteFormat::IntelSecondLevel, false>>{});
    case IoPteFormat::FirstStage:
      return coherent ? fn(std::type_identity<IoPageTableOps<IoPteFormat::FirstStage, true>>{})
                      : fn(std::type_identity<IoPageTableOps<IoPteFormat::FirstStage, false>>{});
    case IoPteFormat::AmdV1:
      return coherent ? fn(std::type_identity<IoPageTableOps<IoPteFormat::AmdV1, true>>{})
                      : fn(std::type_identity<IoPageTableOps<IoPteFormat::AmdV1, false>>{});
  }

  std::unreachable();
}
}  // namespace

std::expected<IoPageTable*, Error> IoPageTable::create(IoPteFormat format, std::uint8_t levels,
                                                       bool coherent) noexcept {
  if (levels < 3 || levels > 5) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  auto* tree = new (std::nothrow_t{}) IoPageTable(format, levels, coherent);
  if (tree == nullptr) [[unlikely]] {
    return std::unexpected(Error::OutOfMemory);
  }

  const auto root = dispatch(
      format, coherent, []<typename Ops>(std::type_identity<Ops>) { return Ops::new_table(); });
  if (!root) [[unlikely]] {
    delete tree;
    return std::unexpected(root.error());
  }

  tree->m_root = *root;
  return tree;
}

void IoPageTable::free_tree(PhysicalAddress table, std::uint8_t level) noexcept {
  if (level > 1) {
    const std::uint64_t* entries = table_at(table);
    for (std::size_t i = 0; i < ENTRIES; ++i) {
      if (is_present_dyn(m_format, entries[i])) {
        free_tree(PhysicalAddress{entries[i] & ADDRESS_MASK}, static_cast<std::uint8_t>(level - 1));
      }
    }
  }

  pmm::free_pages(table, 0);
}

IoPageTable::~IoPageTable() noexcept {
  if (!m_root.is_null()) {
    free_tree(m_root, m_levels);
  }
}

std::expected<void, Error> IoPageTable::map(std::uint64_t iova, PhysicalAddress phys,
                                            std::size_t bytes, IoAccess access) noexcept {
  if (iova % PAGE_SIZE != 0 || !phys.is_aligned(PAGE_SIZE) || bytes % PAGE_SIZE != 0 || bytes == 0)
      [[unlikely]] {
    return std::unexpected(Error::InvalidAlignment);
  }

  const std::uint64_t lim = limit();
  if (iova >= lim || bytes > lim - iova) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  return dispatch(m_format, m_coherent, [&]<typename Ops>(std::type_identity<Ops>) {
    return Ops::map(*this, iova, phys, bytes, access);
  });
}

std::size_t IoPageTable::unmap(std::uint64_t iova, std::size_t bytes) noexcept {
  const std::uint64_t lim = limit();
  if (bytes == 0 || iova >= lim) {
    return 0;
  }

  const std::uint64_t start = klib::maths::align_down(iova, PAGE_SIZE);
  const auto sum = klib::maths::checked_add<std::uint64_t>(iova, bytes);
  const auto aligned_end = sum ? klib::maths::align_up_checked(*sum, PAGE_SIZE) : std::nullopt;
  const std::uint64_t end = aligned_end ? std::min(*aligned_end, lim) : lim;

  return dispatch(m_format, m_coherent, [&]<typename Ops>(std::type_identity<Ops>) {
    return Ops::unmap(*this, start, end);
  });
}

std::optional<PhysicalAddress> IoPageTable::translate(std::uint64_t iova) const noexcept {
  if (iova >= limit()) {
    return std::nullopt;
  }

  return dispatch(m_format, m_coherent, [&]<typename Ops>(std::type_identity<Ops>) {
    return Ops::translate(*this, iova);
  });
}
}  // namespace kernel::memory::vmm
