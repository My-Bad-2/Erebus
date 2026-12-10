#include "bench.hpp"

#include <array>
#include <atomic>
#include <cstdint>

#include "core/cspace.hpp"
#include "core/ipc/endpoint.hpp"
#include "core/ipc/notification.hpp"
#include "core/ipc/object_cap.hpp"
#include "hal/iommu/iommu.hpp"
#include "ktest.hpp"
#include "memory/heap.hpp"
#include "memory/pmm.hpp"
#include "memory/vmm/vma/vma.hpp"
#include "sched/eevdf.hpp"
#include "sched/fpu_guard.hpp"
#include "sched/scheduler.hpp"
#include "sched/support.hpp"
#include "utils/lock.hpp"

namespace kernel::testing {
namespace {
namespace bench = ktest::bench;
namespace ipc = core::ipc;
namespace pmm = memory::pmm;
namespace heap = memory::heap;
namespace iommu = hw::iommu;
using memory::PhysicalAddress;
using memory::VirtualAddress;
using memory::vmm::AccessFlags;

utils::QSpinlock g_bench_qspin;
std::uint64_t g_bench_qspin_val = 0;
}  // namespace

KTEST(BenchKernel, locks_and_counters) {
  utils::QSpinlock lock;
  hw::percpu::preempt_disable();
  bench::report("kern.qspinlock_uncontended", 64, 4096, [&] {
    lock.lock();
    g_bench_qspin_val++;
    lock.unlock();
    bench::do_not_optimize(g_bench_qspin_val);
  });
  hw::percpu::preempt_enable();

  utils::RWLock rw;
  bench::report("kern.rwlock_read_uncontended", 64, 4096, [&] {
    rw.read_lock();
    bench::clobber_memory();
    rw.read_unlock();
  });
  bench::report("kern.rwlock_write_uncontended", 64, 4096, [&] {
    rw.write_lock();
    g_bench_qspin_val++;
    rw.write_unlock();
  });
}

KTEST_ALL_CPUS(BenchKernel, qspinlock_contended, cpu) {
  sync_cpus();
  hw::percpu::preempt_disable();
  const std::uint64_t start = bench::rdtsc_ordered();
  for (std::uint32_t i = 0; i < 2000; ++i) {
    g_bench_qspin.lock();
    g_bench_qspin_val++;
    g_bench_qspin.unlock();
  }
  const std::uint64_t end = bench::rdtsc_ordered();
  hw::percpu::preempt_enable();
  sync_cpus();
  if (cpu == 0) {
    const std::uint64_t cyc10 = ((end - start) * 10 + 1000) / 2000;
    ktest::detail::print("bench {:<40} {}.{} cyc/op (2000 iters, {} cpus)\n",
                         "kern.qspinlock_contended", cyc10 / 10, cyc10 % 10, cpu_count());
  }
}

KTEST(BenchKernel, pmm_and_slab) {
  bench::report("kern.pmm_alloc_free_o0", 16, 512, [] {
    auto p = pmm::alloc_pages(pmm::PageMobility::Unmovable, 0);
    if (p) {
      pmm::free_pages(*p, 0);
    }
    bench::do_not_optimize(p);
  });

  bench::report("kern.pmm_alloc_free_o4", 8, 256, [] {
    auto p = pmm::alloc_pages(pmm::PageMobility::Unmovable, 4);
    if (p) {
      pmm::free_pages(*p, 4);
    }
    bench::do_not_optimize(p);
  });

  std::array<PhysicalAddress, 16> bulk{};
  bench::report("kern.pmm_bulk16_alloc_free", 8, 128, [&] {
    std::size_t n = pmm::alloc_pages_bulk(pmm::PageMobility::Unmovable, 0, bulk);
    if (n != 0) {
      pmm::free_pages_bulk(std::span{bulk.data(), n}, 0);
    }
    bench::do_not_optimize(n);
  });

  bench::report("kern.slub_kmalloc_kfree_64", 64, 2048, [] {
    void* p = heap::kmalloc(64);
    bench::do_not_optimize(p);
    heap::kfree(p);
  });

  bench::report("kern.slub_kmalloc_kfree_256", 64, 2048, [] {
    void* p = heap::kmalloc(256);
    bench::do_not_optimize(p);
    heap::kfree(p);
  });

  auto cache = heap::KmemCache::create(128, 16);
  KREQUIRE(cache.has_value());
  bench::report("kern.slub_kmemcache_128", 64, 2048, [&] {
    auto p = (*cache)->alloc();
    if (p) {
      (*cache)->free(*p);
    }
    bench::do_not_optimize(p);
  });
}

KTEST(BenchKernel, vmm_pagemap_and_iommu) {
  constexpr auto RW = AccessFlags::Read | AccessFlags::Write;
  auto* ks = memory::vmm::kernel_space();
  auto va = ks->alloc(memory::PAGE_SIZE * 16, RW | AccessFlags::Populate);
  KREQUIRE(va.has_value());
  memory::vmm::PageMap& pm = ks->pagemap();

  bench::report("kern.vmm_translate_4k", 32, 1024, [&] {
    auto r = pm.translate(*va);
    bench::do_not_optimize(r);
  });

  bench::report("kern.vmm_protect_4k_roundtrip", 8, 128, [&] {
    (void)ks->protect(*va, memory::PAGE_SIZE, AccessFlags::Read);
    (void)ks->protect(*va, memory::PAGE_SIZE, RW);
  });

  (void)ks->free(*va);

  bench::report("kern.vmm_alloc_free_16p_populate", 4, 32, [&] {
    auto b = ks->alloc(memory::PAGE_SIZE * 16, RW | AccessFlags::Populate);
    if (b) {
      (void)ks->free(*b);
    }
  });

  const auto st = iommu::status();
  if (st.dma_remapping) {
    auto dom = iommu::create_domain(false);
    KREQUIRE(dom.has_value());
    std::array<PhysicalAddress, 16> frames{};
    const std::size_t got = pmm::alloc_pages_bulk(pmm::PageMobility::Unmovable, 0, frames);
    KREQUIRE_EQ(got, 16u);

    constexpr std::uint64_t IOVA = 0x200000;
    bench::report("kern.iommu_map_unmap_flush_4k", 4, 64, [&] {
      (void)iommu::map(**dom, IOVA, frames[0], memory::PAGE_SIZE, memory::vmm::IoAccess::ReadWrite);
      iommu::unmap(**dom, IOVA, memory::PAGE_SIZE);
      iommu::flush(**dom, IOVA, memory::PAGE_SIZE);
    });

    bench::report("kern.iommu_map_unmap_flush_64k", 2, 16, [&] {
      for (std::size_t i = 0; i < 16; ++i) {
        (void)iommu::map(**dom, IOVA + i * memory::PAGE_SIZE, frames[i], memory::PAGE_SIZE,
                         memory::vmm::IoAccess::ReadWrite);
      }
      iommu::unmap(**dom, IOVA, 16 * memory::PAGE_SIZE);
      iommu::flush(**dom, IOVA, 16 * memory::PAGE_SIZE);
    });

    pmm::free_pages_bulk(frames, 0);
    iommu::destroy_domain(*dom);
  }
}

KTEST(BenchKernel, eevdf_cspace_notification_and_ipc_switch) {
  sched::EevdfQueue q;
  std::array<sched::Entity, 32> entities{};
  for (auto& e : entities) {
    q.enqueue(e);
  }
  bench::report("kern.eevdf_32_pick_charge_cycle", 32, 512, [&] {
    if (sched::Entity* next = q.pick()) {
      if (q.current() != next) {
        if (q.current() != nullptr) {
          q.requeue_current();
        }
        q.set_current(*next);
      }
      (void)q.charge(250'000);
    }
  });
  if (q.current() != nullptr) {
    q.retire_current();
  }
  for (auto& e : entities) {
    if (e.is_queued()) {
      q.dequeue(e);
    }
  }

  auto cs = ipc::CSpace::create();
  auto ep = ipc::Endpoint::create();
  auto notif = ipc::Notification::create();
  KREQUIRE(cs && ep && notif);
  auto orig_id = (*cs)->insert(**ep, ipc::CapRights::All);
  KREQUIRE(orig_id.has_value());
  auto derived_id = (*cs)->mint(*orig_id, **cs, ipc::CapRights::ClientCall, 0x42);
  KREQUIRE(derived_id.has_value());

  bench::report("kern.cspace_lookup_original", 64, 4096, [&] {
    const utils::rcu::ReadGuard rcu;
    auto entry = (*cs)->lookup(*orig_id, rcu);
    bench::do_not_optimize(entry);
  });
  bench::report("kern.cspace_lookup_derived", 64, 4096, [&] {
    const utils::rcu::ReadGuard rcu;
    auto entry = (*cs)->lookup(*derived_id, rcu);
    bench::do_not_optimize(entry);
  });
  bench::report("kern.notification_signal_unbound", 64, 2048, [&] { (*notif)->signal(0x1); });

  struct PingPong {
    ipc::Endpoint* ep;
    std::atomic<bool> stop{false};
    bool use_fpu{false};
  } pp{.ep = ep->get(), .use_fpu = false};

  auto server_fn = [](void* raw) noexcept {
    auto& state = *static_cast<PingPong*>(raw);
    ipc::ThreadIpcContext ctx{};
    if (state.use_fpu) {
      (void)sched::current()->enable_fpu_context();
    }
    ipc::Message req{};
    ipc::Message ack{0x77, 1};
    if (!state.ep->recv(ctx, req, ipc::CapRights::Read)) {
      return;
    }
    while (!state.stop.load(std::memory_order_acquire)) {
      if (state.use_fpu) {
        utils::NullLock nl{};
        utils::FpuGuard fpu{nl};
        bench::clobber_memory();
      }
      if (!state.ep->reply_recv(ctx, ack, req, ipc::CapRights::Read)) {
        break;
      }
    }
    if (ctx.has_caller()) {
      (void)ipc::Endpoint::reply(ctx, ack);
    }
  };

  auto th = ipc::ThreadCap::create_kernel_thread("bench-ipc", server_fn, &pp, cs->get());
  KREQUIRE(th.has_value());
  ipc::ThreadIpcContext client_ctx{};
  ipc::Message req{0x10, 42};
  ipc::Message ans{};
  bench::report("kern.ipc_call_reply_recv", 16, 256,
                [&] { (void)(*ep)->call(client_ctx, req, ans, 0, ipc::CapRights::Write); });
  pp.stop.store(true, std::memory_order_release);
  (void)(*ep)->call(client_ctx, req, ans, 0, ipc::CapRights::Write);
  KEXPECT(support::wait_for([&] { return !(*th)->is_alive(); }));

  pp.stop.store(false, std::memory_order_relaxed);
  pp.use_fpu = true;
  auto fpu_th = ipc::ThreadCap::create_kernel_thread("bench-fpu", server_fn, &pp, cs->get());
  KREQUIRE(fpu_th.has_value());
  (void)sched::current()->enable_fpu_context();
  bench::report("kern.ipc_call_fpu_switch", 8, 128, [&] {
    {
      utils::NullLock nl{};
      utils::FpuGuard fpu{nl};
      bench::clobber_memory();
    }
    (void)(*ep)->call(client_ctx, req, ans, 0, ipc::CapRights::Write);
  });
  pp.stop.store(true, std::memory_order_release);
  (void)(*ep)->call(client_ctx, req, ans, 0, ipc::CapRights::Write);
  KEXPECT(support::wait_for([&] { return !(*fpu_th)->is_alive(); }));
}
}  // namespace kernel::testing
