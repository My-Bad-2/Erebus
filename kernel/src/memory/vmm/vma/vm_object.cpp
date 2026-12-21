module;

#include <macros/assert.hpp>

module erebus.kernel;

import :base;
import erebus.libc;
import std;
import :hal_core;
import :hal_cpu_io;
import :hal_drivers;
import :hal_patch_irq;
import :heap_rcu;
import :pagemap_detail;
import :percpu;
import :pmm;
import :sched_core;
import :sched_sync;
import :thread;
import :vm;
import :vma;

namespace kernel::memory::vmm {
namespace {
using Guard = utils::PreemptGuard<utils::QSpinlock>;

// Lists threaded through VMArea::next_mapping / prev_mapping.
void link_mapping(VMArea*& head, VMArea* vma) noexcept {
  vma->prev_mapping = nullptr;
  vma->next_mapping = head;
  if (head != nullptr) {
    head->prev_mapping = vma;
  }

  head = vma;
}

void unlink_mapping(VMArea*& head, VMArea* vma) noexcept {
  if (vma->prev_mapping != nullptr) {
    vma->prev_mapping->next_mapping = vma->next_mapping;
  } else {
    KASSERT(head == vma);
    head = vma->next_mapping;
  }

  if (vma->next_mapping != nullptr) {
    vma->next_mapping->prev_mapping = vma->prev_mapping;
  }

  vma->next_mapping = vma->prev_mapping = nullptr;
}
}  // namespace

VMObject::VMObject(VMAType type, PageSize page_size, std::size_t max_pages,
                   pmm::PageMobility mobility) noexcept
    : m_type(type), m_page_size(page_size), m_mobility(mobility), m_max_pages(max_pages) {}

// The pages, the parent and the charge went in release(); the rest is the page map's memory.
VMObject::~VMObject() noexcept = default;

void VMObject::initialize_cache() noexcept {
  auto res = heap::KmemCache::create(sizeof(VMObject), alignof(VMObject));
  if (!res) {
    utils::logger::fatal("Unable to allocate the VMObject cache!\n");
  }

  s_cache = *res;
}

VMObject* VMObject::create(VMAType type, PageSize page_size, std::size_t max_pages,
                           pmm::PageMobility mobility) noexcept {
  auto mem = s_cache->alloc();
  if (!mem) [[unlikely]] {
    return nullptr;
  }

  return new (*mem) VMObject(type, page_size, max_pages, mobility);
}

void VMObject::drop_ref() noexcept {
  if (m_refs.drop_ref()) {
    release();
  }
}

void VMObject::release() noexcept {
  // Walk shadow ancestors iteratively so deep fork chains cannot overflow the 16 KiB kernel stack.
  for (VMObject* curr = this; curr != nullptr;) {
    // Every VMA and every shadow held a reference, and a page on its way to another frame holds
    // one for the move, so nothing can find the object through them any more.
    KASSERT(curr->m_mappings == nullptr && curr->m_children == nullptr);

    std::uint8_t order = curr->page_order();
    curr->m_pages.for_each([order](std::uint64_t, const PhysToken* token) {
      KASSERT(token != migrating());
      PhysicalAddress page = unpack(token);
      pmm::phys_to_page(page)->clear_object();
      pmm::free_pages(page, order);
    });

    curr->m_commit.reset();

    VMObject* parent = curr->m_shadow_parent;
    if (parent) {
      Guard guard{parent->m_lock};
      if (curr->m_prev_sibling != nullptr) {
        curr->m_prev_sibling->m_next_sibling = curr->m_next_sibling;
      } else {
        parent->m_children = curr->m_next_sibling;
      }

      if (curr->m_next_sibling != nullptr) {
        curr->m_next_sibling->m_prev_sibling = curr->m_prev_sibling;
      }
    }

    // Code that found the object through one of its frames, in a read section, may still be about
    // to look at its reference count; the memory stays until it cannot be.
    utils::rcu::call_after_grace_period(
        [](void* arg) noexcept {
          auto* object = static_cast<VMObject*>(arg);
          object->~VMObject();
          s_cache->free(object);
        },
        curr);

    curr = (parent && parent->m_refs.drop_ref()) ? parent : nullptr;
  }
}

void VMObject::expand_max_pages(std::size_t new_max_pages) noexcept {
  std::size_t current = m_max_pages.load(std::memory_order_relaxed);
  while (current < new_max_pages) {
    if (m_max_pages.compare_exchange_weak(current, new_max_pages, std::memory_order_release,
                                          std::memory_order_relaxed)) {
      break;
    }
  }
}

std::uint8_t VMObject::page_order() const noexcept { return get_page_order(m_page_size); }

VMObject::Slot VMObject::lookup_local(std::size_t page_offset) const noexcept {
  const PhysToken* token = m_pages.lookup(page_offset);
  if (token == nullptr) {
    return Slot{.state = Slot::State::Absent, .page = {}};
  }

  if (token == migrating()) {
    return Slot{.state = Slot::State::Migrating, .page = {}};
  }

  return Slot{.state = Slot::State::Present, .page = unpack(token)};
}

VMObject::Slot VMObject::lookup_inherited(std::size_t page_offset) const noexcept {
  for (const VMObject* obj = m_shadow_parent; obj; obj = obj->m_shadow_parent) {
    if (Slot slot = obj->lookup_local(page_offset); slot.state != Slot::State::Absent) {
      return slot;
    }
  }

  return Slot{.state = Slot::State::Absent, .page = {}};
}

std::expected<PhysicalAddress, Error> VMObject::install(std::size_t page_offset,
                                                        PhysicalAddress page) noexcept {
  pmm::phys_to_page(page)->set_object(this, page_offset);
  if (m_pages.insert(page_offset, pack(page))) [[likely]] {
    return page;
  }

  pmm::phys_to_page(page)->clear_object();
  pmm::free_pages(page, page_order());

  // Either a fault on another CPU installed this offset first, and its page wins, or the map
  // itself could not grow.
  switch (Slot slot = lookup_local(page_offset); slot.state) {
    case Slot::State::Present:
      return slot.page;
    case Slot::State::Migrating:
      return std::unexpected(Error::WouldBlock);
    case Slot::State::Absent:
      break;
  }

  return std::unexpected(Error::OutOfMemory);
}

VMObject* VMObject::create_shadow_clone() noexcept {
  VMObject* clone =
      create(m_type, m_page_size, m_max_pages.load(std::memory_order_relaxed), m_mobility);
  if (!clone) [[unlikely]] {
    return nullptr;
  }

  add_ref();
  clone->m_shadow_parent = this;

  Guard guard{m_lock};
  clone->m_next_sibling = m_children;
  if (m_children != nullptr) {
    m_children->m_prev_sibling = clone;
  }

  m_children = clone;
  return clone;
}

std::expected<PhysicalAddress, Error> VMObject::get_page(std::size_t page_offset) noexcept {
  if (page_offset >= m_max_pages.load(std::memory_order_acquire)) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  // The chain is only walked for a page this object does not have.
  Slot slot = lookup_local(page_offset);
  if (slot.state == Slot::State::Absent) {
    slot = lookup_inherited(page_offset);
  }

  if (slot.state == Slot::State::Present) [[likely]] {
    return slot.page;
  }

  if (slot.state == Slot::State::Migrating) [[unlikely]] {
    return std::unexpected(Error::WouldBlock);
  }

  // Memory nobody wrote yet is zeroes, private or shared. Files and devices have pages of their
  // own, which nothing fills in yet.
  if (m_type != VMAType::Anonymous && m_type != VMAType::SharedIPC) {
    return std::unexpected(Error::NotImplemented);
  }

  auto phys_res = pmm::alloc_pages_zeroed(m_mobility, page_order());
  if (!phys_res) [[unlikely]] {
    return std::unexpected(Error::OutOfMemory);
  }

  return install(page_offset, *phys_res);
}

std::expected<PhysicalAddress, Error> VMObject::resolve_cow_fault(
    std::size_t page_offset) noexcept {
  if (page_offset >= m_max_pages.load(std::memory_order_acquire)) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  // Already copied (or first touched by a read in this very object): nothing is shared.
  if (Slot local = lookup_local(page_offset); local.state != Slot::State::Absent) {
    if (local.state == Slot::State::Migrating) [[unlikely]] {
      return std::unexpected(Error::WouldBlock);
    }

    return local.page;
  }

  Slot source = lookup_inherited(page_offset);
  if (source.state == Slot::State::Migrating) [[unlikely]] {
    return std::unexpected(Error::WouldBlock);
  }

  auto new_phys = pmm::alloc_pages(m_mobility, page_order());
  if (!new_phys) [[unlikely]] {
    return std::unexpected(Error::OutOfMemory);
  }

  // The ancestor's page cannot move away while this reads it: the caller is in a read section,
  // which a move waits out before it copies the page and lets the old frame go.
  void* dest = DirectMap::phys_to_virt(*new_phys).as<void>();
  std::size_t bytes = get_page_bytes(m_page_size);
  if (source.state == Slot::State::Present) {
    std::memcpy(dest, DirectMap::phys_to_virt(source.page).as<void>(), bytes);
  } else {
    std::memset(dest, 0, bytes);
  }

  return install(page_offset, *new_phys);
}

void VMObject::pin() noexcept {
  // Under the lock: a move checks for a pin under it before it puts its marker in a slot, so it
  // either sees this one or is on its way already.
  Guard guard{m_lock};
  m_pinned.store(true, std::memory_order_release);
}

void VMObject::attach(VMArea* vma) noexcept {
  Guard guard{m_lock};
  link_mapping(m_mappings, vma);
}

void VMObject::detach(VMArea* vma) noexcept {
  Guard guard{m_lock};
  unlink_mapping(m_mappings, vma);
}

void VMObject::move_mapping(VMArea* vma, VirtualAddress start, VirtualAddress end,
                            std::size_t object_offset) const noexcept {
  Guard guard{m_lock};
  vma->start = start;
  vma->end = end;
  vma->object_offset = object_offset;
}

void VMObject::split_mapping(VMArea* lower, VMArea* upper, VirtualAddress split_point) noexcept {
  Guard guard{m_lock};
  lower->end = split_point;
  link_mapping(m_mappings, upper);
}

void VMObject::hand_mapping_to_shadow(VMArea* vma, VMObject* shadow) noexcept {
  KASSERT(shadow->m_shadow_parent == this);

  // Parent before shadow, the order a walker takes them in too, one at a time.
  Guard parent_guard{m_lock};
  Guard shadow_guard{shadow->m_lock};
  unlink_mapping(m_mappings, vma);
  link_mapping(shadow->m_mappings, vma);
  vma->vm_object = shadow;
}
}  // namespace kernel::memory::vmm
