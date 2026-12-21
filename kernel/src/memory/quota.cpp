module;

#include <macros/assert.hpp>

module erebus.kernel;

import :base;
import :hal_cpu_io;
import :hal_patch_irq;
import :hal_core;
import :hal_drivers;
import :vm;
import :thread;
import :percpu;
import :pagemap_detail;
import :sched_core;
import :sched_sync;
import :heap_rcu;
import :pmm;
import :vma;
import :proc;
import :devices;
import :ipc_core;
import :ipc_objects;
import std;

namespace kernel::memory {
namespace {
Quota* g_root = nullptr;
}  // namespace

Quota* Quota::create(std::size_t limit, Quota* parent) noexcept {
  void* memory = heap::kmalloc(sizeof(Quota), alignof(Quota));
  if (memory == nullptr) [[unlikely]] {
    return nullptr;
  }

  if (parent != nullptr) {
    parent->retain();
  }

  return std::construct_at(static_cast<Quota*>(memory), limit, parent);
}

void Quota::initialize_root() noexcept {
  KASSERT(g_root == nullptr);
  std::size_t total = pmm::total_bytes();
  g_root = create(root_limit_for(total));
  if (g_root == nullptr) {
    utils::logger::fatal("Quota: no memory for the root quota\n");
  }

  utils::logger::info("Quota: user memory may take {} MiB of {} MiB, one tree {} MiB\n",
                      g_root->limit() >> 20, total >> 20, tree_limit_for(total) >> 20);
}

Quota* Quota::root() noexcept { return g_root; }
Quota* Quota::create_tree() noexcept { return create(tree_limit_for(pmm::total_bytes()), g_root); }

void Quota::release() noexcept {
  for (auto curr = this; curr != nullptr;) {
    if (curr->m_refs.fetch_sub(1, std::memory_order_acq_rel) != 1) {
      return;
    }

    KASSERT(curr->m_used.load(std::memory_order_relaxed) == 0);
    Quota* parent = curr->m_parent;
    std::destroy_at(curr);
    heap::kfree(curr);
    curr = parent;
  }
}

bool Quota::charge_here(std::size_t bytes) noexcept {
  std::size_t used = m_used.load(std::memory_order_relaxed);
  do {
    if (bytes > m_limit - used) [[unlikely]] {
      return false;
    }
  } while (!m_used.compare_exchange_weak(used, used + bytes, std::memory_order_relaxed));

  return true;
}

void Quota::uncharge_here(std::size_t bytes) noexcept {
  std::size_t used = m_used.fetch_sub(bytes, std::memory_order_relaxed);
  KASSERT(used >= bytes);
}

std::expected<void, Error> Quota::charge(std::size_t bytes) noexcept {
  if (bytes == 0) {
    return {};
  }

  for (auto* level = this; level != nullptr; level = level->m_parent) {
    if (!level->charge_here(bytes)) [[unlikely]] {
      for (auto* below = this; below != level; below = below->m_parent) {
        below->uncharge_here(bytes);
      }

      return std::unexpected(Error::QuotaExceeded);
    }
  }

  return {};
}

void Quota::uncharge(std::size_t bytes) noexcept {
  if (bytes == 0) {
    return;
  }

  for (Quota* level = this; level != nullptr; level = level->m_parent) {
    level->uncharge_here(bytes);
  }
}

std::expected<QuotaCharge, Error> QuotaCharge::take(Quota* quota, std::size_t bytes) noexcept {
  QuotaCharge charge;
  if (quota == nullptr) {
    return charge;
  }

  if (bytes == 0) {
    charge.m_quota = QuotaRef::share(quota);
    return charge;
  }

  auto charged = quota->charge(bytes);
  if (!charged) [[unlikely]] {
    return std::unexpected(charged.error());
  }

  charge.m_quota = QuotaRef::share(quota);
  charge.m_bytes.store(bytes, std::memory_order_relaxed);
  return charge;
}

std::expected<void, Error> QuotaCharge::grow(std::size_t bytes) noexcept {
  if (bytes == 0) {
    return {};
  }

  Quota* quota = m_quota.get();
  if (quota == nullptr) {
    return {};
  }

  auto charged = quota->charge(bytes);
  if (!charged) [[unlikely]] {
    return charged;
  }

  m_bytes.fetch_add(bytes, std::memory_order_relaxed);
  return {};
}

void QuotaCharge::shrink(std::size_t bytes) noexcept {
  if (bytes == 0) {
    return;
  }

  if (Quota* quota = m_quota.get()) {
    std::size_t had = m_bytes.fetch_sub(bytes, std::memory_order_relaxed);
    KASSERT(had >= bytes);
    quota->uncharge(bytes);
  }
}

void QuotaCharge::reset() noexcept {
  if (Quota* quota = m_quota.get()) {
    if (std::size_t had = m_bytes.exchange(0, std::memory_order_relaxed); had != 0) {
      quota->uncharge(had);
    }

    m_quota.reset();
  }
}
}  // namespace kernel::memory
