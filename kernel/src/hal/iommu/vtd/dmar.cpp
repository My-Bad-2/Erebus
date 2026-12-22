module;

#include <uacpi/acpi.h>

#include <cstddef>

#include "hal/iommu/backend_macros.hpp"

module erebus.kernel;

import std;
import :base;
import :devices;
import :hal_core;
import :hal_cpu_io;
import :hal_drivers;
import :hal_patch_irq;
import :heap_rcu;
import :ipc_core;
import :ipc_objects;
import :pagemap_detail;
import :percpu;
import :pmm;
import :priv_vtd_iommu;
import :proc;
import :sched_core;
import :sched_sync;
import :thread;
import :vm;
import :vma;

namespace kernel::hw::iommu::vtd::detail {
namespace {
[[nodiscard]] bool covers_explicitly(const Unit& unit, Source source) noexcept {
  if (unit.segment != source.segment) {
    return false;
  }

  for (const Range& scope : unit.scopes) {
    if (source.requester_id >= scope.first && source.requester_id <= scope.last) {
      return true;
    }
  }

  return false;
}

struct Resolved {
  drivers::pci::Address device;
  bool found;
};

[[nodiscard]] Resolved resolve(std::uint16_t segment, const acpi_dmar_dss& scope) noexcept {
  std::size_t path_bytes = scope.length - offsetof(acpi_dmar_dss, path);
  if (path_bytes < 2 || (path_bytes & 1u) != 0) [[unlikely]] {
    return {
        .device = {},
        .found = false,
    };
  }

  std::size_t pairs = path_bytes / 2;
  const auto* path = reinterpret_cast<const std::uint8_t*>(&scope.path[0]);
  drivers::pci::Address at{.segment = segment, .bus = scope.start_bus};
  for (std::size_t i = 0; i < pairs; ++i) {
    at.device = path[2 * i];
    at.function = path[2 * i + 1];

    if (i + 1 < pairs) {
      auto secondary = drivers::pci::read<std::uint8_t>(at, regs::BRIDGE_SECONDARY_BUS);
      if (!secondary) {
        return {
            .device = at,
            .found = false,
        };
      }

      at.bus = *secondary;
    }
  }

  return {at, true};
}

template <typename Visit>
void for_each_scope(const std::uint8_t* first, const std::uint8_t* end, Visit&& visit) noexcept {
  while (end - first >= static_cast<std::ptrdiff_t>(offsetof(acpi_dmar_dss, path))) {
    const auto* scope = reinterpret_cast<const acpi_dmar_dss*>(first);
    if (scope->length < offsetof(acpi_dmar_dss, path) || scope->length > end - first) [[unlikely]] {
      return;
    }

    visit(*scope);
    first += scope->length;
  }
}
}  // namespace

Unit* unit_for(Source source) noexcept {
  for (std::size_t i = 0; i < g_unit_count; ++i) {
    if (covers_explicitly(g_units[i], source)) {
      return &g_units[i];
    }
  }

  for (std::size_t i = 0; i < g_unit_count; ++i) {
    if (g_units[i].include_all && g_units[i].segment == source.segment) {
      return &g_units[i];
    }
  }

  return nullptr;
}

void add_scopes(Unit& unit, const acpi_dmar_drhd& drhd, const std::uint8_t* end) noexcept {
  for_each_scope(
      reinterpret_cast<const std::uint8_t*>(&drhd.entries[0]), end,
      [&](const acpi_dmar_dss& scope) {
        Resolved at = resolve(unit.segment, scope);
        if (!at.found) {
          return;
        }

        std::uint16_t rid = at.device.requester_id();
        if (scope.type == ACPI_DSS_IOAPIC) {
          if (!unit.ioapics.push_back(IoApicScope{scope.enumeration_id, rid})) [[unlikely]] {
            utils::logger::warn("VT-d: out of memory recording IOAPIC scope {}\n",
                                scope.enumeration_id);
          }
        } else if (scope.type == ACPI_DSS_PCI_ENDPOINT) {
          if (!unit.scopes.push_back(Range{rid, rid})) [[unlikely]] {
            utils::logger::warn("VT-d: out of memory recording PCI endpoint scope {:#x}\n", rid);
          }
        } else if (scope.type == ACPI_DSS_PCI_BRIDGE) {
          std::uint8_t secondary =
              drivers::pci::read<std::uint8_t>(at.device, regs::BRIDGE_SECONDARY_BUS).value_or(0);
          std::uint8_t subordinate =
              drivers::pci::read<std::uint8_t>(at.device, regs::BRIDGE_SUBORDINATE_BUS).value_or(0);

          if (!unit.scopes.push_back(Range{.first = rid, .last = rid})) [[unlikely]] {
            utils::logger::warn("VT-d: out of memory recording PCI bridge scope {:#x}\n", rid);
          }
          if (secondary != 0 && subordinate >= secondary) {
            if (!unit.scopes.push_back(Range{
                    .first = static_cast<std::uint16_t>(secondary << 8),
                    .last = static_cast<std::uint16_t>((subordinate << 8) | 0xFF),
                })) [[unlikely]] {
              utils::logger::warn("VT-d: out of memory recording PCI bridge bus range {}-{}\n",
                                  secondary, subordinate);
            }
          }
        }
      });
}

void add_reserved(const acpi_dmar_rmrr& rmrr, const std::uint8_t* end) noexcept {
  for_each_scope(reinterpret_cast<const std::uint8_t*>(&rmrr.entries[0]), end,
                 [&](const acpi_dmar_dss& scope) {
                   Resolved at = resolve(rmrr.segment, scope);
                   if (at.found && scope.type == ACPI_DSS_PCI_ENDPOINT && rmrr.limit > rmrr.base) {
                     if (!g_reserved.push_back(ReservedRegion{
                             .source = {rmrr.segment, at.device.requester_id()},
                             .base = rmrr.base,
                             .limit = rmrr.limit,
                         })) [[unlikely]] {
                       utils::logger::warn("VT-d: out of memory recording RMRR region\n");
                     }
                   }
                 });
}
}  // namespace kernel::hw::iommu::vtd::detail
