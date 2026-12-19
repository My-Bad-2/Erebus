#include "bench.hpp"

#include <atomic>
#include <containers/vector.hpp>
#include <cstdint>

#include "ktest.hpp"
#include "rt/heap.hpp"
#include "rt/sync.hpp"
#include "rt/thread.hpp"
#include "support.hpp"
#include "sys/syscalls.hpp"

namespace user::testing {
namespace {
namespace bench = ktest::bench;
rt::SpinLock g_user_spin;
rt::Mutex g_user_mutex;
std::uint64_t g_shared_val = 0;

struct IpcServerCtx {
  sys::CapId ep{sys::NULL_CAP};
  sys::CapId gift{sys::NULL_CAP};
  std::atomic<bool> stop{false};
  bool transfer_cap{false};
};

void ipc_echo_server(void* raw) noexcept {
  auto& ctx = *static_cast<IpcServerCtx*>(raw);
  auto msg = sys::ipc::recv(ctx.ep);
  if (!msg) {
    return;
  }

  sys::Message reply{0x99, 1, 2, 3, 4};
  while (!ctx.stop.load(std::memory_order_acquire)) {
    if (ctx.transfer_cap) {
      sys::IpcBuffer* buf = sys::ipc::default_buffer();
      for (std::uint8_t i = 0; i < buf->received_cap_count; ++i) {
        (void)sys::cap::remove(sys::NULL_CAP, buf->recv_caps[i]);
      }
      buf->send_caps[0] = {
          .src_cap = ctx.gift, .rights_mask = sys::CapRights::ReadWrite, .move = 0};
      reply.tag = sys::MsgTag::make(0x99, 0, 1);
      auto next = sys::ipc::reply_recv(ctx.ep, reply);
      if (!next) {
        break;
      }
    } else {
      auto next = sys::ipc::reply_recv(ctx.ep, reply);
      if (!next) {
        break;
      }
    }
  }
  (void)sys::ipc::reply(sys::Message{0x99});
}
}  // namespace

KTEST(BenchUser, syscalls_heap_and_sync) {
  bench::report("user.syscall_thread_id", 64, 2048, [] {
    auto id = sys::thread::id();
    bench::do_not_optimize(id);
  });

  bench::report("user.syscall_time_now", 64, 2048, [] {
    auto ns = sys::time::now();
    bench::do_not_optimize(ns);
  });

  bench::report("user.heap_new_del_48", 64, 2048, [] {
    void* p = rt::heap::alloc(48);
    bench::do_not_optimize(p);
    rt::heap::free(p);
  });

  bench::report("user.heap_new_del_64", 64, 2048, [] {
    void* p = rt::heap::alloc(64);
    bench::do_not_optimize(p);
    rt::heap::free(p);
  });

  bench::report("user.heap_aligned_alloc_64", 64, 2048, [] {
    void* p = rt::heap::alloc_aligned(64, 128);
    bench::do_not_optimize(p);
    rt::heap::free(p);
  });

  rt::SpinLock spin;
  bench::report("user.spinlock_uncontended", 64, 4096, [&] {
    spin.lock();
    g_shared_val++;
    bench::do_not_optimize(g_shared_val);
    spin.unlock();
  });

  rt::Mutex mtx;
  bench::report("user.mutex_uncontended", 64, 4096, [&] {
    mtx.lock();
    g_shared_val++;
    bench::do_not_optimize(g_shared_val);
    mtx.unlock();
  });

  rt::Semaphore sem{1};
  bench::report("user.semaphore_uncontended", 64, 4096, [&] {
    sem.acquire();
    sem.release();
  });
}

KTEST(BenchUser, ipc_round_trip) {
  auto ep = sys::cap::create_endpoint();
  auto gift = sys::cap::create_notification();
  KREQUIRE_OK(ep);
  KREQUIRE_OK(gift);

  IpcServerCtx ctx{.ep = *ep, .gift = *gift, .transfer_cap = false};
  auto srv = rt::Thread::spawn("bench-srv", ipc_echo_server, &ctx);
  KREQUIRE_OK(srv);

  sys::Message msg{0x42, 11, 22, 33, 44};
  bench::report("user.ipc_call_reply_recv_fast", 16, 256, [&] {
    auto r = sys::ipc::call(*ep, msg);
    bench::do_not_optimize(r);
  });
  ctx.stop.store(true, std::memory_order_release);
  (void)sys::ipc::call(*ep, msg);
  KEXPECT_OK(srv->join());

  ctx.stop.store(false, std::memory_order_relaxed);
  ctx.transfer_cap = true;
  auto srv2 = rt::Thread::spawn("bench-srv-cap", ipc_echo_server, &ctx);
  KREQUIRE_OK(srv2);
  bench::report("user.ipc_call_reply_recv_1cap", 8, 128, [&] {
    const sys::CapTransfer xfer{.src_cap = *gift, .rights_mask = sys::CapRights::ReadWrite};
    if (auto r = sys::ipc::call_extended(*ep, 0x42, {}, {&xfer, 1})) {
      sys::IpcBuffer* buf = sys::ipc::default_buffer();
      for (std::uint8_t i = 0; i < buf->received_cap_count; ++i) {
        (void)sys::cap::remove(sys::NULL_CAP, buf->recv_caps[i]);
      }
    }
  });
  ctx.stop.store(true, std::memory_order_release);
  (void)sys::ipc::call(*ep, msg);
  KEXPECT_OK(srv2->join());

  (void)sys::cap::remove(sys::NULL_CAP, *gift);
  (void)sys::cap::remove(sys::NULL_CAP, *ep);
}

KTEST_ALL_CPUS(BenchUser, sync_contended, thread) {
  sync_cpus();
  const std::uint64_t s0 = bench::rdtsc_ordered();
  for (std::uint32_t i = 0; i < 2000; ++i) {
    g_user_spin.lock();
    g_shared_val++;
    g_user_spin.unlock();
  }
  const std::uint64_t s1 = bench::rdtsc_ordered();
  sync_cpus();
  if (thread == 0) {
    const std::uint64_t cyc10 = ((s1 - s0) * 10 + 1000) / 2000;
    ktest::detail::print("bench {:<40} {}.{} cyc/op (2000 iters, {} threads)\n",
                         "user.spinlock_contended", cyc10 / 10, cyc10 % 10, cpu_count());
  }

  sync_cpus();
  const std::uint64_t m0 = bench::rdtsc_ordered();
  for (std::uint32_t i = 0; i < 2000; ++i) {
    g_user_mutex.lock();
    g_shared_val++;
    g_user_mutex.unlock();
  }
  const std::uint64_t m1 = bench::rdtsc_ordered();
  sync_cpus();
  if (thread == 0) {
    const std::uint64_t cyc10 = ((m1 - m0) * 10 + 1000) / 2000;
    ktest::detail::print("bench {:<40} {}.{} cyc/op (2000 iters, {} threads)\n",
                         "user.mutex_contended", cyc10 / 10, cyc10 % 10, cpu_count());
  }
}
}  // namespace user::testing
