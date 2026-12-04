#include <algorithm>

#include "internal.hpp"
#include "memory/heap.hpp"
#include "memory/memory.hpp"
#include "memory/pmm.hpp"
#include "utils/maths.hpp"

namespace kernel::hw::iommu::amd {
namespace detail {
namespace {
[[nodiscard]] constexpr std::uint64_t gcr3_low(std::uint64_t root) noexcept {
  return (root << 46) & regs::DTE_GCR3_LOW;
}

[[nodiscard]] constexpr std::uint64_t gcr3_high(std::uint64_t root) noexcept {
  return (((root >> 15) & 0xFFFF) << 16) | (((root >> 31) & 0x1F'FFFF) << 43);
}

[[nodiscard]] GuestDevice* guest_of(std::uint16_t segment, std::uint16_t device) noexcept {
  for (std::uint32_t i = 0; i < g_guest_count; ++i) {
    if (g_guests[i].segment == segment && g_guests[i].device == device) {
      return &g_guests[i];
    }
  }

  return nullptr;
}

[[nodiscard]] GuestDevice* add_guest(const GuestDevice& guest) noexcept {
  if (g_guest_count == g_guest_capacity) {
    const std::uint32_t capacity = std::max<std::uint32_t>(8, g_guest_capacity * 2);
    auto* grown = static_cast<GuestDevice*>(
        memory::heap::kmalloc(std::size_t{capacity} * sizeof(GuestDevice), alignof(GuestDevice)));
    if (grown == nullptr) [[unlikely]] {
      return nullptr;
    }

    for (std::uint32_t i = 0; i < g_guest_count; ++i) {
      grown[i] = g_guests[i];
    }

    memory::heap::kfree(g_guests);
    g_guests = grown;
    g_guest_capacity = capacity;
  }

  g_guests[g_guest_count] = guest;
  return &g_guests[g_guest_count++];
}

void remove_guest(GuestDevice* guest) noexcept { *guest = g_guests[--g_guest_count]; }

[[nodiscard]] std::uint64_t* gcr3_entry(std::uint64_t* table, std::uint32_t pasid,
                                        bool make) noexcept {
  for (std::uint8_t level = g_gcr3_levels; level > 0; --level) {
    std::uint64_t& entry = table[(pasid >> (9 * level)) & 0x1FF];
    if ((entry & regs::GCR3_VALID) == 0) {
      const std::uint64_t* next = make ? new_table() : nullptr;
      if (next == nullptr) {
        return nullptr;
      }

      entry = phys_of(next).value() | regs::GCR3_VALID;
    }

    table = memory::DirectMap::phys_to_virt(memory::PhysicalAddress{entry & ~std::uint64_t{0xFFF}})
                .as<std::uint64_t>();
  }

  return &table[pasid & 0x1FF];
}

void free_gcr3(const std::uint64_t* table, std::uint8_t level) noexcept {
  if (table == nullptr) {
    return;
  }

  if (level > 0) {
    for (std::size_t i = 0; i < 512; ++i) {
      if ((table[i] & regs::GCR3_VALID) != 0) {
        free_gcr3(memory::DirectMap::phys_to_virt(
                      memory::PhysicalAddress{table[i] & ~std::uint64_t{0xFFF}})
                      .as<std::uint64_t>(),
                  static_cast<std::uint8_t>(level - 1));
      }
    }
  }

  memory::pmm::free_pages(phys_of(table), 0);
}

void refresh_unit_mask(Domain& domain) noexcept {
  std::uint32_t mask = 0;
  for (const Attachment& attachment : domain.attached) {
    if (const Unit* unit = unit_for(attachment.source)) {
      mask |= std::uint32_t{1} << index_of(*unit);
    }
  }
  domain.unit_mask = mask;
}

[[nodiscard]] std::expected<void, Error> attach_guest(Domain& domain, Unit& target_unit,
                                                      Source source,
                                                      const AttachOptions& options) noexcept {
  const std::uint32_t pasid = pasid_of(options);
  bool fresh;
  GuestDevice found;
  {
    const Guard domain_guard{domain.lock};
    const Guard guard{g_table_lock};
    std::uint64_t* dte = entry_of(source.segment, source.requester_id);
    GuestDevice* guest = guest_of(source.segment, source.requester_id);

    if ((guest == nullptr && (dte[1] & 0xFFFF) != 0) ||
        (guest != nullptr && guest->device_iotlb != options.device_iotlb)) {
      return std::unexpected(Error::InvalidState);
    }

    fresh = guest == nullptr;
    if (fresh) {
      found = {
          .segment = source.segment,
          .device = source.requester_id,
          .domain_id = iommu::detail::take_domain_id(1u << 16),
          .gcr3 = new_table(),
          .device_iotlb = options.device_iotlb,
      };
    } else {
      found = *guest;
    }

    std::uint64_t* entry = found.gcr3 != nullptr ? gcr3_entry(found.gcr3, pasid, true) : nullptr;
    Error error = found.domain_id == 0 || entry == nullptr ? Error::OutOfMemory
                  : (*entry & regs::GCR3_VALID) != 0       ? Error::InvalidState
                                                           : Error::Success;
    if (error == Error::Success && fresh) {
      guest = add_guest(found);
      error = guest != nullptr ? Error::Success : Error::OutOfMemory;
    }

    if (error == Error::Success &&
        !domain.attached.push_back(Attachment{
            .source = source, .options = options, .tag = found.domain_id})) [[unlikely]] {
      error = Error::OutOfMemory;
      if (fresh) {
        remove_guest(guest);
      }
    }

    if (error != Error::Success) {
      if (fresh) {
        free_gcr3(found.gcr3, g_gcr3_levels);

        if (found.domain_id != 0) {
          iommu::detail::give_domain_id(found.domain_id);
        }
      }

      return std::unexpected(error);
    }

    __atomic_store_n(&entry[0], domain.table->root().value() | regs::GCR3_VALID, __ATOMIC_RELEASE);
    if (options.pasid == NO_PASID) {
      guest->untagged = true;
    } else {
      ++guest->tagged;
    }

    domain.unit_mask |= std::uint32_t{1} << index_of(target_unit);

    if (fresh) {
      const std::uint64_t root = phys_of(found.gcr3).value();
      __atomic_store_n(&dte[2], dte[2] & ~regs::DTE_GUEST_LEVELS, __ATOMIC_RELEASE);
      const std::uint64_t dte1 =
          (dte[1] & ~(std::uint64_t{0xFFFF} | regs::DTE_IOTLB | regs::DTE_GCR3_HIGH)) |
          found.domain_id | (options.device_iotlb ? regs::DTE_IOTLB : 0) | gcr3_high(root);
      const std::uint64_t dte0 = regs::DTE_VALID | regs::DTE_TRANSLATE | regs::DTE_READ |
                                 regs::DTE_WRITE | regs::DTE_GUEST | regs::DTE_GUEST_UNTAGGED |
                                 (std::uint64_t{g_gcr3_levels} << regs::DTE_GLX_SHIFT) |
                                 gcr3_low(root);

      store_both(dte, dte0, dte1);
    }
  }

  if (fresh) {
    invalidate_everywhere(source.segment, source.requester_id, false);
  }

  if (target_unit.enabled) {
    const Guard guard{target_unit.lock};
    invalidate_pasid(target_unit, found.domain_id, pasid);
    (void)wait(target_unit);
  }
  return {};
}

void detach_guest(Source source, const AttachOptions& options) noexcept {
  const std::uint32_t pasid = pasid_of(options);
  GuestDevice gone{};
  bool empty;
  std::uint16_t domain_id;
  {
    const Guard guard{g_table_lock};
    GuestDevice* guest = guest_of(source.segment, source.requester_id);
    if (guest == nullptr) [[unlikely]] {
      return;
    }

    if (std::uint64_t* entry = gcr3_entry(guest->gcr3, pasid, false); entry != nullptr) {
      __atomic_store_n(&entry[0], 0, __ATOMIC_RELEASE);
    }

    if (options.pasid == NO_PASID) {
      guest->untagged = false;
    } else {
      --guest->tagged;
    }

    domain_id = guest->domain_id;
    empty = !guest->untagged && guest->tagged == 0;
    if (empty) {
      gone = *guest;
      remove_guest(guest);
      std::uint64_t* dte = entry_of(source.segment, source.requester_id);
      const std::uint64_t dte1 =
          dte[1] & ~(std::uint64_t{0xFFFF} | regs::DTE_IOTLB | regs::DTE_GCR3_HIGH);
      store_both(dte, denied_entry(), dte1);
      __atomic_store_n(&dte[2], dte[2] & ~regs::DTE_GUEST_LEVELS, __ATOMIC_RELEASE);
    }
  }

  if (Unit* unit = unit_for(source); unit != nullptr && unit->enabled) {
    const Guard guard{unit->lock};
    if (empty) {
      invalidate_device(*unit, source.requester_id);
    }

    invalidate_pasid(*unit, domain_id, pasid);
    if (options.device_iotlb) {
      (void)wait(*unit);
      invalidate_device_iotlb(*unit, source, options);
    }

    (void)wait(*unit);
  }

  if (empty) {
    free_gcr3(gone.gcr3, g_gcr3_levels);
    iommu::detail::give_domain_id(gone.domain_id);
  }
}
}  // namespace
}  // namespace detail

bool is_covered(const Source source) noexcept { return detail::unit_for(source) != nullptr; }

std::expected<void, Error> attach(Domain& domain, Source source,
                                  const AttachOptions& options) noexcept {
  detail::Unit* unit = detail::unit_for(source);
  if (unit == nullptr) {
    return std::unexpected(Error::NotFound);
  }

  if (domain.first_stage) {
    return detail::attach_guest(domain, *unit, source, options);
  }

  if (options.pasid != NO_PASID || (options.nested && options.gcr3_levels > detail::g_max_glx)) {
    return std::unexpected(Error::InvalidArgument);
  }

  if (options.nested && options.device_iotlb) {
    return std::unexpected(Error::NotImplemented);
  }

  const std::uint16_t tag = options.nested ? iommu::detail::take_domain_id(1u << 16) : domain.id;
  if (tag == 0) [[unlikely]] {
    return std::unexpected(Error::OutOfMemory);
  }

  {
    const detail::Guard domain_guard{domain.lock};
    const detail::Guard guard{detail::g_table_lock};
    std::uint64_t* dte = detail::entry_of(source.segment, source.requester_id);
    const Error error =
        (dte[1] & 0xFFFF) != 0 ? Error::InvalidState
        : !domain.attached.push_back(Attachment{.source = source, .options = options, .tag = tag})
            ? Error::OutOfMemory
            : Error::Success;
    if (error != Error::Success) {
      if (options.nested) {
        iommu::detail::give_domain_id(tag);
      }

      return std::unexpected(error);
    }

    const std::uint64_t gcr3 = options.nested ? options.first_stage_root : 0;
    const std::uint64_t guest =
        options.nested
            ? regs::DTE_GUEST | (options.untagged_first_stage ? regs::DTE_GUEST_UNTAGGED : 0) |
                  (std::uint64_t{options.gcr3_levels} << regs::DTE_GLX_SHIFT) |
                  detail::gcr3_low(gcr3)
            : 0;
    __atomic_store_n(&dte[2], dte[2] & ~regs::DTE_GUEST_LEVELS, __ATOMIC_RELEASE);
    const std::uint64_t dte1 =
        (dte[1] & ~(std::uint64_t{0xFFFF} | regs::DTE_IOTLB | regs::DTE_GCR3_HIGH)) | tag |
        (options.device_iotlb ? regs::DTE_IOTLB : 0) |
        (options.nested ? detail::gcr3_high(gcr3) : 0);

    std::uint64_t dte0;
    if (domain.passthrough) {
      dte0 = regs::DTE_VALID | regs::DTE_TRANSLATE | regs::DTE_READ | regs::DTE_WRITE;
    } else {
      dte0 = regs::DTE_VALID | regs::DTE_TRANSLATE |
             (std::uint64_t{regs::LEVELS} << regs::DTE_MODE_SHIFT) | domain.table->root().value() |
             regs::DTE_READ | regs::DTE_WRITE | guest;
    }

    detail::store_both(dte, dte0, dte1);
    domain.unit_mask |= std::uint32_t{1} << detail::index_of(*unit);
  }

  detail::invalidate_everywhere(source.segment, source.requester_id, false);
  return {};
}

std::expected<void, Error> detach(Domain& domain, Source source, std::uint32_t pasid) noexcept {
  Attachment gone;
  {
    const detail::Guard domain_guard{domain.lock};
    std::size_t at = 0;
    while (at < domain.attached.size() &&
           (domain.attached[at].source != source || domain.attached[at].options.pasid != pasid)) {
      ++at;
    }

    if (at == domain.attached.size()) {
      return std::unexpected(Error::NotFound);
    }

    gone = domain.attached[at];
    domain.attached[at] = domain.attached[domain.attached.size() - 1];
    domain.attached.pop_back();
    detail::refresh_unit_mask(domain);

    if (!domain.first_stage) {
      const detail::Guard guard{detail::g_table_lock};
      std::uint64_t* dte = detail::entry_of(source.segment, source.requester_id);
      const std::uint64_t dte1 =
          dte[1] & ~(std::uint64_t{0xFFFF} | regs::DTE_IOTLB | regs::DTE_GCR3_HIGH);
      detail::store_both(dte, detail::denied_entry(), dte1);
      __atomic_store_n(&dte[2], dte[2] & ~regs::DTE_GUEST_LEVELS, __ATOMIC_RELEASE);
    }
  }

  if (domain.first_stage) {
    detail::detach_guest(source, gone.options);
    return {};
  }

  detail::invalidate_everywhere(source.segment, source.requester_id, false);
  flush_domain(domain);

  if (detail::Unit* unit = detail::unit_for(source); unit != nullptr && unit->enabled) {
    const detail::Guard guard{unit->lock};
    if (gone.options.nested) {
      detail::invalidate_all_or_domain(*unit, &domain);
      detail::invalidate_domain(*unit, gone.tag);
    }

    if (gone.options.device_iotlb) {
      (void)detail::wait(*unit);
      detail::invalidate_device_iotlb(
          *unit, source, AttachOptions{.ats_queue_depth = gone.options.ats_queue_depth});
    }

    (void)detail::wait(*unit);
  }

  if (gone.options.nested) {
    iommu::detail::give_domain_id(gone.tag);
  }

  return {};
}

void flush_domain(Domain& domain) noexcept {
  const detail::Guard domain_guard{domain.lock};
  for (std::size_t i = 0; i < detail::g_unit_count; ++i) {
    if (domain.unit_mask != 0 && (domain.unit_mask & (std::uint32_t{1} << i)) == 0) {
      continue;
    }

    detail::Unit& unit = detail::g_units[i];
    if (!unit.enabled) {
      continue;
    }

    const detail::Guard guard{unit.lock};
    if (!domain.first_stage) {
      detail::invalidate_domain(unit, domain.id);
    }

    bool devices = false;
    bool everything = false;
    for (const Attachment& attachment : domain.attached) {
      if (!detail::covers(unit, attachment.source)) {
        continue;
      }

      if (domain.first_stage) {
        detail::invalidate_pasid(unit, attachment.tag, detail::pasid_of(attachment.options));
      }

      everything = everything || attachment.options.nested;
      devices = devices || attachment.options.device_iotlb;
    }

    if (everything) {
      detail::invalidate_all_or_domain(unit, &domain);
    }

    if (devices) {
      (void)detail::wait(unit);
      for (const Attachment& attachment : domain.attached) {
        if (attachment.options.device_iotlb && detail::covers(unit, attachment.source)) {
          detail::invalidate_device_iotlb(unit, attachment.source, attachment.options);
        }
      }
    }

    (void)detail::wait(unit);
  }
}

void flush_range(Domain& domain, std::uint64_t iova, std::size_t bytes) noexcept {
  const std::uint64_t base = utils::maths::align_down(iova, memory::PAGE_SIZE);
  const auto span = utils::maths::checked_add<std::uint64_t>(bytes, iova - base);
  if (!span) {
    flush_domain(domain);
    return;
  }

  const std::uint64_t pages = utils::maths::div_round_up(*span, memory::PAGE_SIZE);
  if (pages > iommu::detail::FLUSH_RANGE_MAX_PAGES) {
    flush_domain(domain);
    return;
  }

  const detail::Guard domain_guard{domain.lock};
  for (std::size_t i = 0; i < detail::g_unit_count; ++i) {
    if (domain.unit_mask != 0 && (domain.unit_mask & (std::uint32_t{1} << i)) == 0) {
      continue;
    }

    detail::Unit& unit = detail::g_units[i];
    if (!unit.enabled) {
      continue;
    }

    const detail::Guard guard{unit.lock};

    bool devices = false;
    bool everything = false;
    for (const Attachment& attachment : domain.attached) {
      if (!detail::covers(unit, attachment.source)) {
        continue;
      }

      everything = everything || attachment.options.nested;
      devices = devices || attachment.options.device_iotlb;
    }

    if (everything) {
      detail::invalidate_all_or_domain(unit, &domain);
    } else if (!domain.first_stage) {
      for (std::uint64_t p = 0; p < pages; ++p) {
        detail::invalidate_page(unit, domain.id, base + (p << memory::PAGE_SHIFT_4KB), 0, false);
      }
    } else {
      for (const Attachment& attachment : domain.attached) {
        if (!detail::covers(unit, attachment.source)) {
          continue;
        }

        const std::uint32_t pasid = detail::pasid_of(attachment.options);
        for (std::uint64_t p = 0; p < pages; ++p) {
          detail::invalidate_page(unit, attachment.tag, base + (p << memory::PAGE_SHIFT_4KB), pasid,
                                  true);
        }
      }
    }

    if (devices) {
      (void)detail::wait(unit);
      for (const Attachment& attachment : domain.attached) {
        if (attachment.options.device_iotlb && detail::covers(unit, attachment.source)) {
          detail::invalidate_device_iotlb(unit, attachment.source, attachment.options);
        }
      }
    }

    (void)detail::wait(unit);
  }
}

void after_map(Domain&) noexcept {}
}  // namespace kernel::hw::iommu::amd
