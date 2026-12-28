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
import :priv_driver_caps;
import :proc;
import :sched_core;
import :sched_sync;
import :thread;
import :vm;
import :vma;

namespace kernel::core::ipc {
SharedVmObject::SharedVmObject(memory::vmm::VMObject* object, std::size_t first_page,
                               std::size_t pages, bool is_slice) noexcept
    : m_object(object), m_first_page(first_page), m_pages(pages), m_is_slice(is_slice) {}

SharedVmObject::~SharedVmObject() noexcept { m_object->drop_ref(); }

std::expected<CapRef<SharedVmObject>, Error> SharedVmObject::create(std::size_t size,
                                                                    memory::vmm::PageSize page_size,
                                                                    memory::Quota* quota) noexcept {
  std::size_t page_bytes = memory::vmm::get_page_bytes(page_size);
  if (size == 0 || size > ~0ul - page_bytes) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  // Charge before allocation so an over-quota process cannot transiently hold memory.
  std::size_t pages = klib::maths::align_up(size, page_bytes) / page_bytes;
  std::size_t committed = pages * page_bytes;
  if (committed > ~0ul - sizeof(memory::vmm::VMObject)) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  auto commit = memory::QuotaCharge::take(quota, sizeof(memory::vmm::VMObject) + committed);
  if (!commit) [[unlikely]] {
    return std::unexpected(commit.error());
  }

  auto* object = memory::vmm::VMObject::create(memory::vmm::VMAType::SharedIPC, page_size, pages);
  if (object == nullptr) [[unlikely]] {
    return std::unexpected(Error::OutOfMemory);
  }

  object->adopt_commit(std::move(*commit));

  auto shared = create_charged(quota, object, 0, pages, false);
  if (!shared) [[unlikely]] {
    object->drop_ref();
  }

  return shared;
}

std::expected<CapRef<SharedVmObject>, Error> SharedVmObject::wrap(memory::vmm::VMObject& object,
                                                                  std::size_t first_page,
                                                                  std::size_t pages) noexcept {
  if (pages == 0 || first_page > ~0ul - pages) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  object.add_ref();
  auto shared = TypedCapObject::create(&object, first_page, pages, false);
  if (!shared) [[unlikely]] {
    object.drop_ref();
  }

  return shared;
}

std::expected<CapRef<SharedVmObject>, Error> SharedVmObject::derive(
    CapRights rights, std::size_t first_page, std::size_t pages,
    memory::Quota* quota) const noexcept {
  if (!has_rights(rights, CapRights::Mint)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  std::size_t window = this->pages();
  if (pages == 0 || first_page >= window || pages > window - first_page) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  m_object->add_ref();
  auto slice =
      TypedCapObject::create_charged(quota, m_object, m_first_page + first_page, pages, true);
  if (!slice) [[unlikely]] {
    m_object->drop_ref();
  }

  return slice;
}

std::expected<void, Error> SharedVmObject::resize(CapRights rights, std::size_t pages) noexcept {
  if (!has_rights(rights, CapRights::Write | CapRights::Manage)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  if (m_is_slice) [[unlikely]] {
    return std::unexpected(Error::InvalidState);
  }

  if (m_first_page > ~0ul - pages) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  std::size_t page_bytes = memory::vmm::get_page_bytes(m_object->page_size());
  std::size_t current = m_pages.load(std::memory_order_acquire);
  while (true) {
    if (pages <= current) [[unlikely]] {
      return std::unexpected(Error::InvalidArgument);
    }

    std::size_t added = pages - current;
    if (added > ~0ul / page_bytes) [[unlikely]] {
      return std::unexpected(Error::InvalidArgument);
    }

    if (auto charged = m_object->commit_more(added * page_bytes); !charged) [[unlikely]] {
      return charged;
    }

    m_object->expand_max_pages(m_first_page + pages);
    if (m_pages.compare_exchange_strong(current, pages, std::memory_order_acq_rel,
                                        std::memory_order_acquire)) {
      return {};
    }

    m_object->commit_less(added * page_bytes);
  }
}

std::expected<void, Error> SharedVmObject::unmap_range(CapRights rights, std::size_t first_page,
                                                       std::size_t pages,
                                                       bool discard_pages) noexcept {
  if (!has_rights(rights, CapRights::Write | CapRights::Manage)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  std::size_t window = this->pages();
  if (first_page > window) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  std::size_t count = pages == 0 ? window - first_page : pages;
  if (count > window - first_page) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  if (count == 0) {
    return {};
  }

  if (m_first_page > ~std::size_t{0} - first_page) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  return memory::vmm::rmap::unmap_object_range(m_object, m_first_page + first_page, count,
                                               discard_pages);
}

std::expected<memory::VirtualAddress, Error> SharedVmObject::map_into(
    memory::vmm::AddressSpace& space, CapRights rights, memory::vmm::AccessFlags access,
    std::size_t first_page, std::size_t pages, memory::VirtualAddress hint) const noexcept {
  using memory::vmm::AccessFlags;
  using memory::vmm::has_flag;

  // On x86-64 every present page is readable; require Read rights unconditionally when mapping.
  if (!has_rights(rights, CapRights::Read) ||
      (has_flag(access, AccessFlags::Write) && !has_rights(rights, CapRights::Write)) ||
      (has_flag(access, AccessFlags::Execute) && !has_rights(rights, CapRights::Execute)))
      [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  std::size_t window = this->pages();
  if (first_page >= window) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  std::size_t count = pages == 0 ? window - first_page : pages;
  if (count > window - first_page) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  std::size_t page_bytes = memory::vmm::get_page_bytes(m_object->page_size());
  auto bytes = pages_to_bytes(count, page_bytes);
  if (!bytes) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  return space.map_object(m_object, *bytes, m_first_page + first_page, access,
                          memory::vmm::CacheMode::WriteBack, m_object->page_size(),
                          memory::vmm::VMAType::SharedIPC, 0, hint);
}

std::expected<memory::PhysicalAddress, Error> SharedVmObject::translate(
    CapRights rights, std::size_t page) const noexcept {
  if (!has_rights(rights, CapRights::Read | CapRights::Manage)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  if (page >= pages()) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  m_object->pin();
  while (true) {
    auto found = m_object->get_page(m_first_page + page);
    if (found || found.error() != Error::WouldBlock) {
      return found;
    }

    hw::pause();
  }
}
}  // namespace kernel::core::ipc
