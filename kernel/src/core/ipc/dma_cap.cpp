#include <algorithm>
#include <bit>
#include <cstdint>
#include <expected>
#include <span>
#include <utility>

#include "core/ipc/driver_caps.hpp"
#include "driver_caps_internal.hpp"
#include "hal/hal.hpp"
#include "hal/iommu/iommu.hpp"
#include "memory/heap.hpp"
#include "memory/memory.hpp"
#include "memory/pmm.hpp"
#include "utils/assert.hpp"
#include "utils/maths.hpp"
#include "utils/vector.hpp"

namespace kernel::core::ipc {
DmaPool::~DmaPool() noexcept {
  while (Buffer* buffer = m_buffers) {
    m_buffers = buffer->next;
    if (buffer->domain != nullptr) {
      buffer->domain->release_ref();
    }

    buffer->object->drop_ref();
    memory::heap::kfree(buffer);
  }
}

std::expected<CapRef<DmaPool>, Error> DmaPool::create(std::size_t quota) noexcept {
  if (quota == 0 || quota > ~std::size_t{0} - memory::PAGE_SIZE) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  return TypedCapObject::create(utils::maths::align_up(quota, memory::PAGE_SIZE));
}

std::expected<DmaBufferAllocation, Error> DmaPool::allocate(
    memory::vmm::AddressSpace& space, CapRights rights, std::size_t size, bool user_accessible,
    memory::vmm::CacheMode cache, std::span<DmaSegment> segments, DmaDomain* domain,
    CapRights domain_rights) noexcept {
  if (!has_rights(rights, CapRights::ReadWrite | CapRights::Manage) ||
      (domain != nullptr && !has_rights(domain_rights, CapRights::Write))) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  if (size == 0 || size > m_quota) [[unlikely]] {
    return std::unexpected(size == 0 ? Error::InvalidArgument : Error::OutOfMemory);
  }

  const std::size_t bytes = utils::maths::align_up(size, memory::PAGE_SIZE);
  const std::size_t pages = bytes / memory::PAGE_SIZE;

  std::size_t taken = m_allocated.load(std::memory_order_relaxed);
  do {
    if (bytes > m_quota - taken) [[unlikely]] {
      return std::unexpected(Error::OutOfMemory);
    }
  } while (!m_allocated.compare_exchange_weak(taken, taken + bytes, std::memory_order_acq_rel,
                                              std::memory_order_relaxed));

  const auto give_back = [&] { m_allocated.fetch_sub(bytes, std::memory_order_acq_rel); };

  auto* buffer = static_cast<Buffer*>(memory::heap::kmalloc(sizeof(Buffer), alignof(Buffer)));
  memory::vmm::VMObject* object =
      buffer != nullptr ? memory::vmm::VMObject::create(memory::vmm::VMAType::SharedIPC,
                                                        memory::vmm::PageSize::Size4K, pages,
                                                        memory::pmm::PageMobility::Unmovable)
                        : nullptr;
  if (object == nullptr) [[unlikely]] {
    memory::heap::kfree(buffer);
    give_back();
    return std::unexpected(Error::OutOfMemory);
  }

  utils::Vector<memory::PhysicalAddress> frames;
  if (!frames.reserve(pages)) [[unlikely]] {
    object->drop_ref();
    memory::heap::kfree(buffer);
    give_back();
    return std::unexpected(Error::OutOfMemory);
  }

  for (std::size_t i = 0; i < pages; ++i) {
    const auto page = object->get_page(i);
    if (!page) [[unlikely]] {
      object->drop_ref();
      memory::heap::kfree(buffer);
      give_back();
      return std::unexpected(page.error());
    }

    (void)frames.push_back(*page);
  }

  using memory::vmm::AccessFlags;
  AccessFlags access = AccessFlags::Read | AccessFlags::Write;
  if (user_accessible) {
    access = access | AccessFlags::User;
  }

  auto mapped = space.map_object(object, bytes, 0, access, cache, memory::vmm::PageSize::Size4K,
                                 memory::vmm::VMAType::SharedIPC);
  if (!mapped) [[unlikely]] {
    object->drop_ref();
    memory::heap::kfree(buffer);
    give_back();
    return std::unexpected(mapped.error());
  }

  std::uint64_t iova = 0;
  if (domain != nullptr) {
    const auto at = domain->map_anywhere(domain_rights, std::span{frames.data(), frames.size()}, 0);
    if (!at) [[unlikely]] {
      (void)space.free(*mapped);
      object->drop_ref();
      memory::heap::kfree(buffer);
      give_back();
      return std::unexpected(at.error());
    }

    iova = *at;
    domain->add_ref();
  }

  for (std::size_t i = 0; i < std::min(pages, segments.size()); ++i) {
    const memory::PhysicalAddress addr =
        domain != nullptr ? memory::PhysicalAddress{iova + i * memory::PAGE_SIZE} : frames[i];

    segments[i] = DmaSegment{
        .phys_addr = addr,
        .size_bytes = memory::PAGE_SIZE,
    };
  }

  *buffer = Buffer{
      .next = nullptr,
      .object = object,
      .space = &space,
      .virt = *mapped,
      .size = bytes,
      .domain = domain,
      .iova = iova,
  };

  {
    Guard guard{m_lock};
    buffer->next = m_buffers;
    m_buffers = buffer;
  }

  return DmaBufferAllocation{
      .virt_addr = *mapped,
      .first_phys_addr = domain != nullptr ? memory::PhysicalAddress{iova} : frames[0],
      .size_bytes = bytes,
  };
}

std::expected<void, Error> DmaPool::free(memory::vmm::AddressSpace& space, CapRights rights,
                                         memory::VirtualAddress virt) noexcept {
  if (!has_rights(rights, CapRights::Manage)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  Buffer* buffer = nullptr;
  {
    Guard guard{m_lock};
    for (Buffer** link = &m_buffers; *link != nullptr; link = &(*link)->next) {
      if ((*link)->space == &space && (*link)->virt == virt) {
        buffer = *link;
        *link = buffer->next;
        break;
      }
    }
  }

  if (buffer == nullptr) [[unlikely]] {
    return std::unexpected(Error::NotFound);
  }

  if (buffer->domain != nullptr) {
    (void)buffer->domain->unmap(CapRights::Write, buffer->iova);
    buffer->domain->release_ref();
  }

  // Only remove the CPU VMA if it still belongs to this buffer's VMObject.
  (void)space.free_if_object(virt, buffer->object);
  buffer->object->drop_ref();
  m_allocated.fetch_sub(buffer->size, std::memory_order_acq_rel);
  memory::heap::kfree(buffer);
  return {};
}

void DmaDomain::release(Mapping& mapping) noexcept {
  for (std::size_t i = 0; i < mapping.frame_count; ++i) {
    memory::pmm::free_pages(mapping.frames[i], mapping.order);
  }

  memory::heap::kfree(mapping.frames);
  mapping.frames = nullptr;
  mapping.frame_count = 0;
  mapping.charge = memory::QuotaCharge{};
}

DmaDomain::~DmaDomain() noexcept {
  hw::iommu::destroy_domain(m_domain);
  for (std::size_t i = 0; i < m_mappings.size(); ++i) {
    release(m_mappings[i]);
  }
}

std::expected<DmaDomain::Mapping, Error> DmaDomain::hold(
    std::uint64_t iova, std::span<const memory::PhysicalAddress> frames, std::uint8_t order,
    memory::QuotaCharge charge) noexcept {
  auto* held = static_cast<memory::PhysicalAddress*>(memory::heap::kmalloc(
      frames.size() * sizeof(memory::PhysicalAddress), alignof(memory::PhysicalAddress)));

  if (held == nullptr) [[unlikely]] {
    return std::unexpected(Error::OutOfMemory);
  }

  Mapping mapping{
      .iova = iova,
      .bytes = frames.size() * (memory::PAGE_SIZE << order),
      .order = order,
      .frames = held,
      .frame_count = 0,
      .charge = std::move(charge),
  };

  for (const memory::PhysicalAddress frame : frames) {
    if (!memory::pmm::phys_to_page(frame)->try_get_ref()) [[unlikely]] {
      release(mapping);
      return std::unexpected(Error::InvalidState);
    }

    held[mapping.frame_count++] = frame;
  }

  return mapping;
}

std::expected<void, Error> DmaDomain::install(Mapping&& mapping, const bool writable) noexcept {
  if (!m_mappings.reserve(m_mappings.size() + 1)) [[unlikely]] {
    release(mapping);
    return std::unexpected(Error::OutOfMemory);
  }

  const std::size_t page_bytes = memory::PAGE_SIZE << mapping.order;
  const auto access = writable ? memory::vmm::IoAccess::ReadWrite : memory::vmm::IoAccess::Read;
  for (std::size_t i = 0; i < mapping.frame_count; ++i) {
    const auto mapped = hw::iommu::map(*m_domain, mapping.iova + i * page_bytes, mapping.frames[i],
                                       page_bytes, access);
    if (!mapped) [[unlikely]] {
      if (i != 0) {
        hw::iommu::unmap(*m_domain, mapping.iova, i * page_bytes);
      }

      release(mapping);
      return std::unexpected(mapped.error());
    }
  }

  [[maybe_unused]] const auto kept = m_mappings.push_back(std::move(mapping));
  KASSERT(kept.has_value());
  return {};
}

std::expected<std::uint64_t, Error> DmaDomain::free_iova(std::size_t bytes,
                                                         std::size_t alignment) const noexcept {
  constexpr std::uint64_t FIRST = 1ul << 20;
  const std::uint64_t limit = hw::iommu::iova_limit(*m_domain);
  if (bytes == 0 || alignment == 0 || !std::has_single_bit(alignment) || bytes > limit)
      [[unlikely]] {
    return std::unexpected(Error::OutOfMemory);
  }

  std::uint64_t candidate = FIRST;
  for (bool moved = true; moved;) {
    if (candidate >= limit || bytes > limit - candidate) [[unlikely]] {
      return std::unexpected(Error::OutOfMemory);
    }

    moved = false;
    for (std::size_t i = 0; i < m_mappings.size(); ++i) {
      const Mapping& mapping = m_mappings[i];
      if (candidate < mapping.iova + mapping.bytes && mapping.iova < candidate + bytes) {
        const auto next = utils::maths::align_up_checked(mapping.iova + mapping.bytes, alignment);
        if (!next) [[unlikely]] {
          return std::unexpected(Error::OutOfMemory);
        }

        candidate = *next;
        moved = true;
        break;
      }
    }
  }

  if (candidate >= limit || bytes > limit - candidate) [[unlikely]] {
    return std::unexpected(Error::OutOfMemory);
  }

  return candidate;
}

std::expected<void, Error> DmaDomain::map(CapRights rights, const SharedVmObject& object,
                                          CapRights object_rights, std::size_t first_page,
                                          std::size_t pages, std::uint64_t iova, bool writable,
                                          memory::Quota* quota) noexcept {
  if (!has_rights(rights, CapRights::Write) ||
      !has_rights(object_rights, CapRights::Read | CapRights::Manage) ||
      (writable && !has_rights(object_rights, CapRights::Write))) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  if (pages == 0) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  const std::size_t window = object.pages();
  if (first_page >= window || pages > window - first_page) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  memory::vmm::VMObject* vm_obj = object.vm_object();
  const memory::vmm::PageSize size = vm_obj->page_size();
  const std::size_t page_bytes = memory::vmm::get_page_bytes(size);
  const std::uint8_t order = memory::vmm::get_page_order(size);
  if (!utils::maths::is_aligned(iova, page_bytes)) [[unlikely]] {
    return std::unexpected(Error::InvalidAlignment);
  }

  const auto total_bytes = pages_to_bytes(pages, page_bytes);
  if (!total_bytes) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  const std::uint64_t limit = hw::iommu::iova_limit(*m_domain);
  if (iova >= limit || *total_bytes > limit - iova) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  auto charge = memory::QuotaCharge::take(
      quota, pages * sizeof(memory::PhysicalAddress) + (*total_bytes / memory::PAGE_SIZE) * 8);
  if (!charge) [[unlikely]] {
    return std::unexpected(charge.error());
  }

  utils::Vector<memory::PhysicalAddress> frames;
  if (!frames.reserve(pages)) [[unlikely]] {
    return std::unexpected(Error::OutOfMemory);
  }

  // Pin once before collecting frames so none can migrate while mapping them to DMA.
  vm_obj->pin();
  for (std::size_t i = 0; i < pages; ++i) {
    while (true) {
      const auto phys = vm_obj->get_page(object.first_page() + first_page + i);
      if (phys) {
        (void)frames.push_back(*phys);
        break;
      }

      if (phys.error() != Error::WouldBlock) [[unlikely]] {
        return std::unexpected(phys.error());
      }

      hw::pause();
    }
  }

  auto mapping = hold(iova, std::span{frames.data(), frames.size()}, order, std::move(*charge));
  if (!mapping) [[unlikely]] {
    return std::unexpected(mapping.error());
  }

  const utils::NakedGuard guard{m_lock};
  return install(std::move(*mapping), writable);
}

std::expected<std::uint64_t, Error> DmaDomain::map_anywhere(
    CapRights rights, std::span<const memory::PhysicalAddress> frames,
    std::uint8_t order) noexcept {
  if (!has_rights(rights, CapRights::Write)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  if (frames.empty()) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  const std::size_t page_bytes = memory::PAGE_SIZE << order;
  const auto total_bytes = pages_to_bytes(frames.size(), page_bytes);
  if (!total_bytes) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  const utils::NakedGuard guard{m_lock};
  const auto iova = free_iova(*total_bytes, page_bytes);
  if (!iova) [[unlikely]] {
    return iova;
  }

  auto mapping = hold(*iova, frames, order, memory::QuotaCharge{});
  if (!mapping) [[unlikely]] {
    return std::unexpected(mapping.error());
  }

  return install(std::move(*mapping), true).transform([&] { return *iova; });
}

std::expected<void, Error> DmaDomain::unmap(const CapRights rights,
                                            const std::uint64_t iova) noexcept {
  if (!has_rights(rights, CapRights::Write)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  const utils::NakedGuard guard{m_lock};
  for (std::size_t i = 0; i < m_mappings.size(); ++i) {
    Mapping& mapping = m_mappings[i];
    if (mapping.iova != iova) {
      continue;
    }

    hw::iommu::unmap(*m_domain, mapping.iova, mapping.bytes);
    release(mapping);
    if (i + 1 != m_mappings.size()) {
      mapping = std::move(m_mappings[m_mappings.size() - 1]);
    }

    m_mappings.pop_back();
    return {};
  }

  return std::unexpected(Error::NotFound);
}

std::expected<void, Error> DmaDomain::flush(const CapRights rights) const noexcept {
  if (!has_rights(rights, CapRights::Write)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  hw::iommu::flush(*m_domain);
  return {};
}

std::expected<CapRef<DmaDomain>, Error> IommuControl::create_domain(CapRights rights,
                                                                    memory::Quota* quota,
                                                                    bool first_stage) noexcept {
  if (!has_rights(rights, CapRights::Manage)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  const auto domain = hw::iommu::create_domain(first_stage);
  if (!domain) [[unlikely]] {
    return std::unexpected(domain.error());
  }

  auto made = DmaDomain::create_charged(quota, *domain);
  if (!made) [[unlikely]] {
    hw::iommu::destroy_domain(*domain);
  }

  return made;
}

std::expected<void, Error> IommuControl::attach(CapRights rights, const DmaDomain& domain,
                                                CapRights domain_rights, hw::iommu::Source function,
                                                const hw::iommu::AttachOptions& options) noexcept {
  if (!has_rights(rights, CapRights::Manage) || !has_rights(domain_rights, CapRights::Manage))
      [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  return hw::iommu::attach(domain.domain(), function, options);
}

std::expected<void, Error> IommuControl::detach(CapRights rights, const DmaDomain& domain,
                                                CapRights domain_rights, hw::iommu::Source function,
                                                std::uint32_t pasid) noexcept {
  if (!has_rights(rights, CapRights::Manage) || !has_rights(domain_rights, CapRights::Manage))
      [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  return hw::iommu::detach(domain.domain(), function, pasid);
}
}  // namespace kernel::core::ipc
