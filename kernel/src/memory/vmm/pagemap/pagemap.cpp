module;

#include <macros/bitfield.hpp>

module erebus.kernel;

import std;
import :base;
import :hal_core;
import :hal_cpu_io;
import :hal_drivers;
import :hal_patch_irq;
import :heap_rcu;
import :pagemap_detail;
import :percpu;
import :pmm;
import :sched_core;
import :sched_sync;
import :thread;
import :vm;
import :vma;

namespace kernel::memory::vmm {
namespace {
enum class PatMemoryType : std::uint64_t {
  Uncacheable = 0x00,
  WriteCombining = 0x01,
  WriteThrough = 0x04,
  WriteProtected = 0x05,
  WriteBack = 0x06,
  UncacheableMinus = 0x07
};

class PatMsr {
  std::uint64_t m_data;

 public:
  constexpr explicit PatMsr(std::uint64_t val = 0) : m_data(val) {}
  [[nodiscard]] std::uint64_t raw() const noexcept { return m_data; }

  BF_RW(std::uint8_t, pat0, 0, 8)
  BF_RW(std::uint8_t, pat1, 8, 8)
  BF_RW(std::uint8_t, pat2, 16, 8)
  BF_RW(std::uint8_t, pat3, 24, 8)
  BF_RW(std::uint8_t, pat4, 32, 8)
  BF_RW(std::uint8_t, pat5, 40, 8)
  BF_RW(std::uint8_t, pat6, 48, 8)
  BF_RW(std::uint8_t, pat7, 56, 8)
};

// What each PAT index means with the layout programmed in initialize_hw().
constexpr CacheMode PAT_INDEX_TO_MODE[8] = {
    CacheMode::WriteBack,        CacheMode::WriteThrough,   CacheMode::UncacheableMinus,
    CacheMode::Uncacheable,      CacheMode::WriteCombining, CacheMode::WriteProtected,
    CacheMode::UncacheableMinus, CacheMode::Uncacheable,
};

// Frees a table and every table below it. Leaf frames belong to whoever mapped them.
void free_table_recursive(PhysicalAddress table_phys, std::uint8_t lvl, std::uint32_t first = 0,
                          std::uint32_t last = 512) noexcept {
  if (lvl > 1) {
    const auto* table = DirectMap::phys_to_virt(table_phys).as<PageTableEntry>();
    for (std::uint32_t i = first; i < last; ++i) {
      PTEntry entry = table[i].load(std::memory_order_relaxed);
      if (entry.get_present() && !entry.get_huge()) {
        free_table_recursive(PhysicalAddress::from_pfn(entry.get_pfn_4k()),
                             static_cast<std::uint8_t>(lvl - 1));
      }
    }
  }

  pmm::free_pages(table_phys, 0);
}
}  // namespace

AccessFlags PageMap::extract_flags(const PTEntry& s) noexcept {
  auto flags = AccessFlags::Read;

  if (s.get_rw()) {
    flags |= AccessFlags::Write;
  }

  if (s.get_user()) {
    flags |= AccessFlags::User;
  }

  if (s.get_global()) {
    flags |= AccessFlags::Global;
  }

  if (!s.get_nx()) {
    flags |= AccessFlags::Execute;
  }

  if (s.get_cow()) {
    flags |= AccessFlags::CopyOnWrite;
  }

  if (s.get_shared()) {
    flags |= AccessFlags::Shared;
  }

  if (s.get_stack()) {
    flags |= AccessFlags::Stack;
  }

  return flags;
}

CacheMode PageMap::extract_cache(const PTEntry& s, bool is_huge) noexcept {
  bool pat = is_huge ? s.get_pat_large() : s.get_pat_4k();
  std::uint32_t index = (pat ? 4u : 0u) | (s.get_pcd() ? 2u : 0u) | (s.get_pwt() ? 1u : 0u);
  return PAT_INDEX_TO_MODE[index];
}

AccessFlags PageMap::leaf_flags(VirtualAddress virt, AccessFlags flags) noexcept {
  // Kernel mappings are identical in every address space, so they can survive CR3 switches.
  // User mappings must not: a global user page would leak into the next process.
  return virt.is_upper_half() ? (flags | AccessFlags::Global) : (flags & ~AccessFlags::Global);
}

bool PageMap::is_valid_range(VirtualAddress virt, std::size_t size_bytes) const noexcept {
  unsigned va_bits = 12u + 9u * m_lvls;
  if (!virt.is_canonical(va_bits)) [[unlikely]] {
    return false;
  }

  if (size_bytes == 0) {
    return true;
  }

  auto end_incl = virt.checked_add(size_bytes - 1u);
  if (!end_incl || !end_incl->is_canonical(va_bits)) [[unlikely]] {
    return false;
  }

  return virt.is_upper_half() == end_incl->is_upper_half();
}

PageMap::PageMap() noexcept
    : m_generation{s_next_generation.fetch_add(1, std::memory_order_relaxed)},
      m_lvls{g_paging_features.levels} {
  if (!m_cpu_tracker.valid()) [[unlikely]] {
    return;
  }

  auto root_res = pmm::alloc_pages_zeroed(pmm::PageMobility::Unmovable, 0);
  if (!root_res) [[unlikely]] {
    return;  // has_root() says so
  }

  m_root_phys = *root_res;
  auto* root = DirectMap::phys_to_virt(m_root_phys).as<PageTableEntry>();

  if (s_kernel_root.value() != 0) [[likely]] {
    // Share the kernel's tables. They are all present (see below), so the copy can never miss
    // a kernel mapping created later.
    const auto* kernel_root = DirectMap::phys_to_virt(s_kernel_root).as<PageTableEntry>();
    for (std::uint32_t i = KERNEL_HALF_START; i < MAX_PAGE_ENTRIES; ++i) {
      root[i].store(kernel_root[i].load(std::memory_order_relaxed), std::memory_order_relaxed);
    }

    return;
  }

  // This is the kernel map. Populate the whole upper half now (1 MiB of tables) so that no new
  // top-level entry ever has to be added after other address spaces copied the half.
  for (std::uint32_t i = KERNEL_HALF_START; i < MAX_PAGE_ENTRIES; ++i) {
    auto table = pmm::alloc_pages_zeroed(pmm::PageMobility::Unmovable, 0);
    if (!table) [[unlikely]] {
      // Back to no map at all, for the caller to report (memory::vmm::initialize()).
      for (std::uint32_t j = KERNEL_HALF_START; j < i; ++j) {
        pmm::free_pages(
            PhysicalAddress::from_pfn(root[j].load(std::memory_order_relaxed).get_pfn_4k()), 0);
      }

      pmm::free_pages(m_root_phys, 0);
      m_root_phys = PhysicalAddress{};
      return;
    }

    root[i].store(PageTableEntry::build_directory(*table, false), std::memory_order_relaxed);
  }

  s_kernel_root = m_root_phys;
  s_kernel_map = this;
}

PageMap::~PageMap() noexcept {
  if (!has_root()) [[unlikely]] {
    return;
  }

  if (is_kernel()) [[unlikely]] {
    utils::logger::fatal("Attempted to destroy the kernel page map!\n");
  }

  // A CPU that went on to a kernel thread still runs on these tables, and the root goes back to
  // the PMM below, kernel half and all.
  tlb::ShootdownCoordinator::retire(this);

  // The upper half belongs to the kernel and is shared by everyone; only free our own half.
  free_table_recursive(m_root_phys, m_lvls, 0, KERNEL_HALF_START);
}

void early_initialize_hw() noexcept {
  const hw::CpuInfo* info = hw::profile_manager.get_current();
  PagingFeatures& f = g_paging_features;

  f.huge_1g = info->has<hw::Feature::GIB>();
  f.smap = info->has<hw::Feature::SMAP>();
  f.smep = info->has<hw::Feature::SMEP>();
  f.nx = info->has<hw::Feature::NX>();
  f.pge = info->has<hw::Feature::PGE>();
  f.umip = info->has<hw::Feature::UMIP>();
  f.pke = info->has<hw::Feature::PKU>();
  f.pcid = f.pge && info->has<hw::Feature::PCID>();
  f.invpcid = info->has<hw::Feature::INVPCID>();
  f.invlpgb = info->has<hw::Feature::INVLPGB>();
  f.tce = info->has<hw::Feature::TCE>();

  if (f.invlpgb) {
    auto ext8 = info->query(0x80000008, 0);
    f.invlpgb_max_count = static_cast<std::uint16_t>(ext8.edx & 0xFFFFu);
  }

  f.levels = hw::read::cr4().get_la57() ? 5 : 4;
  f.lower_half_end = std::uintptr_t{1} << (PAGE_SHIFT_4KB + 9 * f.levels - 1);
  f.nx_mask = f.nx ? PTEntry{}.with_nx().raw() : 0;
  f.pkey_mask = f.pke ? std::uint8_t{0xFu} : std::uint8_t{0u};
}

void initialize_hw() noexcept {
  const PagingFeatures& f = g_paging_features;

  hw::EFER efer = hw::read::efer();
  efer.set_nxe(f.nx);
  efer.set_tce(f.tce);
  hw::write::efer(efer);

  hw::CR0 cr0 = hw::read::cr0()
                    .without_em()    // emulation off
                    .with_mp(true)   // monitor co-processor on
                    .with_ne(true)   // native exceptions on
                    .with_wp(true)   // kernel write protection on
                    .with_pg(true);  // paging on
  hw::write::cr0(cr0);

  // Turning PCIDE on requires CR3[11:0] == 0.
  if (f.pcid) {
    hw::write::cr3(hw::CR3::build_legacy(hw::read::cr3().extract_address()));
  }

  hw::CR4 cr4 = hw::read::cr4();
  cr4.set_pae(true);
  cr4.set_pge(f.pge);
  cr4.set_smep(f.smep);
  cr4.set_smap(f.smap);
  cr4.set_umip(f.umip);
  cr4.set_pke(f.pke);
  cr4.set_pcide(f.pcid);
  hw::write::cr4(cr4);

  // Indices 0-3 keep their power-on meaning so PWT/PCD alone still behave as documented;
  // build_schema() and PAT_INDEX_TO_MODE depend on exactly this layout.
  if (hw::profile_manager.get_current()->has<hw::Feature::PAT>()) {
    constexpr std::uint32_t MSR_PAT = 0x00000277;

    PatMsr pat{0};
    pat.set_pat0(std::to_underlying(PatMemoryType::WriteBack));
    pat.set_pat1(std::to_underlying(PatMemoryType::WriteThrough));
    pat.set_pat2(std::to_underlying(PatMemoryType::UncacheableMinus));
    pat.set_pat3(std::to_underlying(PatMemoryType::Uncacheable));
    pat.set_pat4(std::to_underlying(PatMemoryType::WriteCombining));
    pat.set_pat5(std::to_underlying(PatMemoryType::WriteProtected));
    pat.set_pat6(std::to_underlying(PatMemoryType::UncacheableMinus));
    pat.set_pat7(std::to_underlying(PatMemoryType::Uncacheable));
    hw::write::msr(MSR_PAT, pat.raw());

    // Reprogramming PAT requires invalidating cached translations (Intel SDM Vol. 3A 13.12.4).
    if (cr4.get_pge()) {
      hw::write::cr4(cr4.with_pge(false));
      hw::write::cr4(cr4);
    } else {
      hw::write::cr3(hw::read::cr3());
    }
  }
}
}  // namespace kernel::memory::vmm
