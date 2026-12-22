module;

#include "hal/iommu/backend_macros.hpp"

module erebus.kernel;

import erebus.base;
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
import :priv_amd_iommu;
import :proc;
import :sched_core;
import :sched_sync;
import :thread;
import :vm;
import :vma;

namespace kernel::hw::iommu::amd::detail {
namespace {
constexpr std::uint8_t SECURE_DEVICE_CAP = 0x0F;

void add_range(Unit& unit, std::uint16_t first, std::uint16_t last) noexcept {
  if (first <= last) {
    if (!unit.ranges.push_back(Range{.first = first, .last = last})) [[unlikely]] {
      utils::logger::warn("AMD-Vi: out of memory recording device range {:#x}-{:#x}\n", first,
                          last);
    }
  }
}
}  // namespace

bool covers(const Unit& unit, Source source) noexcept {
  if (unit.segment != source.segment) {
    return false;
  }

  for (const Range& range : unit.ranges) {
    if (source.requester_id >= range.first && source.requester_id <= range.last) {
      return true;
    }
  }

  return false;
}

Unit* unit_for(Source source) noexcept {
  for (std::size_t i = 0; i < g_unit_count; ++i) {
    if (covers(g_units[i], source)) {
      return &g_units[i];
    }
  }

  return nullptr;
}

bool capability_says_iotlb(const Unit& unit) noexcept {
  constexpr std::uint32_t IOTLB_SUP = 1u << 24;
  auto fn = drivers::pci::Address::from_requester_id(unit.segment, unit.device_id);
  auto cap = drivers::pci::find_capability(fn, SECURE_DEVICE_CAP);
  if (!cap) {
    return false;
  }

  return (drivers::pci::read<std::uint32_t>(fn, *cap).value_or(0) & IOTLB_SUP) != 0;
}

bool capability_says_efr(const Unit& unit) noexcept {
  constexpr std::uint32_t EFR_SUP = 1u << 27;
  auto fn = drivers::pci::Address::from_requester_id(unit.segment, unit.device_id);
  auto cap = drivers::pci::find_capability(fn, SECURE_DEVICE_CAP);
  if (!cap) {
    return false;
  }

  return (drivers::pci::read<std::uint32_t>(fn, *cap).value_or(0) & EFR_SUP) != 0;
}

void read_devices(Unit& unit, const std::uint8_t* at, const std::uint8_t* end) noexcept {
  std::optional<std::uint16_t> range_start;
  while (at < end) {
    std::uint8_t type = at[0];
    std::size_t length = 0;
    if (type < 0x40) {
      length = 4;
    } else if (type < 0x80) {
      length = 8;
    } else if (type == 0xF0) {
      if (end - at < 22) {
        break;
      }
      length = 22u + at[21];
    } else {
      break;
    }

    if (end - at < static_cast<std::ptrdiff_t>(length)) {
      break;
    }

    auto device = static_cast<std::uint16_t>(at[1] | (at[2] << 8));
    switch (type) {
      case 0x01:
        add_range(unit, 0, 0xFFFF);
        break;
      case 0x02:
      case 0x46:
        add_range(unit, device, device);
        break;
      case 0x42: {
        auto alias = static_cast<std::uint16_t>(at[5] | (at[6] << 8));
        add_range(unit, device, device);
        add_range(unit, alias, alias);
        break;
      }
      case 0x03:
      case 0x43:
      case 0x47:
        range_start = device;
        break;
      case 0x04:
        if (range_start) {
          add_range(unit, *range_start, device);
          range_start.reset();
        }
        break;
      case 0x48: {
        auto special = static_cast<std::uint16_t>(at[5] | (at[6] << 8));
        constexpr std::uint8_t IOAPIC = 1;
        if (at[7] == IOAPIC) {
          if (!g_ioapics.push_back(IoApic{at[4], unit.segment, special})) [[unlikely]] {
            utils::logger::warn("AMD-Vi: out of memory recording IOAPIC {}\n", at[4]);
          }
        }

        add_range(unit, special, special);
        break;
      }
      default:
        break;
    }

    at += length;
  }
}

void read_memory_definition(const std::uint8_t* block) noexcept {
  std::uint8_t type = block[0];
  std::uint8_t flags = block[1];
  constexpr std::uint8_t UNITY = 1u << 0;
  if ((flags & UNITY) == 0) {
    return;
  }

  auto device = static_cast<std::uint16_t>(block[4] | (block[5] << 8));
  auto aux = static_cast<std::uint16_t>(block[6] | (block[7] << 8));
  std::uint64_t start = 0;
  std::uint64_t length = 0;
  std::memcpy(&start, block + 16, sizeof(start));
  std::memcpy(&length, block + 24, sizeof(length));
  if (length == 0) {
    return;
  }

  auto limit_opt = klib::maths::checked_add<std::uint64_t>(start, length - 1);
  if (!limit_opt) [[unlikely]] {
    return;
  }

  std::uint64_t limit = *limit_opt;
  if (type == 0x20) {
    // IVMD 0x20 covers all peripherals without a segment field; record one covered device per
    // segment so attach_reserved maps the unity window across all units.
    klib::Vector<std::uint16_t> seen_segments{};
    for (std::size_t u = 0; u < g_unit_count; ++u) {
      std::uint16_t seg = g_units[u].segment;
      bool dup = false;
      for (std::uint16_t seen : seen_segments) {
        if (seen == seg) {
          dup = true;
          break;
        }
      }

      if (dup) {
        continue;
      }

      if (!seen_segments.push_back(seg)) [[unlikely]] {
        utils::logger::warn("AMD-Vi: out of memory tracking IVMD segments\n");
        break;
      }

      for (std::uint32_t id = 0; id <= 0xFFFFu; ++id) {
        Source src{seg, static_cast<std::uint16_t>(id)};
        if (unit_for(src) != nullptr) {
          if (!g_reserved.push_back(ReservedRegion{
                  .source = src,
                  .base = start,
                  .limit = limit,
              })) [[unlikely]] {
            utils::logger::warn("AMD-Vi: out of memory recording IVMD region\n");
          }

          break;
        }
      }
    }

    return;
  }

  std::uint16_t first = device;
  std::uint16_t last = type == 0x22 ? aux : device;
  for (std::uint32_t id = first; id <= last; ++id) {
    Source src{
        .segment = 0,
        .requester_id = static_cast<std::uint16_t>(id),
    };

    if (unit_for(src) != nullptr) {
      if (!g_reserved.push_back(ReservedRegion{.source = src, .base = start, .limit = limit}))
          [[unlikely]] {
        utils::logger::warn("AMD-Vi: out of memory recording IVMD region\n");
        break;
      }
    }
  }
}
}  // namespace kernel::hw::iommu::amd::detail
