module erebus.kernel;

import erebus.libc;
import std;
import :base;
import :hal_core;
import :hal_cpu_io;
import :hal_drivers;
import :hal_patch_irq;
import :heap_rcu;
import :percpu;
import :sched_core;
import :sched_sync;
import :thread;
import :vm;

namespace kernel::hw {
namespace {
template <typename T, std::size_t InlineCap>
void push_cpu_entry(const T& entry, std::array<T, InlineCap>& inline_buf, T*& heap_ptr,
                    std::size_t& count, std::size_t& cap, bool& truncated,
                    bool can_alloc) noexcept {
  T* base = heap_ptr != nullptr ? heap_ptr : inline_buf.data();
  if (count == cap) {
    if (!can_alloc) {
      truncated = true;
      return;
    }

    std::size_t new_cap = cap * 2;
    auto* grown = static_cast<T*>(memory::heap::kmalloc(new_cap * sizeof(T), alignof(T)));
    if (grown == nullptr) [[unlikely]] {
      truncated = true;
      return;
    }

    for (std::size_t i = 0; i < count; ++i) {
      grown[i] = base[i];
    }

    if (heap_ptr != nullptr) {
      memory::heap::kfree(heap_ptr);
    }

    heap_ptr = grown;
    cap = new_cap;
    base = grown;
  }

  base[count++] = entry;
}

constexpr std::uint32_t decode_amd_l2_assoc(std::uint32_t encoded) noexcept {
  switch (encoded) {
    case 0x0:
      return 0;  // Disabled
    case 0x1:
      return 1;  // Direct mapped
    case 0x2:
      return 2;  // 2-way
    case 0x4:
      return 4;  // 4-way
    case 0x6:
      return 8;  // 8-way
    case 0x8:
      return 16;  // 16-way
    case 0xA:
      return 32;  // 32-way
    case 0xB:
      return 48;  // 48-way
    case 0xC:
      return 64;  // 64-way
    case 0xD:
      return 96;  // 96-way
    case 0xE:
      return 128;  // 128-way
    case 0xF:
      return 0xFF;  // Fully associative
    default:
      return 0;
  }
}
}  // namespace

void CpuInfo::parse_brand() noexcept {
  if (m_max_ext_leaf >= 0x80000004) {
    for (std::uint32_t i = 0; i < 3; ++i) {
      auto r = query(0x80000002 + i);
      std::memcpy(m_brand_string.data() + (i * 16), &r, 16);
    }
  }
}

void CpuInfo::parse_caches(bool can_alloc) noexcept {
  m_num_caches = 0;
  m_caches_truncated = false;
  std::uint32_t cache_leaf = (m_vendor == Vendor::Amd) ? 0x8000001D : 0x04;

  // AMD only fills in 0x8000001D when TOPOEXT is set.
  constexpr std::uint32_t TOPOEXT = 1u << 22;
  bool amd_ok = m_vendor == Vendor::Amd && m_max_ext_leaf >= cache_leaf &&
                (m_leaves[3][std::to_underlying(Reg::ECX)] & TOPOEXT) != 0;

  if (amd_ok || (m_vendor == Vendor::Intel && m_max_leaf >= cache_leaf)) {
    for (std::uint32_t i = 0;; ++i) {
      auto [eax, ebx, ecx, edx] = query(cache_leaf, i);
      std::uint32_t type = eax & 0x1F;
      if (type == 0) {
        break;
      }

      CacheInfo c{};
      c.type = static_cast<CacheType>(type);
      c.level = (eax >> 5) & 0x7;
      c.ways = ((ebx >> 22) & 0x3FF) + 1;
      c.line_size = (ebx & 0xFFF) + 1;
      std::uint32_t partitions = ((ebx >> 12) & 0x3FF) + 1;
      c.sets = ecx + 1;
      c.threads_sharing = ((eax >> 14) & 0xFFF) + 1;
      c.size_bytes = c.ways * partitions * c.line_size * c.sets;

      push_cpu_entry(c, m_inline_caches, m_caches_ptr, m_num_caches, m_caches_cap,
                     m_caches_truncated, can_alloc);
      if (m_caches_truncated && !can_alloc) {
        break;
      }
    }
  }
}

void CpuInfo::parse_tlb(bool can_alloc) noexcept {
  m_num_tlbs = 0;
  m_tlbs_truncated = false;
  if (m_vendor == Vendor::Intel && m_max_leaf >= 0x18) {
    std::uint32_t max_subleaf = query(0x18, 0).eax;
    for (std::uint32_t i = 0; i <= max_subleaf; ++i) {
      auto r = query(0x18, i);
      std::uint32_t type = r.edx & 0x1F;
      if (type == 0) {
        continue;
      }

      TlbInfo t{};
      t.type = static_cast<CacheType>(type);
      t.ways = (r.ebx >> 16) & 0xFFFF;
      std::uint32_t ways_for_entries = t.ways != 0 ? t.ways : 1;
      t.entries = r.ecx * ways_for_entries;

      std::uint32_t page_mask = r.ebx & 0xF;
      if (page_mask & 1) {
        t.page_size = PageSize::Size4K;
      } else if (page_mask & 2) {
        t.page_size = PageSize::Size2M;
      } else if (page_mask & 4) {
        t.page_size = PageSize::Size4M;
      } else if (page_mask & 8) {
        t.page_size = PageSize::Size1G;
      } else {
        t.page_size = PageSize::Unknown;
      }

      push_cpu_entry(t, m_inline_tlbs, m_tlbs_ptr, m_num_tlbs, m_tlbs_cap, m_tlbs_truncated,
                     can_alloc);
      if (m_tlbs_truncated && !can_alloc) {
        break;
      }
    }

    return;
  }

  if (m_vendor == Vendor::Amd) {
    auto push = [this, can_alloc](std::uint32_t reg, PageSize size, bool is_l2) {
      std::uint32_t d_entries = is_l2 ? ((reg >> 16) & 0xFFF) : ((reg >> 16) & 0xFF);
      if (d_entries > 0) {
        TlbInfo t{
            .type = CacheType::Data,
            .page_size = size,
            .entries = d_entries,
            .ways = is_l2 ? decode_amd_l2_assoc((reg >> 28) & 0xF) : ((reg >> 24) & 0xFF),
        };
        push_cpu_entry(t, m_inline_tlbs, m_tlbs_ptr, m_num_tlbs, m_tlbs_cap, m_tlbs_truncated,
                       can_alloc);
      }

      std::uint32_t i_entries = is_l2 ? (reg & 0xfff) : (reg & 0xff);
      if (i_entries > 0) {
        TlbInfo t{
            .type = CacheType::Instruction,
            .page_size = size,
            .entries = i_entries,
            .ways = is_l2 ? decode_amd_l2_assoc((reg >> 12) & 0xF) : ((reg >> 8) & 0xFF),
        };
        push_cpu_entry(t, m_inline_tlbs, m_tlbs_ptr, m_num_tlbs, m_tlbs_cap, m_tlbs_truncated,
                       can_alloc);
      }
    };

    // Leaf 0x80000005: L1 TLBs
    if (m_max_ext_leaf >= 0x80000005) {
      auto r = query(0x80000005);
      push(r.ebx, PageSize::Size4K, false);
      push(r.eax, PageSize::Size2M, false);
    }

    // Leaf 0x80000006: L2 TLBs
    if (m_max_ext_leaf >= 0x80000006) {
      auto r = query(0x80000006);
      push(r.ebx, PageSize::Size4K, true);
      push(r.eax, PageSize::Size2M, true);
    }

    // Leaf 0x80000019: 1GB Page TLBs (L1 and L2). Both registers use the 4-bit associativity,
    // 12-bit entry count layout of the L2 leaf.
    if (m_max_ext_leaf >= 0x80000019) {
      auto r = query(0x80000019);
      push(r.eax, PageSize::Size1G, true);
      push(r.ebx, PageSize::Size1G, true);
    }
  }
}

void CpuInfo::parse_topology(bool can_alloc) noexcept {
  m_num_topology = 0;
  m_topology_truncated = false;
  auto try_x2apic_topo = [this, can_alloc](std::uint32_t leaf) noexcept {
    for (std::uint32_t i = 0;; ++i) {
      auto r = query(leaf, i);
      std::uint32_t type = (r.ecx >> 8) & 0xFF;
      if (type == 0) {
        break;
      }

      TopologyInfo t{};
      t.level_type = static_cast<TopoLevel>(type);
      t.id_shift = r.eax & 0x1F;
      t.logical_processors = r.ebx & 0xFFFF;
      push_cpu_entry(t, m_inline_topology, m_topology_ptr, m_num_topology, m_topology_cap,
                     m_topology_truncated, can_alloc);
      if (m_topology_truncated && !can_alloc) {
        break;
      }
    }
  };

  if (m_max_leaf >= 0x1F) {
    try_x2apic_topo(0x1F);
  }

  if (m_num_topology == 0 && m_max_leaf >= 0xB) {
    try_x2apic_topo(0xB);
  }

  if (m_num_topology == 0 && m_vendor == Vendor::Amd && m_max_ext_leaf >= 0x8000001E &&
      (m_leaves[3][std::to_underlying(Reg::ECX)] & (1u << 22)) != 0) {
    auto r = query(0x8000001E);

    TopologyInfo t{};
    t.level_type = TopoLevel::SMT;
    t.logical_processors = ((r.ebx >> 8) & 0xFF) + 1;
    push_cpu_entry(t, m_inline_topology, m_topology_ptr, m_num_topology, m_topology_cap,
                   m_topology_truncated, can_alloc);
  }
}

void CpuInfo::parse_hypervisor() noexcept {
  if (m_is_virtualized) {
    auto r = query(0x40000000);
    std::array<char, 13> hv{};
    std::memcpy(hv.data() + 0, &r.ebx, 4);
    std::memcpy(hv.data() + 4, &r.ecx, 4);
    std::memcpy(hv.data() + 8, &r.edx, 4);

    std::string_view hv_sv{hv.data()};
    if (hv_sv == "KVMKVMKVM") {
      m_hypervisor = Hypervisor::Kvm;
    } else if (hv_sv == "VMwareVMware") {
      m_hypervisor = Hypervisor::Vmware;
    } else if (hv_sv == "Microsoft Hv") {
      m_hypervisor = Hypervisor::HyperV;
    } else if (hv_sv == "XenVMMXenVMM") {
      m_hypervisor = Hypervisor::Xen;
    } else if (hv_sv == "TCGTCGTCGTCG") {
      m_hypervisor = Hypervisor::Qemu;
    } else if (hv_sv == "VBoxVBoxVBox") {
      m_hypervisor = Hypervisor::VirtualBox;
    } else if (hv_sv == " lrpepyh  vr") {
      m_hypervisor = Hypervisor::Parallels;
    } else if (hv_sv == "bhyve bhyve ") {
      m_hypervisor = Hypervisor::Bhyve;
    } else {
      m_hypervisor = Hypervisor::Unknown;
    }
  }
}

void CpuInfo::parse_fms(std::uint32_t eax) noexcept {
  m_stepping = eax & 0xF;
  std::uint32_t base_model = (eax >> 4) & 0xF;
  std::uint32_t base_family = (eax >> 8) & 0xF;
  m_processor_type = (eax >> 12) & 0x3;
  std::uint32_t ext_model = (eax >> 16) & 0xF;
  std::uint32_t ext_family = (eax >> 20) & 0xF;

  // The extended fields only count for families 6 and 15 (Intel SDM Vol. 2A, CPUID leaf 1).
  if (base_family == 0xF) {
    m_family = base_family + ext_family;
    m_model = base_model | (ext_model << 4);
  } else if (base_family == 0x6) {
    m_family = base_family;
    m_model = base_model | (ext_model << 4);
  } else {
    m_family = base_family;
    m_model = base_model;
  }
}

void CpuInfo::parse_frequencies() noexcept {
  if (m_vendor == Vendor::Intel && m_max_leaf >= 0x16) {
    auto [eax, ebx, ecx, edx] = query(0x16);
    m_base_mhz = eax & 0xFFFF;
    m_max_mhz = ebx & 0xFFFF;
    m_bus_mhz = ecx & 0xFFFF;
  }
}

void CpuInfo::initialize(bool can_alloc) noexcept {
  auto r0 = query(0);
  m_max_leaf = r0.eax;

  std::memcpy(m_vendor_string.data(), &r0.ebx, 4);
  std::memcpy(m_vendor_string.data() + 4, &r0.edx, 4);
  std::memcpy(m_vendor_string.data() + 8, &r0.ecx, 4);

  std::string_view vendor_sv{m_vendor_string.data()};
  if (vendor_sv == "GenuineIntel") {
    m_vendor = Vendor::Intel;
  } else if (vendor_sv == "AuthenticAMD") {
    m_vendor = Vendor::Amd;
  }

  auto rx = query(0x80000000);
  m_max_ext_leaf = rx.eax;

  if (m_max_leaf >= 1) {
    auto r = query(1);
    m_leaves[0] = {r.eax, r.ebx, r.ecx, r.edx};
    m_is_virtualized = (r.ecx & (1u << 31)) != 0;
    m_clflush_size = ((r.ebx >> 8) & 0xFF) * 8;
    parse_fms(r.eax);
  }

  if (m_max_leaf >= 5) {
    auto r5 = query(5);
    m_leaves[6] = {r5.eax, r5.ebx, r5.ecx, r5.edx};
  }

  if (m_max_leaf >= 7) {
    auto r = query(7, 0);
    m_leaves[1] = {r.eax, r.ebx, r.ecx, r.edx};
    if (r.eax >= 1) {
      r = query(7, 1);
      m_leaves[2] = {r.eax, r.ebx, r.ecx, r.edx};
    }
  }

  // Which XSAVE variants exist. Leaf 0xD means nothing on a CPU without XSAVE.
  if (m_max_leaf >= 0xD && has<Feature::XSAVE>()) {
    auto [eax, ebx, ecx, edx] = query(0xD, 1);
    m_leaves[5] = {eax, ebx, ecx, edx};
  }

  if (m_max_ext_leaf >= 0x80000001) {
    auto [eax, ebx, ecx, edx] = query(0x80000001);
    m_leaves[3] = {eax, ebx, ecx, edx};
  }

  if (m_max_ext_leaf >= 0x80000007) {
    auto r7 = query(0x80000007);
    m_leaves[7] = {r7.eax, r7.ebx, r7.ecx, r7.edx};
  }

  if (m_max_ext_leaf >= 0x80000008) {
    auto [eax, ebx, ecx, edx] = query(0x80000008);
    m_leaves[4] = {eax, ebx, ecx, edx};
    m_phys_addr_bits = eax & 0xFF;
    m_virt_addr_bits = (eax >> 8) & 0xFF;

    if (m_vendor == Vendor::Amd) {
      m_apic_id_core_id_size = (ecx >> 12) & 0xF;
    }
  }

  // Leaf 0x1A only means something on hybrid parts, where it tells P- and E-cores apart.
  if (m_max_leaf >= 0x1A && has<Feature::HYBRID>()) {
    m_core_type = static_cast<CoreType>(query(0x1A).eax >> 24);
  }

  parse_brand();
  parse_frequencies();
  parse_caches(can_alloc);
  parse_tlb(can_alloc);
  parse_topology(can_alloc);
  parse_hypervisor();
  m_uarch = decode_uarch();
}

void CpuInfo::reparse_if_truncated() noexcept {
  if (m_caches_truncated) {
    parse_caches(true);
  }
  if (m_tlbs_truncated) {
    parse_tlb(true);
  }
  if (m_topology_truncated) {
    parse_topology(true);
  }
}

UArch CpuInfo::decode_uarch() const noexcept {
  if (m_vendor == Vendor::Intel) {
    if (m_family == 6) {
      switch (m_model) {
        case 0x1A:
        case 0x1E:
        case 0x1F:
        case 0x2E:
          return UArch::Nehalem;
        case 0x25:
        case 0x2C:
        case 0x2F:
          return UArch::Westmere;
        case 0x2A:
        case 0x2D:
          return UArch::SandyBridge;
        case 0x3A:
        case 0x3E:
          return UArch::IvyBridge;
        case 0x3C:
        case 0x3F:
        case 0x45:
        case 0x46:
          return UArch::Haswell;
        case 0x3D:
        case 0x47:
        case 0x4F:
        case 0x56:
          return UArch::Broadwell;
        case 0x4E:
        case 0x5E:
          return UArch::Skylake;
        case 0x55:
          return UArch::CascadeLake;
        case 0x8E:
        case 0x9E:
          return UArch::KabyLake_CoffeeLake;
        case 0x7D:
        case 0x7E:
        case 0x9D:
        case 0x6A:
        case 0x6C:
          return UArch::IceLake;
        case 0x8C:
        case 0x8D:
          return UArch::TigerLake;
        case 0x97:
        case 0x9A:
          return UArch::AlderLake;
        case 0xB7:
        case 0xBA:
        case 0xBF:
          return UArch::RaptorLake;
        case 0xAA:
        case 0xAC:
          return UArch::MeteorLake;
        case 0xC5:
        case 0xC6:
        case 0xBD:
          return UArch::ArrowLake_LunarLake;
        case 0x8F:
          return UArch::SapphireRapids;
        case 0xCF:
          return UArch::EmeraldRapids;
        case 0x37:
        case 0x4A:
        case 0x4D:
        case 0x5A:
        case 0x5D:
          return UArch::Silvermont;
        case 0x4C:
        case 0x5C:
        case 0x5F:
        case 0x7A:
          return UArch::Goldmont;
        case 0x86:
        case 0x96:
          return UArch::Tremont;
        case 0xBE:
          return UArch::Gracemont;
        default:
          break;
      }
    }
  } else if (m_vendor == Vendor::Amd) {
    switch (m_family) {
      case 0x10:
        return UArch::K10;
      case 0x15:
        return UArch::BulldozerFamily;  // Bulldozer, Piledriver, Excavator
      case 0x16:
        return UArch::Jaguar_Puma;
      case 0x17:
        if (m_model < 0x30) return UArch::Zen1;  // Zen / Zen+
        return UArch::Zen2;
      case 0x19:
        if (m_model < 0x10 || (m_model >= 0x20 && m_model < 0x60)) return UArch::Zen3;
        return UArch::Zen4;  // Genoa, Raphael
      case 0x1A:
        return UArch::Zen5;
      default:
        break;
    }
  }

  return UArch::Unknown;
}

namespace {
utils::TicketSpinlock cpu_profile_lock;
}

std::uint64_t CpuProfileManager::generate_fingerprint() noexcept {
  auto leaf0 = CpuInfo::query(0);
  auto leaf1 = CpuInfo::query(1);
  std::uint64_t core_type = 0;

  // Leaf 0x1A only means something on hybrid parts, where it tells P- and E-cores apart.
  constexpr std::uint32_t HYBRID = 1u << 15;
  if (leaf0.eax >= 0x1A && (CpuInfo::query(7, 0).edx & HYBRID) != 0) {
    core_type = CpuInfo::query(0x1A).eax >> 24;
  }

  return (core_type << 32) | leaf1.eax;
}

const CpuInfo* CpuProfileManager::find(std::uint64_t fingerprint) const noexcept {
  if (!m_bsp_initialized.load(std::memory_order_acquire)) {
    return nullptr;
  }

  for (const ProfileNode* node = &m_bsp_profile; node != nullptr;
       node = node->next.load(std::memory_order_acquire)) {
    if (node->fingerprint.load(std::memory_order_relaxed) == fingerprint) {
      return &node->info;
    }
  }

  return nullptr;
}

const CpuInfo* CpuProfileManager::register_cpu() noexcept {
  std::uint64_t fingerprint = generate_fingerprint();

  if (const CpuInfo* info = find(fingerprint)) {
    return info;
  }

  utils::IrqSaveGuard guard(cpu_profile_lock);

  // Another CPU of the same kind may have created the profile while we waited for the lock.
  if (const CpuInfo* info = find(fingerprint)) {
    return info;
  }

  if (!m_bsp_initialized.load(std::memory_order_relaxed)) {
    m_bsp_profile.info.initialize(false);
    m_bsp_profile.fingerprint.store(fingerprint, std::memory_order_relaxed);
    m_bsp_initialized.store(true, std::memory_order_release);
    return &m_bsp_profile.info;
  }

  auto* node =
      static_cast<ProfileNode*>(memory::heap::kmalloc(sizeof(ProfileNode), alignof(ProfileNode)));
  if (node == nullptr) [[unlikely]] {
    return &m_bsp_profile.info;
  }

  std::construct_at(node);
  node->info.initialize(true);
  node->fingerprint.store(fingerprint, std::memory_order_relaxed);
  m_tail->next.store(node, std::memory_order_release);
  m_tail = node;
  return &node->info;
}

void CpuProfileManager::refresh_bsp_after_heap() noexcept {
  utils::IrqSaveGuard guard(cpu_profile_lock);
  if (m_bsp_initialized.load(std::memory_order_relaxed)) {
    m_bsp_profile.info.reparse_if_truncated();
  }
}

const CpuInfo* CpuProfileManager::get_current() const noexcept {
  if (const CpuInfo* info = find(generate_fingerprint())) {
    return info;
  }

  return m_bsp_initialized.load(std::memory_order_acquire) ? &m_bsp_profile.info : nullptr;
}
}  // namespace kernel::hw