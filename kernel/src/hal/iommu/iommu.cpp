#include "hal/iommu/iommu.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <limits>
#include <new>

#include "hal/interrupts/interrupt_manager.hpp"
#include "hal/smp/percpu.hpp"
#include "internal.hpp"
#include "patch/static_call.hpp"
#include "utils/logger.hpp"
#include "utils/maths.hpp"

namespace kernel::hw::iommu {
using memory::PhysicalAddress;

namespace {
Status g_status{};

// Domain IDs in use, a bit each. 0 is never handed out.
constexpr std::size_t MAX_DOMAIN_IDS = (1 << 12);
std::uint64_t g_domain_ids[MAX_DOMAIN_IDS / 64]{1};
utils::QSpinlock g_domain_id_lock{};

std::atomic<std::uint64_t> g_faults{0};
std::atomic<std::uint64_t> g_fault_interrupts{0};
Fault g_last_fault{};
utils::QSpinlock g_fault_lock{};
std::atomic<FaultCallback> g_fault_callback{nullptr};

constexpr std::uint64_t LOGGED_FAULTS = 16;

void noop_poll() noexcept {}
void noop_flush_domain(Domain&) noexcept {}
void noop_flush_range(Domain&, std::uint64_t, std::size_t) noexcept {}
void noop_release(Remapped) noexcept {}
bool false_is_covered(Source) noexcept { return false; }

std::expected<void, Error> unsupported_attach(Domain&, Source, const AttachOptions&) noexcept {
  return std::unexpected(Error::NotImplemented);
}

std::expected<void, Error> unsupported_detach(Domain&, Source, std::uint32_t) noexcept {
  return std::unexpected(Error::NotImplemented);
}

std::expected<IoApicRoute, Error> unsupported_remap_ioapic(std::uint8_t,
                                                           const Interrupt&) noexcept {
  return std::unexpected(Error::NotImplemented);
}

std::expected<MsiRoute, Error> unsupported_remap_msi(Source, const Interrupt&,
                                                     std::uint32_t) noexcept {
  return std::unexpected(Error::NotImplemented);
}

std::expected<void, Error> unsupported_retarget(Remapped, const Interrupt&) noexcept {
  return std::unexpected(Error::NotImplemented);
}
}  // namespace

using VoidResult = std::expected<void, Error>;
using IoApicRouteResult = std::expected<IoApicRoute, Error>;
using MsiRouteResult = std::expected<MsiRoute, Error>;

DECLARE_STATIC_CALL(void, poll_backend_sc);
DECLARE_STATIC_CALL(void, flush_domain_sc, Domain&);
DECLARE_STATIC_CALL(void, flush_range_sc, Domain&, std::uint64_t, std::size_t);
DECLARE_STATIC_CALL(void, after_map_sc, Domain&);
DECLARE_STATIC_CALL(VoidResult, attach_sc, Domain&, Source, const AttachOptions&);
DECLARE_STATIC_CALL(VoidResult, detach_sc, Domain&, Source, std::uint32_t);
DECLARE_STATIC_CALL(IoApicRouteResult, remap_ioapic_sc, std::uint8_t, const Interrupt&);
DECLARE_STATIC_CALL(MsiRouteResult, remap_msi_sc, Source, const Interrupt&, std::uint32_t);
DECLARE_STATIC_CALL(VoidResult, retarget_sc, Remapped, const Interrupt&);
DECLARE_STATIC_CALL(void, release_sc, Remapped);
DECLARE_STATIC_CALL(bool, is_covered_sc, Source);

DEFINE_STATIC_CALL(poll_backend_sc, noop_poll);
DEFINE_STATIC_CALL(flush_domain_sc, noop_flush_domain);
DEFINE_STATIC_CALL(flush_range_sc, noop_flush_range);
DEFINE_STATIC_CALL_NOP(after_map_sc);
DEFINE_STATIC_CALL(attach_sc, unsupported_attach);
DEFINE_STATIC_CALL(detach_sc, unsupported_detach);
DEFINE_STATIC_CALL(remap_ioapic_sc, unsupported_remap_ioapic);
DEFINE_STATIC_CALL(remap_msi_sc, unsupported_remap_msi);
DEFINE_STATIC_CALL(retarget_sc, unsupported_retarget);
DEFINE_STATIC_CALL(release_sc, noop_release);
DEFINE_STATIC_CALL(is_covered_sc, false_is_covered);

namespace {
interrupts::InterruptStatus on_fault_interrupt(const interrupts::Event&, void*) noexcept {
  g_fault_interrupts.fetch_add(1, std::memory_order_release);
  poll_backend_sc();
  return interrupts::InterruptStatus::Handled;
}

interrupts::InterruptRegistration g_fault_registration{&on_fault_interrupt, nullptr};

void patch_backend_calls(const Kind kind) noexcept {
  if (kind == Kind::IntelVtd) {
    const std::array ops{
        patch::make_patch_op(&poll_backend_sc, &vtd::poll_faults),
        patch::make_patch_op(&flush_domain_sc, &vtd::flush_domain),
        patch::make_patch_op(&flush_range_sc, &vtd::flush_range),
        vtd::needs_after_map() ? patch::make_patch_op(&after_map_sc, &vtd::after_map)
                               : patch::make_nop_op(&after_map_sc),
        patch::make_patch_op(&attach_sc, &vtd::attach),
        patch::make_patch_op(&detach_sc, &vtd::detach),
        patch::make_patch_op(&remap_ioapic_sc, &vtd::remap_ioapic),
        patch::make_patch_op(&remap_msi_sc, &vtd::remap_msi),
        patch::make_patch_op(&retarget_sc, &vtd::retarget),
        patch::make_patch_op(&release_sc, &vtd::release),
        patch::make_patch_op(&is_covered_sc, &vtd::is_covered),
    };

    (void)patch::StaticCallPatcher::patch(ops);
  } else if (kind == Kind::AmdVi) {
    const std::array ops{
        patch::make_patch_op(&poll_backend_sc, &amd::poll_faults),
        patch::make_patch_op(&flush_domain_sc, &amd::flush_domain),
        patch::make_patch_op(&flush_range_sc, &amd::flush_range),
        patch::make_nop_op(&after_map_sc),
        patch::make_patch_op(&attach_sc, &amd::attach),
        patch::make_patch_op(&detach_sc, &amd::detach),
        patch::make_patch_op(&remap_ioapic_sc, &amd::remap_ioapic),
        patch::make_patch_op(&remap_msi_sc, &amd::remap_msi),
        patch::make_patch_op(&retarget_sc, &amd::retarget),
        patch::make_patch_op(&release_sc, &amd::release),
        patch::make_patch_op(&is_covered_sc, &amd::is_covered),
    };

    (void)patch::StaticCallPatcher::patch(ops);
  }
}

// One domain, mapped one to one, for every device the firmware keeps using memory with. They can
// reach each other's ranges, which are all the firmware's anyway.
[[nodiscard]] bool attach_reserved(const std::span<const ReservedRegion> regions) noexcept {
  if (regions.empty()) {
    return true;
  }

  const auto domain = create_domain();
  if (!domain) [[unlikely]] {
    return false;
  }

  const std::uint64_t dom_limit = (*domain)->iova_limit;
  bool complete = true;
  for (const ReservedRegion& region : regions) {
    if (region.limit < region.base || !is_covered(region.source)) [[unlikely]] {
      continue;
    }

    const std::uint64_t base = utils::maths::align_down(region.base, memory::PAGE_SIZE);
    if (base >= dom_limit) [[unlikely]] {
      complete = false;
      continue;
    }

    const auto aligned_end = utils::maths::align_up_checked(region.limit, memory::PAGE_SIZE);
    std::uint64_t end = dom_limit;
    if (aligned_end) {
      if (*aligned_end == region.limit) {
        end = utils::maths::checked_add<std::uint64_t>(*aligned_end, memory::PAGE_SIZE)
                  .value_or(dom_limit);
      } else {
        end = *aligned_end;
      }

      end = std::min(end, dom_limit);
    }

    for (std::uint64_t page = base; page < end; page += memory::PAGE_SIZE) {
      auto mapped = map(**domain, page, PhysicalAddress{page}, memory::PAGE_SIZE,
                        memory::vmm::IoAccess::ReadWrite);
      complete = complete && (mapped || mapped.error() == Error::AlreadyMapped);
    }

    auto attached = attach(**domain, region.source);
    complete = complete && (attached || attached.error() == Error::InvalidState);
  }

  if ((*domain)->attached.empty()) {
    destroy_domain(*domain);
  }

  return complete;
}
}  // namespace

namespace detail {
void record_fault(const Fault& fault) noexcept {
  {
    const utils::IrqSaveGuard guard{g_fault_lock};
    g_last_fault = fault;
  }

  if (const FaultCallback cb = g_fault_callback.load(std::memory_order_acquire)) {
    cb(fault);
  }

  const std::uint64_t seen = g_faults.fetch_add(1, std::memory_order_release);
  if (seen < LOGGED_FAULTS) {
    utils::logger::warn("IOMMU: {} fault from {:04x}:{:02x}:{:02x}.{} at {:#x}, reason {:#x}{}\n",
                        fault.write ? "write" : "read", fault.source.segment,
                        fault.source.requester_id >> 8, (fault.source.requester_id >> 3) & 0x1F,
                        fault.source.requester_id & 0x7, fault.address, fault.reason,
                        seen + 1 == LOGGED_FAULTS ? " (the rest only counted)" : "");
  }
}

std::uint16_t take_domain_id(const std::uint32_t limit) noexcept {
  const utils::IrqSaveGuard guard{g_domain_id_lock};
  const std::size_t ids = std::min<std::size_t>(limit, MAX_DOMAIN_IDS);
  for (std::size_t word = 0; word * 64 < ids; ++word) {
    if (const std::uint64_t free = ~g_domain_ids[word]; free != 0) {
      const auto bit = static_cast<std::size_t>(std::countr_zero(free));
      if (word * 64 + bit >= ids) {
        break;
      }

      g_domain_ids[word] |= std::uint64_t{1} << bit;
      return static_cast<std::uint16_t>(word * 64 + bit);
    }
  }

  return 0;
}

void give_domain_id(const std::uint16_t id) noexcept {
  KASSERT(id != 0 && id < MAX_DOMAIN_IDS);
  const utils::IrqSaveGuard guard{g_domain_id_lock};
  g_domain_ids[id / 64] &= ~(std::uint64_t{1} << (id % 64));
}
}  // namespace detail

void initialize() noexcept {
  Status found{};
  std::span<const ReservedRegion> reserved;
  if (vtd::initialize(found)) {
    found.kind = Kind::IntelVtd;
    reserved = vtd::reserved();
  } else if (amd::initialize(found)) {
    found.kind = Kind::AmdVi;
    reserved = amd::reserved();
  } else {
    utils::logger::info("IOMMU: none; devices reach memory directly\n");
    return;
  }

  g_status = found;
  patch_backend_calls(found.kind);

  if (found.dma_remapping) {
    if (!attach_reserved(reserved)) [[unlikely]] {
      utils::logger::warn("IOMMU: not every reserved region could be mapped\n");
    }

    const bool enabled = found.kind == Kind::IntelVtd ? vtd::enable_dma() : amd::enable_dma();
    g_status.dma_remapping = enabled;
    found.dma_remapping = enabled;
    if (!enabled && found.kind == Kind::AmdVi) {
      g_status.interrupt_remapping = false;
      found.interrupt_remapping = false;
    }
  }

  constexpr auto VECTOR = std::to_underlying(hw::interrupts::InterruptVector::IommuFault);
  hw::interrupts::InterruptManager::register_handler(VECTOR, &g_fault_registration);
  const std::uint32_t here = hw::percpu::lapic().id();
  g_status.fault_interrupts = found.kind == Kind::IntelVtd
                                  ? vtd::enable_fault_interrupts(here, VECTOR)
                                  : amd::enable_fault_interrupts(here, VECTOR);

  utils::logger::info(
      "IOMMU: {} with {} unit(s): DMA remapping {}, interrupt remapping {}{}, fault interrupts {}, "
      "IOVAs below {:#x}\n",
      found.kind == Kind::IntelVtd ? "VT-d" : "AMD-Vi", found.units,
      found.dma_remapping ? "on" : "off", found.interrupt_remapping ? "on" : "off",
      found.x2apic_destinations ? " (x2APIC)" : "", g_status.fault_interrupts ? "on" : "off",
      found.iova_limit);
}

Status status() noexcept { return g_status; }

std::expected<IoApicRoute, Error> remap_ioapic(const std::uint8_t ioapic_id,
                                               const Interrupt& interrupt) noexcept {
  if (!g_status.interrupt_remapping) {
    return std::unexpected(Error::NotImplemented);
  }

  return remap_ioapic_sc(ioapic_id, interrupt);
}

std::expected<MsiRoute, Error> remap_msi(const Source source, const Interrupt& interrupt,
                                         const std::uint32_t count) noexcept {
  if (!g_status.interrupt_remapping) {
    return std::unexpected(Error::NotImplemented);
  }

  if (count == 0 || count > 32 || !std::has_single_bit(count)) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  return remap_msi_sc(source, interrupt, count);
}

std::expected<void, Error> retarget(const Remapped handle, const Interrupt& interrupt) noexcept {
  if (!g_status.interrupt_remapping) {
    return std::unexpected(Error::NotImplemented);
  }

  return retarget_sc(handle, interrupt);
}

void release(const Remapped handle) noexcept { release_sc(handle); }

std::expected<Domain*, Error> create_domain(const bool first_stage) noexcept {
  if (!g_status.dma_remapping || (first_stage && !g_status.first_stage)) {
    return std::unexpected(Error::NotImplemented);
  }

  memory::vmm::IoPteFormat format{};
  std::uint8_t levels = 0;
  std::uint64_t limit = 0;
  bool coherent = false;
  std::uint32_t max_ids = 0;
  switch (g_status.kind) {
    case Kind::IntelVtd:
      format = vtd::format(first_stage), levels = vtd::levels(first_stage);
      limit = vtd::iova_limit(first_stage), coherent = vtd::coherent();
      max_ids = vtd::max_domains();
      break;
    case Kind::AmdVi:
      format = amd::format(first_stage), levels = amd::levels(first_stage);
      limit = amd::iova_limit(first_stage), coherent = amd::coherent();
      max_ids = amd::max_domains();
      break;
    case Kind::None:
      return std::unexpected(Error::NotImplemented);
  }

  const std::uint16_t id = detail::take_domain_id(max_ids);
  if (id == 0) [[unlikely]] {
    return std::unexpected(Error::OutOfMemory);
  }

  auto table = memory::vmm::IoPageTable::create(format, levels, coherent);
  auto* domain = table ? new (std::nothrow_t{}) Domain{} : nullptr;
  if (domain == nullptr) [[unlikely]] {
    if (table) {
      delete *table;
    }

    detail::give_domain_id(id);
    return std::unexpected(Error::OutOfMemory);
  }

  domain->table = *table;
  domain->id = id;
  domain->first_stage = format == memory::vmm::IoPteFormat::FirstStage;
  domain->iova_limit = limit;
  return domain;
}

std::uint64_t iova_limit(const Domain& domain) noexcept { return domain.iova_limit; }

void detach_all(Domain& domain) noexcept {
  while (true) {
    Attachment last;
    {
      const utils::PreemptGuard<utils::QSpinlock> guard{domain.lock};
      if (domain.attached.empty()) {
        return;
      }

      last = domain.attached[domain.attached.size() - 1];
    }

    if (!detach(domain, last.source, last.options.pasid)) [[unlikely]] {
      const utils::PreemptGuard<utils::QSpinlock> guard{domain.lock};
      for (std::size_t i = domain.attached.size(); i > 0; --i) {
        const Attachment& cur = domain.attached[i - 1];
        if (cur.source == last.source && cur.options.pasid == last.options.pasid) {
          domain.attached[i - 1] = domain.attached[domain.attached.size() - 1];
          domain.attached.pop_back();
          break;
        }
      }
    }
  }
}

void destroy_domain(Domain* const domain) noexcept {
  if (domain == nullptr) {
    return;
  }

  detach_all(*domain);
  flush_domain_sc(*domain);

  delete domain->table;
  detail::give_domain_id(domain->id);
  delete domain;
}

std::expected<void, Error> attach(Domain& domain, const Source source,
                                  const AttachOptions options) noexcept {
  if (options.device_iotlb && !g_status.device_iotlb) [[unlikely]] {
    return std::unexpected(Error::NotImplemented);
  }

  if (options.ats_queue_depth > 31) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  const bool tagged = options.pasid != NO_PASID;
  if ((tagged && g_status.pasid_limit == 0) || (options.nested && !g_status.nested)) [[unlikely]] {
    return std::unexpected(Error::NotImplemented);
  }

  if (domain.passthrough && (options.nested || tagged)) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  if ((tagged && (options.pasid == 0 || options.pasid >= g_status.pasid_limit)) ||
      (options.nested && (domain.first_stage || options.first_stage_root % memory::PAGE_SIZE != 0 ||
                          options.first_stage_root >= domain.iova_limit))) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  return attach_sc(domain, source, options);
}

std::expected<void, Error> detach(Domain& domain, const Source source,
                                  const std::uint32_t pasid) noexcept {
  return detach_sc(domain, source, pasid);
}

void flush(Domain& domain) noexcept {
  if (!domain.passthrough) {
    flush_domain_sc(domain);
  }
}

std::expected<void, Error> map(Domain& domain, std::uint64_t iova, PhysicalAddress phys,
                               std::size_t bytes, memory::vmm::IoAccess access) noexcept {
  if (domain.passthrough) {
    return std::unexpected(Error::InvalidState);
  }

  if (bytes == 0) {
    return std::unexpected(Error::InvalidAlignment);
  }

  if (iova >= domain.iova_limit || bytes > domain.iova_limit - iova) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  const auto mapped = domain.table->map(iova, phys, bytes, access);
  if (mapped) {
    after_map_sc(domain);
  }

  return mapped;
}

void unmap(Domain& domain, const std::uint64_t iova, const std::size_t bytes) noexcept {
  if (domain.passthrough || bytes == 0) {
    return;
  }

  if (domain.table->unmap(iova, bytes) != 0) {
    flush_range_sc(domain, iova, bytes);
  }
}

std::optional<PhysicalAddress> translate(const Domain& domain, const std::uint64_t iova) noexcept {
  if (domain.passthrough) {
    return PhysicalAddress{iova};
  }

  return domain.table->translate(iova);
}

std::uint64_t fault_count() noexcept {
  poll_backend_sc();
  return g_faults.load(std::memory_order_acquire);
}

std::uint64_t fault_interrupts() noexcept {
  return g_fault_interrupts.load(std::memory_order_acquire);
}

std::optional<Fault> last_fault() noexcept {
  if (fault_count() == 0) {
    return std::nullopt;
  }

  const utils::IrqSaveGuard guard{g_fault_lock};
  return g_last_fault;
}

bool is_covered(Source source) noexcept { return is_covered_sc(source); }

void set_fault_handler(FaultCallback callback) noexcept {
  g_fault_callback.store(callback, std::memory_order_release);
}

std::expected<Domain*, Error> create_passthrough_domain() noexcept {
  if (!g_status.dma_remapping || !g_status.passthrough) {
    return std::unexpected(Error::NotImplemented);
  }

  const std::uint32_t max_ids =
      g_status.kind == Kind::IntelVtd ? vtd::max_domains() : amd::max_domains();
  const std::uint16_t id = detail::take_domain_id(max_ids);
  if (id == 0) [[unlikely]] {
    return std::unexpected(Error::OutOfMemory);
  }

  auto* domain = new (std::nothrow_t{}) Domain{};
  if (domain == nullptr) [[unlikely]] {
    detail::give_domain_id(id);
    return std::unexpected(Error::OutOfMemory);
  }

  domain->id = id;
  domain->passthrough = true;
  domain->iova_limit = ~std::uint64_t{0};
  return domain;
}

void flush(Domain& domain, std::uint64_t iova, std::size_t bytes) noexcept {
  if (domain.passthrough || bytes == 0) {
    return;
  }

  flush_range_sc(domain, iova, bytes);
}
}  // namespace kernel::hw::iommu
