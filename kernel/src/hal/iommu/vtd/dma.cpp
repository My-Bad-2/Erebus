module;

#include "hal/iommu/backend_macros.hpp"

module erebus.kernel;

import erebus.base;
import :base;
import std;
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

namespace kernel::hw::iommu::vtd {
namespace detail {
namespace {
[[nodiscard]] std::uint64_t* table_at(std::uint64_t entry) noexcept {
  return memory::DirectMap::phys_to_virt(memory::PhysicalAddress{entry & regs::TABLE_ADDRESS})
      .as<std::uint64_t>();
}

[[nodiscard]] std::uint64_t* context_entry(Unit& unit, std::uint16_t source, bool make) noexcept {
  std::size_t bus = source >> 8;
  std::size_t devfn = source & 0xFF;
  std::size_t half = g_scalable ? devfn >> 7 : 0;
  std::uint64_t*& table = unit.contexts[bus * 2 + half];
  if (table == nullptr) {
    table = make ? new_table() : nullptr;
    if (table == nullptr) {
      return nullptr;
    }

    flush(unit, table, memory::PAGE_SIZE);
    unit.root[bus * 2 + half] = phys_of(table).value() | regs::PRESENT;
    flush(unit, &unit.root[bus * 2], 16);
  }

  return g_scalable ? &table[(devfn & 0x7F) * 4] : &table[devfn * 2];
}

[[nodiscard]] std::uint64_t* pasid_entry(const Unit& unit, std::uint64_t* directory,
                                         std::uint32_t pasid, bool make) noexcept {
  std::uint64_t& slot = directory[pasid / regs::PASIDS_PER_TABLE];
  if ((slot & regs::PRESENT) == 0) {
    const std::uint64_t* table = make ? new_table() : nullptr;
    if (table == nullptr) {
      return nullptr;
    }

    flush(unit, table, memory::PAGE_SIZE);
    slot = phys_of(table).value() | regs::PRESENT;
    flush(unit, &slot, sizeof(slot));
  }

  return &table_at(slot)[std::size_t{pasid % regs::PASIDS_PER_TABLE} * 8];
}

void free_directory(const std::uint64_t* directory) noexcept {
  for (std::size_t i = 0; i < g_pasid_dir_entries; ++i) {
    if ((directory[i] & regs::PRESENT) != 0) {
      memory::pmm::free_pages(memory::PhysicalAddress{directory[i] & regs::TABLE_ADDRESS}, 0);
    }
  }

  memory::pmm::free_pages(phys_of(directory), g_pasid_dir_order);
}

[[nodiscard]] Function* function_of(const Unit& unit, std::uint16_t source) noexcept {
  for (std::uint32_t i = 0; i < unit.function_count; ++i) {
    if (unit.functions[i].source == source) {
      return &unit.functions[i];
    }
  }

  return nullptr;
}

[[nodiscard]] Function* add_function(Unit& unit, std::uint16_t source) noexcept {
  if (unit.function_count == unit.function_capacity) {
    std::uint32_t capacity = std::max<std::uint32_t>(8, unit.function_capacity * 2);
    auto* grown = static_cast<Function*>(
        memory::heap::kmalloc(std::size_t{capacity} * sizeof(Function), alignof(Function)));
    if (grown == nullptr) [[unlikely]] {
      return nullptr;
    }

    for (std::uint32_t i = 0; i < unit.function_count; ++i) {
      grown[i] = unit.functions[i];
    }

    memory::heap::kfree(unit.functions);
    unit.functions = grown;
    unit.function_capacity = capacity;
  }

  unit.functions[unit.function_count] = Function{.source = source};
  return &unit.functions[unit.function_count++];
}

void remove_function(Unit& unit, Function* function) noexcept {
  *function = unit.functions[--unit.function_count];
}

void invalidate_domain_iotlb(Unit& unit, const Domain& domain) noexcept {
  invalidate_iotlb_domain(unit, domain.id);
  if (!g_scalable) {
    return;
  }

  for (const Attachment& attachment : domain.attached) {
    Stage st = stage_of(domain, attachment.options);
    if ((st == Stage::First || st == Stage::Nested) && unit_for(attachment.source) == &unit) {
      invalidate_pasid_iotlb(unit, domain.id, pasid_of(attachment.options));
    }
  }
}

void refresh_unit_mask(Domain& domain) noexcept {
  domain.unit_mask.clear();
  for (const Attachment& attachment : domain.attached) {
    if (const Unit* unit = unit_for(attachment.source)) {
      domain.unit_mask.set(index_of(*unit));
    }
  }
}
}  // namespace

std::expected<void, Error> attach_legacy_impl(Unit& unit, Domain& domain, Source source,
                                              const AttachOptions& options) noexcept {
  if (domain.passthrough && !unit.caps.passthrough()) [[unlikely]] {
    return std::unexpected(Error::NotImplemented);
  }

  std::uint64_t* entry = context_entry(unit, source.requester_id, true);
  if (entry == nullptr) [[unlikely]] {
    return std::unexpected(Error::OutOfMemory);
  }

  if ((entry[0] & regs::PRESENT) != 0) {
    return std::unexpected(Error::InvalidState);
  }

  if (!domain.attached.push_back(Attachment{.source = source, .options = options})) [[unlikely]] {
    return std::unexpected(Error::OutOfMemory);
  }

  std::uint64_t width = g_levels - 2;
  std::uint64_t translation_type = domain.passthrough     ? (std::uint64_t{2} << 2)
                                   : options.device_iotlb ? (std::uint64_t{1} << 2)
                                                          : 0;
  std::uint64_t slptptr = domain.passthrough ? 0 : domain.table->root().value();
  entry[1] = width | (std::uint64_t{domain.id} << 8);
  __atomic_store_n(&entry[0], slptptr | translation_type | regs::PRESENT, __ATOMIC_RELEASE);
  flush(unit, entry, 16);
  flush_write_buffer(unit);

  domain.unit_mask.set(index_of(unit));

  invalidate_context_device(unit, domain.id, source.requester_id);
  invalidate_iotlb_domain(unit, domain.id);
  (void)wait(unit);
  return {};
}

void detach_legacy_impl(Unit& unit, const Domain& domain, Source source,
                        const AttachOptions& options) noexcept {
  std::uint64_t* entry = context_entry(unit, source.requester_id, false);
  if (entry != nullptr) {
    __atomic_store_n(&entry[0], 0, __ATOMIC_RELEASE);
    entry[1] = 0;
    flush(unit, entry, 16);
    flush_write_buffer(unit);
  }

  invalidate_context_device(unit, domain.id, source.requester_id);
  invalidate_iotlb_domain(unit, domain.id);
  if (options.device_iotlb) {
    invalidate_device_tlb(unit, source, options);
  }

  (void)wait(unit);
}

std::expected<void, Error> attach_scalable_impl(Unit& unit, Domain& domain, Source source,
                                                const AttachOptions& options) noexcept {
  Stage stage = stage_of(domain, options);
  if (stage == Stage::PassThrough && !unit.caps.passthrough()) [[unlikely]] {
    return std::unexpected(Error::NotImplemented);
  }

  std::uint64_t* context = context_entry(unit, source.requester_id, true);
  if (context == nullptr) [[unlikely]] {
    return std::unexpected(Error::OutOfMemory);
  }

  bool untagged = options.pasid == NO_PASID;
  Function* function = function_of(unit, source.requester_id);
  if (function != nullptr &&
      ((context[0] & regs::CONTEXT_DEVICE_TLB) != 0) != options.device_iotlb) {
    return std::unexpected(Error::InvalidState);
  }

  if (options.nested && (options.gcr3_levels != 0 || options.untagged_first_stage)) {
    return std::unexpected(Error::InvalidArgument);
  }

  bool fresh = function == nullptr;
  std::uint64_t* directory = fresh ? new_table(g_pasid_dir_order) : table_at(context[0]);
  if (directory == nullptr) [[unlikely]] {
    return std::unexpected(Error::OutOfMemory);
  }

  if (fresh) {
    flush(unit, directory, memory::PAGE_SIZE << g_pasid_dir_order);
  }

  std::uint32_t pasid = pasid_of(options);
  std::uint64_t* entry = pasid_entry(unit, directory, pasid, true);
  Error error = entry == nullptr                  ? Error::OutOfMemory
                : (entry[0] & regs::PRESENT) != 0 ? Error::InvalidState
                                                  : Error::Success;
  if (error == Error::Success && fresh) {
    function = add_function(unit, source.requester_id);
    error = function != nullptr ? Error::Success : Error::OutOfMemory;
  }

  if (error == Error::Success &&
      !domain.attached.push_back(Attachment{.source = source, .options = options})) [[unlikely]] {
    error = Error::OutOfMemory;
    if (fresh) {
      remove_function(unit, function);
    }
  }

  if (error != Error::Success) {
    if (fresh) {
      free_directory(directory);
    }

    return std::unexpected(error);
  }

  std::uint64_t root = domain.passthrough ? 0 : domain.table->root().value();
  entry[1] = domain.id | (unit.coherent_walks ? regs::PASID_WALKS_SNOOP : 0);
  entry[2] = stage == Stage::First ? root : stage == Stage::Nested ? options.first_stage_root : 0;
  std::uint64_t width = domain.passthrough ? 0 : (g_levels - 2);
  __atomic_store_n(&entry[0],
                   ((stage == Stage::First || domain.passthrough) ? 0 : root) |
                       (std::uint64_t{std::to_underlying(stage)} << 6) | (width << 2) |
                       regs::PRESENT,
                   __ATOMIC_RELEASE);
  flush(unit, entry, 64);

  if (fresh) {
    context[1] = 0;  // RID_PASID
    __atomic_store_n(&context[0],
                     phys_of(directory).value() | (std::uint64_t{g_pasid_dir_pdts} << 9) |
                         (g_pasid_limit != 0 ? regs::CONTEXT_PASIDS : 0) |
                         (options.device_iotlb ? regs::CONTEXT_DEVICE_TLB : 0) | regs::PRESENT,
                     __ATOMIC_RELEASE);
    flush(unit, context, 32);
  }

  if (untagged) {
    function->untagged = true;
  } else {
    ++function->tagged;
  }

  domain.unit_mask.set(index_of(unit));

  flush_write_buffer(unit);
  if (fresh) {
    invalidate_context_device(unit, 0, source.requester_id);
  }

  invalidate_pasid_entry(unit, domain.id, pasid);
  if (stage == Stage::First || stage == Stage::Nested) {
    invalidate_pasid_iotlb(unit, domain.id, pasid);
  }
  if (stage != Stage::First) {
    invalidate_iotlb_domain(unit, domain.id);
  }

  (void)wait(unit);
  return {};
}

void detach_scalable_impl(Unit& unit, const Domain& domain, Source source,
                          const AttachOptions& options) noexcept {
  std::uint64_t* context = context_entry(unit, source.requester_id, false);
  Function* function = function_of(unit, source.requester_id);
  if (context == nullptr || function == nullptr || (context[0] & regs::PRESENT) == 0) [[unlikely]] {
    return;
  }

  std::uint32_t pasid = pasid_of(options);
  std::uint64_t* directory = table_at(context[0]);

  std::uint64_t* entry = pasid_entry(unit, directory, pasid, false);
  if (entry != nullptr) {
    __atomic_store_n(&entry[0], 0, __ATOMIC_RELEASE);
    flush(unit, entry, 64);
    flush_write_buffer(unit);
    invalidate_pasid_entry(unit, domain.id, pasid);

    Stage stage = stage_of(domain, options);
    if (stage == Stage::First || stage == Stage::Nested) {
      invalidate_pasid_iotlb(unit, domain.id, pasid);
    }

    if (stage != Stage::First) {
      invalidate_iotlb_domain(unit, domain.id);
    }

    if (options.device_iotlb) {
      invalidate_device_tlb(unit, source, options);
    }

    (void)wait(unit);
    std::memset(entry, 0, 64);
    flush(unit, entry, 64);
  }

  if (options.pasid == NO_PASID) {
    function->untagged = false;
  } else {
    --function->tagged;
  }

  if (function->untagged || function->tagged != 0) {
    return;
  }

  __atomic_store_n(&context[0], 0, __ATOMIC_RELEASE);
  flush(unit, context, 32);
  flush_write_buffer(unit);
  invalidate_context_device(unit, 0, source.requester_id);
  (void)wait(unit);
  context[1] = 0;
  flush(unit, context, 32);
  free_directory(directory);
  remove_function(unit, function);
}
}  // namespace detail

bool is_covered(Source source) noexcept { return detail::unit_for(source) != nullptr; }

std::expected<void, Error> attach(Domain& domain, Source source,
                                  const AttachOptions& options) noexcept {
  detail::Unit* unit = detail::unit_for(source);
  if (unit == nullptr) {
    return std::unexpected(Error::NotFound);
  }

  detail::Guard domain_guard{domain.lock};
  detail::Guard guard{unit->lock};
  return detail::attach_unit(*unit, domain, source, options);
}

std::expected<void, Error> detach(Domain& domain, Source source, std::uint32_t pasid) noexcept {
  detail::Unit* unit = detail::unit_for(source);
  if (unit == nullptr) {
    return std::unexpected(Error::NotFound);
  }

  detail::Guard domain_guard{domain.lock};
  std::size_t at = 0;
  while (at < domain.attached.size() &&
         (domain.attached[at].source != source || domain.attached[at].options.pasid != pasid)) {
    ++at;
  }

  if (at == domain.attached.size()) {
    return std::unexpected(Error::NotFound);
  }

  AttachOptions options = domain.attached[at].options;
  domain.attached[at] = domain.attached[domain.attached.size() - 1];
  domain.attached.pop_back();
  detail::refresh_unit_mask(domain);

  detail::Guard guard{unit->lock};
  detail::detach_unit(*unit, domain, source, options);
  return {};
}

void flush_domain(Domain& domain) noexcept {
  detail::Guard domain_guard{domain.lock};
  bool check_mask = domain.unit_mask.any();
  for (std::size_t i = 0; i < detail::g_unit_count; ++i) {
    if (check_mask && !domain.unit_mask.test(static_cast<std::uint32_t>(i))) {
      continue;
    }

    detail::Unit& unit = detail::g_units[i];
    detail::Guard guard{unit.lock};
    detail::flush_write_buffer(unit);
    detail::invalidate_domain_iotlb(unit, domain);
    for (const Attachment& attachment : domain.attached) {
      if (attachment.options.device_iotlb && detail::unit_for(attachment.source) == &unit) {
        detail::invalidate_device_tlb(unit, attachment.source, attachment.options);
      }
    }

    (void)detail::wait(unit);
  }
}

void flush_range(Domain& domain, std::uint64_t iova, std::size_t bytes) noexcept {
  std::uint64_t base = klib::maths::align_down(iova, memory::PAGE_SIZE);
  auto span = klib::maths::checked_add<std::uint64_t>(bytes, iova - base);
  if (!span) {
    flush_domain(domain);
    return;
  }

  std::uint64_t pages = klib::maths::div_round_up(*span, memory::PAGE_SIZE);
  if (pages > iommu::detail::FLUSH_RANGE_MAX_PAGES) {
    flush_domain(domain);
    return;
  }

  detail::Guard domain_guard{domain.lock};
  bool check_mask = domain.unit_mask.any();
  for (std::size_t i = 0; i < detail::g_unit_count; ++i) {
    if (check_mask && !domain.unit_mask.test(static_cast<std::uint32_t>(i))) {
      continue;
    }

    detail::Unit& unit = detail::g_units[i];
    detail::Guard guard{unit.lock};
    detail::flush_write_buffer(unit);

    auto for_each_am = [&](auto&& emit) {
      std::uint32_t max_am = unit.caps.mamv();
      std::uint64_t cur = base;
      std::uint64_t rem = pages;
      while (rem != 0) {
        std::uint32_t page_align =
            static_cast<std::uint32_t>(std::countr_zero(cur >> memory::PAGE_SHIFT_4KB));
        std::uint32_t size_bits = static_cast<std::uint32_t>(std::bit_width(rem) - 1);
        auto am = static_cast<std::uint8_t>(std::min({max_am, page_align, size_bits}));
        emit(cur, am);
        std::uint64_t step = std::uint64_t{1} << am;
        cur += step << memory::PAGE_SHIFT_4KB;
        rem -= step;
      }
    };

    if (!domain.first_stage) {
      for_each_am([&](std::uint64_t cur, std::uint8_t am) {
        detail::invalidate_iotlb_page(unit, domain.id, cur, am);
      });
    }

    if (detail::g_scalable) {
      for (const Attachment& attachment : domain.attached) {
        Stage st = detail::stage_of(domain, attachment.options);
        if ((st == Stage::First || st == Stage::Nested) &&
            detail::unit_for(attachment.source) == &unit) {
          std::uint32_t pasid = detail::pasid_of(attachment.options);
          for_each_am([&](std::uint64_t cur, std::uint8_t am) {
            detail::invalidate_pasid_iotlb_page(unit, domain.id, pasid, cur, am);
          });
        }
        if (attachment.options.device_iotlb && detail::unit_for(attachment.source) == &unit) {
          detail::invalidate_device_tlb_range(unit, attachment.source, attachment.options, base,
                                              static_cast<std::uint8_t>(std::bit_width(pages - 1)));
        }
      }
    } else {
      for (const Attachment& attachment : domain.attached) {
        if (attachment.options.device_iotlb && detail::unit_for(attachment.source) == &unit) {
          detail::invalidate_device_tlb_range(unit, attachment.source, attachment.options, base,
                                              static_cast<std::uint8_t>(std::bit_width(pages - 1)));
        }
      }
    }

    (void)detail::wait(unit);
  }
}

void after_map(Domain& domain) noexcept {
  detail::Guard domain_guard{domain.lock};
  bool check_mask = domain.unit_mask.any();
  for (std::size_t i = 0; i < detail::g_unit_count; ++i) {
    if (check_mask && !domain.unit_mask.test(static_cast<std::uint32_t>(i))) {
      continue;
    }

    detail::Unit& unit = detail::g_units[i];
    if (!unit.caps.rwbf() && !unit.caps.caching_mode()) {
      continue;
    }

    detail::Guard guard{unit.lock};
    detail::flush_write_buffer(unit);
    if (unit.caps.caching_mode()) {
      detail::invalidate_domain_iotlb(unit, domain);
      (void)detail::wait(unit);
    }
  }
}
}  // namespace kernel::hw::iommu::vtd
