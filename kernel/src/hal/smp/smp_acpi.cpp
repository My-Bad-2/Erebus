module;

#include <uacpi/acpi.h>
#include <uacpi/tables.h>

module erebus.kernel;

import std;
import :base;
import :hal_core;
import :hal_cpu_io;
import :hal_drivers;
import :hal_patch_irq;
import :heap_rcu;
import :percpu;
import :pmm;
import :priv_smp;
import :sched_core;
import :thread;
import :vm;
import :vma;

namespace kernel::hw::smp::detail {
namespace {
struct ApicAffinity {
  std::uint32_t apic_id;
  std::uint32_t domain;
};

[[nodiscard]] std::optional<ApicAffinity> affinity_of(const acpi_entry_hdr* hdr) noexcept {
  if (hdr->type == ACPI_SRAT_ENTRY_TYPE_PROCESSOR_AFFINITY) {
    const auto* p = drivers::acpi::entry_as<acpi_srat_processor_affinity>(hdr);
    if (!p || (p->flags & ACPI_SRAT_PROCESSOR_ENABLED) == 0) {
      return std::nullopt;
    }

    // The domain is split: bits 7:0 up front, 31:8 further down (zero before SRAT revision 2).
    std::uint32_t domain = p->proximity_domain_low |
                           (std::uint32_t{p->proximity_domain_high[0]} << 8) |
                           (std::uint32_t{p->proximity_domain_high[1]} << 16) |
                           (std::uint32_t{p->proximity_domain_high[2]} << 24);
    return ApicAffinity{.apic_id = p->id, .domain = domain};
  }

  if (hdr->type == ACPI_SRAT_ENTRY_TYPE_X2APIC_AFFINITY) {
    const auto* p = drivers::acpi::entry_as<acpi_srat_x2apic_affinity>(hdr);
    if (!p || (p->flags & ACPI_SRAT_PROCESSOR_ENABLED) == 0) {
      return std::nullopt;
    }

    return ApicAffinity{p->id, p->proximity_domain};
  }

  return std::nullopt;
}
}  // namespace

void assign_numa_nodes() noexcept {
  using namespace drivers::acpi;

  auto srat_res = Table::find<"SRAT">();
  if (!srat_res) {
    return;
  }

  Table srat = std::move(*srat_res);
  auto payload = srat.payload<acpi_srat>();
  if (!payload) {
    return;
  }

  std::size_t count = 0;
  for (const acpi_entry_hdr* hdr : *payload) {
    count += affinity_of(hdr).has_value();
  }

  if (count == 0) {
    return;
  }

  auto* map = static_cast<ApicAffinity*>(memory::heap::kmalloc(sizeof(ApicAffinity) * count));
  if (!map) {
    utils::logger::warn("SMP: out of memory for the CPU affinity table, assuming one node\n");
    return;
  }

  std::size_t filled = 0;
  for (const acpi_entry_hdr* hdr : *payload) {
    if (auto affinity = affinity_of(hdr)) {
      map[filled++] = *affinity;
    }
  }

  std::span table{map, filled};
  std::ranges::sort(table, {}, &ApicAffinity::apic_id);

  const memory::pmm::TopologyParser& topology = memory::pmm::g_topology;
  std::uint32_t memoryless = 0;

  for (std::uint32_t cpu = 0; cpu < g_possible; ++cpu) {
    CpuEntry& e = g_cpus[cpu];
    auto it = std::ranges::lower_bound(table, e.apic_id, {}, &ApicAffinity::apic_id);
    if (it == table.end() || it->apic_id != e.apic_id) {
      continue;
    }

    std::uint32_t node = topology.get_internal_node_id(it->domain);
    if (node >= topology.active_nodes()) {
      ++memoryless;
      continue;
    }

    e.numa_node = node;
  }

  if (memoryless != 0) {
    utils::logger::warn("SMP: {} CPU(s) sit in NUMA domains without memory, using node 0\n",
                        memoryless);
  }

  memory::heap::kfree(map);
}

void assign_nmi_sources() noexcept {
  using namespace drivers::acpi;

  auto madt_res = Table::find<ACPI_MADT_SIGNATURE>();
  if (!madt_res) {
    return;
  }

  Table madt = std::move(*madt_res);
  auto payload = madt.payload<acpi_madt>();
  if (!payload) {
    return;
  }

  struct UidIndex {
    std::uint32_t uid;
    std::uint32_t cpu;
  };

  auto* index = static_cast<UidIndex*>(memory::heap::kmalloc(sizeof(UidIndex) * g_possible));
  if (!index) {
    utils::logger::warn("SMP: out of memory for the NMI source table, LINT NMIs stay masked\n");
    return;
  }

  for (std::uint32_t cpu = 0; cpu < g_possible; ++cpu) {
    index[cpu] = {g_cpus[cpu].acpi_uid, cpu};
  }

  std::span uids{index, g_possible};
  std::ranges::sort(uids, {}, &UidIndex::uid);

  auto apply = [](CpuEntry& e, std::uint8_t lint, std::uint16_t flags) {
    e.nmi_lints |= static_cast<std::uint8_t>(1u << lint);
    if ((flags & ACPI_MADT_POLARITY_MASK) == ACPI_MADT_POLARITY_ACTIVE_LOW) {
      e.nmi_active_low |= static_cast<std::uint8_t>(1u << lint);
    }
  };

  for (const acpi_entry_hdr* hdr : *payload) {
    std::uint32_t uid;
    std::uint16_t flags;
    std::uint8_t lint;
    bool everyone;

    if (hdr->type == ACPI_MADT_ENTRY_TYPE_LAPIC_NMI) {
      const auto* nmi = entry_as<acpi_madt_lapic_nmi>(hdr);
      if (!nmi) {
        continue;
      }

      uid = nmi->uid;
      flags = nmi->flags;
      lint = nmi->lint;
      everyone = nmi->uid == 0xFF;
    } else if (hdr->type == ACPI_MADT_ENTRY_TYPE_LOCAL_X2APIC_NMI) {
      const auto* nmi = entry_as<acpi_madt_x2apic_nmi>(hdr);
      if (!nmi) {
        continue;
      }

      uid = nmi->uid;
      flags = nmi->flags;
      lint = nmi->lint;
      everyone = nmi->uid == 0xFFFFFFFF;
    } else {
      continue;
    }

    if (lint > 1) {
      continue;
    }

    if (everyone) {
      for (std::uint32_t cpu = 0; cpu < g_possible; ++cpu) {
        apply(g_cpus[cpu], lint, flags);
      }

      continue;
    }

    auto it = std::ranges::lower_bound(uids, uid, {}, &UidIndex::uid);
    if (it != uids.end() && it->uid == uid) {
      apply(g_cpus[it->cpu], lint, flags);
    }
  }

  memory::heap::kfree(index);
}

bool fadt_forces_physical_destinations() noexcept {
  acpi_fadt* fadt = nullptr;
  return uacpi_table_fadt(&fadt) == UACPI_STATUS_OK && fadt &&
         (fadt->flags & ACPI_FORCE_APIC_PHYS_DEST_MODE) != 0;
}
}  // namespace kernel::hw::smp::detail
