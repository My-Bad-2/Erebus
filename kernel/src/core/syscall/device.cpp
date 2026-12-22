module erebus.kernel;

import erebus.base;
import erebus.containers;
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
import :priv_syscall_handlers;
import :proc;
import :sched_core;
import :sched_sync;
import :thread;
import :vm;
import :vma;

namespace kernel::core::syscall::handlers {
namespace {
// A PCI function as user code names it: segment << 16 | requester ID.
[[nodiscard]] std::expected<hw::iommu::Source, Error> function_arg(std::uint64_t raw) noexcept {
  if (raw > 0xFFFFFFFF) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  return hw::iommu::Source{
      .segment = static_cast<std::uint16_t>(raw >> 16),
      .requester_id = static_cast<std::uint16_t>(raw),
  };
}
}  // namespace

std::int64_t dev_irq_bind(const Frame& frame) noexcept {
  auto irq_id = frame.cap_arg<0>();
  auto notification_id = frame.cap_arg<1>();
  auto cspace = caller_cspace();

  Error error = first_error(irq_id, notification_id, cspace);
  if (error != Error::Success) [[unlikely]] {
    return encode_error(error);
  }

  auto irq = (*cspace)->acquire<ipc::IrqHandler>(*irq_id);
  if (!irq) [[unlikely]] {
    return encode_error(irq.error());
  }

  if (notification_id->is_null()) {
    return to_rax(irq->object->clear_notification(irq->rights));
  }

  auto notification =
      (*cspace)->acquire<ipc::Notification>(*notification_id, ipc::CapRights::Write);
  if (!notification) [[unlikely]] {
    return encode_error(notification.error());
  }

  auto badge = resolve_badge(*notification, frame.arg<2>());
  if (!badge) [[unlikely]] {
    return encode_error(badge.error());
  }

  std::uint64_t effective_badge = *badge != 0 ? *badge : irq->object->default_badge();
  return to_rax(irq->object->set_notification(irq->rights, *notification->object, effective_badge));
}

std::int64_t dev_irq_ack(const Frame& frame) noexcept {
  auto irq_id = frame.cap_arg<0>();
  if (!irq_id) [[unlikely]] {
    return encode_error(irq_id.error());
  }

  return to_rax(acquire_cap<ipc::IrqHandler>(*irq_id).and_then(
      [](const auto& irq) { return irq.object->acknowledge(irq.rights); }));
}

std::int64_t dev_mmio_map(const Frame& frame) noexcept {
  auto proc_id = frame.cap_arg<0>();
  auto region = frame.cap_arg<1>();
  auto hint = hint_arg(frame.arg<4>());

  Error error = first_error(proc_id, region, hint);
  if (error != Error::Success) [[unlikely]] {
    return encode_error(error);
  }

  std::size_t offset = frame.arg<2>();
  std::size_t length = frame.arg<3>();

  auto cspace = caller_cspace();
  if (!cspace) [[unlikely]] {
    return encode_error(cspace.error());
  }

  if (proc_id->is_null()) [[likely]] {
    auto space = caller_space();
    if (!space) [[unlikely]] {
      return encode_error(space.error());
    }

    return to_rax((*cspace)->acquire<ipc::MmioRegion>(*region).and_then([&](const auto& mmio) {
      return mmio.object->map_into(**space, mmio.rights, offset, length, true, *hint);
    }));
  }

  return to_rax((*cspace)->acquire<ipc::ProcessCap>(*proc_id).and_then([&](const auto& process) {
    return process.object->map_mmio(process.rights, **cspace, *region, offset, length, *hint);
  }));
}

std::int64_t dev_mmio_derive(const Frame& frame) noexcept {
  auto mmio_id = frame.cap_arg<0>();
  auto cache = cache_mode_arg(frame.arg<3>());
  auto rights = rights_arg(frame.arg<4>());

  Error error = first_error(mmio_id, cache, rights);
  if (error != Error::Success) [[unlikely]] {
    return encode_error(error);
  }

  auto cspace = caller_cspace();
  if (!cspace) [[unlikely]] {
    return encode_error(cspace.error());
  }

  auto mmio = (*cspace)->acquire<ipc::MmioRegion>(*mmio_id);
  if (!mmio) [[unlikely]] {
    return encode_error(mmio.error());
  }

  auto part =
      mmio->object->derive(mmio->rights, frame.arg<1>(), frame.arg<2>(), *cache, caller_quota());
  if (!part) [[unlikely]] {
    return encode_error(part.error());
  }

  return to_rax((*cspace)->insert(**part, *rights & mmio->rights));
}

std::int64_t dev_dma_alloc(const Frame& frame) noexcept {
  auto pool_id = frame.cap_arg<0>();
  auto size = size_arg(frame.arg<1>());
  auto cache = cache_mode_arg(frame.arg<2>());
  auto domain_id = frame.cap_arg<5>();

  Error error = first_error(pool_id, size, cache, domain_id);
  if (error != Error::Success) [[unlikely]] {
    return encode_error(error);
  }

  memory::VirtualAddress segments_at = frame.address<3>();
  std::size_t req_count = segments_at.is_null() ? 0 : frame.arg<4>();
  auto req_bytes = klib::maths::checked_mul(req_count, sizeof(ipc::DmaSegment));
  if (!req_bytes || !hw::user::is_user_range(segments_at, *req_bytes)) [[unlikely]] {
    return encode_error(Error::InvalidArgument);
  }

  auto space = caller_space();
  auto cspace = caller_cspace();
  error = first_error(space, cspace);
  if (error != Error::Success) [[unlikely]] {
    return encode_error(error);
  }

  auto pool = (*cspace)->acquire<ipc::DmaPool>(*pool_id);
  if (!pool) [[unlikely]] {
    return encode_error(pool.error());
  }

  std::optional<ipc::Held<ipc::DmaDomain>> domain;
  if (!domain_id->is_null()) {
    auto held_domain = (*cspace)->acquire<ipc::DmaDomain>(*domain_id);
    if (!held_domain) [[unlikely]] {
      return encode_error(held_domain.error());
    }

    domain = std::move(*held_domain);
  }

  // Bound the kernel buffer by both caller request and actual buffer page count (capped by quota).
  std::size_t max_pages =
      klib::maths::div_round_up(std::min(*size, pool->object->quota()), memory::PAGE_SIZE);
  std::size_t wanted = std::min(req_count, max_pages);

  constexpr std::size_t INLINE_DMA_SEGMENTS = 32;
  std::array<ipc::DmaSegment, INLINE_DMA_SEGMENTS> inline_segments{};
  klib::Vector<ipc::DmaSegment> dyn_segments{};
  std::span<ipc::DmaSegment> wanted_segments;
  if (wanted <= INLINE_DMA_SEGMENTS) {
    wanted_segments = std::span{inline_segments}.first(wanted);
  } else {
    if (!dyn_segments.resize(wanted)) [[unlikely]] {
      return encode_error(Error::OutOfMemory);
    }

    wanted_segments = std::span{dyn_segments.data(), wanted};
  }

  auto buffer = pool->object->allocate(**space, pool->rights, *size, true, *cache, wanted_segments,
                                       domain ? &*domain->object : nullptr,
                                       domain ? domain->rights : ipc::CapRights::None);
  if (!buffer) [[unlikely]] {
    return encode_error(buffer.error());
  }

  std::size_t pages = klib::maths::div_round_up(buffer->size_bytes, memory::PAGE_SIZE);
  auto copied =
      copy_to_user(segments_at, std::as_bytes(wanted_segments.first(std::min(pages, wanted))));
  if (!copied) [[unlikely]] {
    (void)pool->object->free(**space, pool->rights, buffer->virt_addr);
    return encode_error(copied.error());
  }

  frame.set_second_result(buffer->first_phys_addr.value());
  return to_rax(std::expected<memory::VirtualAddress, Error>{buffer->virt_addr});
}

std::int64_t dev_dma_free(const Frame& frame) noexcept {
  auto pool_id = frame.cap_arg<0>();
  if (!pool_id) [[unlikely]] {
    return encode_error(pool_id.error());
  }

  auto space = caller_space();
  auto pool = acquire_cap<ipc::DmaPool>(*pool_id);
  if (Error error = first_error(space, pool); error != Error::Success) [[unlikely]] {
    return encode_error(error);
  }

  return to_rax(pool->object->free(**space, pool->rights, frame.address<1>()));
}

std::int64_t dev_domain_create(const Frame& frame) noexcept {
  auto iommu_id = frame.cap_arg<0>();
  if (!iommu_id) [[unlikely]] {
    return encode_error(iommu_id.error());
  }

  constexpr std::uint64_t FIRST_STAGE = 1u << 0;  // the CPU's page table format
  if ((frame.arg<1>() & ~FIRST_STAGE) != 0) [[unlikely]] {
    return encode_error(Error::InvalidFlags);
  }

  auto cspace = caller_cspace();
  if (!cspace) [[unlikely]] {
    return encode_error(cspace.error());
  }

  auto iommu = (*cspace)->acquire<ipc::IommuControl>(*iommu_id);
  if (!iommu) [[unlikely]] {
    return encode_error(iommu.error());
  }

  auto domain = iommu->object->create_domain(iommu->rights, caller_quota(),
                                             (frame.arg<1>() & FIRST_STAGE) != 0);
  if (!domain) [[unlikely]] {
    return encode_error(domain.error());
  }

  return to_rax((*cspace)->insert(**domain, ipc::CapRights::DriverFull));
}

std::int64_t dev_domain_attach(const Frame& frame) noexcept {
  constexpr std::uint64_t DEVICE_IOTLB = 1u << 0;
  constexpr std::uint64_t TAGGED = 1u << 1;
  constexpr std::uint64_t NESTED = 1u << 2;
  constexpr unsigned QUEUE_DEPTH_SHIFT = 8;
  constexpr std::uint64_t QUEUE_DEPTH = 0x1Fu << QUEUE_DEPTH_SHIFT;
  constexpr unsigned GCR3_LEVELS_SHIFT = 16;
  constexpr std::uint64_t GCR3_LEVELS = 0x3u << GCR3_LEVELS_SHIFT;
  constexpr std::uint64_t UNTAGGED_FIRST_STAGE = 1u << 18;
  std::uint64_t flags = frame.arg<3>();
  bool device_iotlb = (flags & DEVICE_IOTLB) != 0;
  bool tagged = (flags & TAGGED) != 0;
  bool nested = (flags & NESTED) != 0;

  constexpr auto kSupportedFlags =
      DEVICE_IOTLB | TAGGED | NESTED | QUEUE_DEPTH | GCR3_LEVELS | UNTAGGED_FIRST_STAGE;

  bool has_unknown_flags = (flags & ~kSupportedFlags) != 0;
  bool invalid_queue_depth = !device_iotlb && (flags & QUEUE_DEPTH);
  bool invalid_nested_flags = !nested && (flags & (GCR3_LEVELS | UNTAGGED_FIRST_STAGE));

  if (has_unknown_flags || invalid_queue_depth || invalid_nested_flags) [[unlikely]] {
    return encode_error(Error::InvalidFlags);
  }

  if ((tagged && frame.arg<4>() >= hw::iommu::NO_PASID) || (!tagged && frame.arg<4>() != 0) ||
      (!nested && frame.arg<5>() != 0)) [[unlikely]] {
    return encode_error(Error::InvalidArgument);
  }

  auto domain_id = frame.cap_arg<0>();
  auto iommu_id = frame.cap_arg<1>();
  auto function = function_arg(frame.arg<2>());
  auto cspace = caller_cspace();

  Error error = first_error(domain_id, iommu_id, function, cspace);
  if (error != Error::Success) [[unlikely]] {
    return encode_error(error);
  }

  auto domain = (*cspace)->acquire<ipc::DmaDomain>(*domain_id);
  auto iommu = (*cspace)->acquire<ipc::IommuControl>(*iommu_id);

  error = first_error(domain, iommu);
  if (error != Error::Success) [[unlikely]] {
    return encode_error(error);
  }

  hw::iommu::AttachOptions options{
      .device_iotlb = device_iotlb,
      .ats_queue_depth = static_cast<std::uint8_t>((flags & QUEUE_DEPTH) >> QUEUE_DEPTH_SHIFT),
      .pasid = tagged ? static_cast<std::uint32_t>(frame.arg<4>()) : hw::iommu::NO_PASID,
      .nested = nested,
      .first_stage_root = nested ? frame.arg<5>() : 0,
      .gcr3_levels = static_cast<std::uint8_t>((flags & GCR3_LEVELS) >> GCR3_LEVELS_SHIFT),
      .untagged_first_stage = (flags & UNTAGGED_FIRST_STAGE) != 0,
  };

  return to_rax(
      iommu->object->attach(iommu->rights, *domain->object, domain->rights, *function, options));
}

std::int64_t dev_domain_detach(const Frame& frame) noexcept {
  constexpr std::uint64_t TAGGED = 1u << 1;  // the attachment for the PASID in arg 4
  std::uint64_t flags = frame.arg<3>();
  if ((flags & ~TAGGED) != 0) [[unlikely]] {
    return encode_error(Error::InvalidFlags);
  }

  bool tagged = (flags & TAGGED) != 0;
  if ((tagged && frame.arg<4>() >= hw::iommu::NO_PASID) || (!tagged && frame.arg<4>() != 0))
      [[unlikely]] {
    return encode_error(Error::InvalidArgument);
  }

  auto domain_id = frame.cap_arg<0>();
  auto iommu_id = frame.cap_arg<1>();
  auto function = function_arg(frame.arg<2>());
  auto cspace = caller_cspace();

  Error error = first_error(domain_id, iommu_id, function, cspace);
  if (error != Error::Success) [[unlikely]] {
    return encode_error(error);
  }

  auto domain = (*cspace)->acquire<ipc::DmaDomain>(*domain_id);
  auto iommu = (*cspace)->acquire<ipc::IommuControl>(*iommu_id);

  error = first_error(domain, iommu);
  if (error != Error::Success) [[unlikely]] {
    return encode_error(error);
  }

  return to_rax(iommu->object->detach(
      iommu->rights, *domain->object, domain->rights, *function,
      tagged ? static_cast<std::uint32_t>(frame.arg<4>()) : hw::iommu::NO_PASID));
}

std::int64_t dev_domain_map(const Frame& frame) noexcept {
  constexpr std::uint64_t WRITABLE = 1u << 0;
  if ((frame.arg<5>() & ~WRITABLE) != 0) [[unlikely]] {
    return encode_error(Error::InvalidFlags);
  }

  auto domain_id = frame.cap_arg<0>();
  auto object_id = frame.cap_arg<1>();
  auto cspace = caller_cspace();

  Error error = first_error(domain_id, object_id, cspace);
  if (error != Error::Success) [[unlikely]] {
    return encode_error(error);
  }

  auto domain = (*cspace)->acquire<ipc::DmaDomain>(*domain_id);
  auto object = (*cspace)->acquire<ipc::SharedVmObject>(*object_id);

  error = first_error(domain, object);
  if (error != Error::Success) [[unlikely]] {
    return encode_error(error);
  }

  return to_rax(domain->object->map(domain->rights, *object->object, object->rights, frame.arg<2>(),
                                    frame.arg<3>(), frame.arg<4>(),
                                    (frame.arg<5>() & WRITABLE) != 0, caller_quota()));
}

std::int64_t dev_domain_unmap(const Frame& frame) noexcept {
  auto domain_id = frame.cap_arg<0>();
  if (!domain_id) [[unlikely]] {
    return encode_error(domain_id.error());
  }

  return to_rax(acquire_cap<ipc::DmaDomain>(*domain_id).and_then([&](const auto& domain) {
    return domain.object->unmap(domain.rights, frame.arg<1>());
  }));
}

std::int64_t dev_domain_flush(const Frame& frame) noexcept {
  auto domain_id = frame.cap_arg<0>();
  if (!domain_id) [[unlikely]] {
    return encode_error(domain_id.error());
  }

  return to_rax(acquire_cap<ipc::DmaDomain>(*domain_id).and_then([](const auto& domain) {
    return domain.object->flush(domain.rights);
  }));
}

std::int64_t dev_ioport_derive(const Frame& frame) noexcept {
  auto port_id = frame.cap_arg<0>();
  auto rights = rights_arg(frame.arg<3>());
  Error error = first_error(port_id, rights);
  if (error != Error::Success) [[unlikely]] {
    return encode_error(error);
  }

  if (frame.arg<1>() > ipc::IoPort::MAX_PORTS || frame.arg<2>() > ipc::IoPort::MAX_PORTS)
      [[unlikely]] {
    return encode_error(Error::OutOfBounds);
  }

  auto cspace = caller_cspace();
  if (!cspace) [[unlikely]] {
    return encode_error(cspace.error());
  }

  auto port = (*cspace)->acquire<ipc::IoPort>(*port_id);
  if (!port) [[unlikely]] {
    return encode_error(port.error());
  }

  auto part = port->object->derive(port->rights, static_cast<std::uint32_t>(frame.arg<1>()),
                                   static_cast<std::uint32_t>(frame.arg<2>()), caller_quota());
  if (!part) [[unlikely]] {
    return encode_error(part.error());
  }

  return to_rax((*cspace)->insert(**part, *rights & port->rights));
}

std::int64_t dev_ioport_read(const Frame& frame) noexcept {
  auto port_id = frame.cap_arg<0>();
  if (!port_id) [[unlikely]] {
    return encode_error(port_id.error());
  }

  if (frame.arg<1>() >= ipc::IoPort::MAX_PORTS) [[unlikely]] {
    return encode_error(Error::OutOfBounds);
  }

  if (frame.arg<2>() > 0xFF) [[unlikely]] {
    return encode_error(Error::InvalidArgument);
  }

  auto port = acquire_cap<ipc::IoPort>(*port_id);
  if (!port) [[unlikely]] {
    return encode_error(port.error());
  }

  auto value = port->object->read(port->rights, static_cast<std::uint32_t>(frame.arg<1>()),
                                  static_cast<std::uint8_t>(frame.arg<2>()));
  if (!value) [[unlikely]] {
    return encode_error(value.error());
  }

  return *value;
}

std::int64_t dev_ioport_write(const Frame& frame) noexcept {
  auto port_id = frame.cap_arg<0>();
  if (!port_id) [[unlikely]] {
    return encode_error(port_id.error());
  }

  if (frame.arg<1>() >= ipc::IoPort::MAX_PORTS) [[unlikely]] {
    return encode_error(Error::OutOfBounds);
  }

  if (frame.arg<2>() > 0xFF || frame.arg<3>() > 0xFFFFFFFF) [[unlikely]] {
    return encode_error(Error::InvalidArgument);
  }

  auto port = acquire_cap<ipc::IoPort>(*port_id);
  if (!port) [[unlikely]] {
    return encode_error(port.error());
  }

  auto res = port->object->write(port->rights, static_cast<std::uint32_t>(frame.arg<1>()),
                                 static_cast<std::uint8_t>(frame.arg<2>()),
                                 static_cast<std::uint32_t>(frame.arg<3>()));
  return to_rax(res);
}

std::int64_t dev_irq_create_msi(const Frame& frame) noexcept {
  auto control_id = frame.cap_arg<0>();
  std::uint64_t count = frame.arg<3>() == 0 ? 1 : frame.arg<3>();
  auto function = function_arg(frame.arg<1>());
  if (!control_id || !function || frame.arg<2>() > 0xFFFFFFFF ||
      count > ipc::IrqHandler::MAX_MSI_MESSAGES) [[unlikely]] {
    return encode_error(!control_id ? control_id.error() : Error::InvalidArgument);
  }

  auto cspace = caller_cspace();
  if (!cspace) [[unlikely]] {
    return encode_error(cspace.error());
  }

  auto control = (*cspace)->acquire<ipc::IrqControl>(*control_id);
  if (!control) [[unlikely]] {
    return encode_error(control.error());
  }

  auto vector = static_cast<std::uint32_t>(frame.arg<2>());
  auto vector_count = static_cast<std::uint32_t>(count);

  auto handler =
      control->object->create_msi(control->rights, *function, vector, vector_count, caller_quota());
  if (!handler) [[unlikely]] {
    return encode_error(handler.error());
  }

  ipc::IrqHandler::MsiMessage message = (*handler)->msi_message();
  auto inserted = (*cspace)->insert(**handler, ipc::CapRights::DriverFull);
  if (inserted) [[likely]] {
    frame.set_second_result(message.address | (std::uint64_t{message.data} << 32));
  }

  return to_rax(inserted);
}

std::int64_t dev_irq_create_gsi(const Frame& frame) noexcept {
  constexpr std::uint64_t LEVEL = 1u << 0;
  constexpr std::uint64_t ACTIVE_LOW = 1u << 1;
  std::uint64_t flags = frame.arg<3>();
  if ((flags & ~(LEVEL | ACTIVE_LOW)) != 0) [[unlikely]] {
    return encode_error(Error::InvalidFlags);
  }

  auto control_id = frame.cap_arg<0>();
  if (!control_id || frame.arg<1>() > 0xFFFFFFFF || frame.arg<2>() > 0xFFFFFFFF) [[unlikely]] {
    return encode_error(!control_id ? control_id.error() : Error::InvalidArgument);
  }

  auto cspace = caller_cspace();
  if (!cspace) [[unlikely]] {
    return encode_error(cspace.error());
  }

  auto control = (*cspace)->acquire<ipc::IrqControl>(*control_id);
  if (!control) [[unlikely]] {
    return encode_error(control.error());
  }

  auto gsi = static_cast<std::uint32_t>(frame.arg<1>());
  auto vector = static_cast<std::uint32_t>(frame.arg<2>());
  auto trigger_mode =
      (flags & LEVEL) != 0 ? hw::apic::TriggerMode::Level : hw::apic::TriggerMode::Edge;
  auto polarity =
      (flags & ACTIVE_LOW) != 0 ? hw::apic::PinPolarity::Low : hw::apic::PinPolarity::High;

  auto handler = control->object->create_gsi(control->rights, gsi, vector, trigger_mode, polarity,
                                             caller_quota());
  if (!handler) [[unlikely]] {
    return encode_error(handler.error());
  }

  return to_rax((*cspace)->insert(**handler, ipc::CapRights::DriverFull));
}

std::int64_t dev_memory_create(const Frame& frame) noexcept {
  auto device_id = frame.cap_arg<0>();
  auto size = size_arg(frame.arg<2>());
  auto cache = cache_mode_arg(frame.arg<3>());
  if (Error error = first_error(device_id, size, cache); error != Error::Success) [[unlikely]] {
    return encode_error(error);
  }

  auto cspace = caller_cspace();
  if (!cspace) [[unlikely]] {
    return encode_error(cspace.error());
  }

  auto device = (*cspace)->acquire<ipc::DeviceMemory>(*device_id);
  if (!device) [[unlikely]] {
    return encode_error(device.error());
  }

  auto region = device->object->create_region(
      device->rights, memory::PhysicalAddress{frame.arg<1>()}, *size, *cache, caller_quota());
  if (!region) [[unlikely]] {
    return encode_error(region.error());
  }

  return to_rax((*cspace)->insert(**region, ipc::CapRights::DriverFull));
}

std::int64_t dev_irq_move(const Frame& frame) noexcept {
  auto irq_id = frame.cap_arg<0>();
  if (!irq_id || frame.arg<1>() > 0xFFFFFFFF) [[unlikely]] {
    return encode_error(!irq_id ? irq_id.error() : Error::InvalidArgument);
  }

  auto irq = acquire_cap<ipc::IrqHandler>(*irq_id);
  if (!irq) [[unlikely]] {
    return encode_error(irq.error());
  }

  auto message = irq->object->move_to(irq->rights, static_cast<std::uint32_t>(frame.arg<1>()));
  if (!message) [[unlikely]] {
    return encode_error(message.error());
  }

  frame.set_second_result(message->address | (std::uint64_t{message->data} << 32));
  return 0;
}

std::int64_t dev_irq_move_done(const Frame& frame) noexcept {
  auto irq_id = frame.cap_arg<0>();
  if (!irq_id) [[unlikely]] {
    return encode_error(irq_id.error());
  }

  return to_rax(acquire_cap<ipc::IrqHandler>(*irq_id).and_then(
      [](const auto& irq) { return irq.object->finish_move(irq.rights); }));
}
}  // namespace kernel::core::syscall::handlers
