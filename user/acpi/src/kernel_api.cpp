#include <uacpi/acpi.h>
#include <uacpi/kernel_api.h>
#include <uacpi/status.h>
#include <uacpi/tables.h>

#include <atomic>
#include <chrono.hpp>
#include <cstddef>
#include <cstdint>
#include <maths.hpp>
#include <new>
#include <string_view>
#include <utility>
#include <vector.hpp>

#include "acpi/osal.hpp"
#include "rt/heap.hpp"
#include "rt/log.hpp"
#include "rt/sync.hpp"
#include "rt/thread.hpp"
#include "sys/syscalls.hpp"

namespace user::acpi {
namespace {
namespace maths = ulib::maths;

using namespace ulib::literals;
constexpr std::size_t PAGE_SIZE = 4096;
constexpr std::uint64_t ONE_US = (1_us).to_ns();
constexpr std::uint64_t ONE_MS = (1_ms).to_ns();
constexpr std::uint16_t TIMEOUT_INFINITE = 0xFFFF;

// Error mapping
[[nodiscard]] constexpr uacpi_status map_error(const sys::Error err) noexcept {
  switch (err) {
    case sys::Error::Success:
      return UACPI_STATUS_OK;
    case sys::Error::OutOfMemory:
    case sys::Error::QuotaExceeded:
      return UACPI_STATUS_OUT_OF_MEMORY;
    case sys::Error::NotFound:
      return UACPI_STATUS_NOT_FOUND;
    case sys::Error::Timeout:
      return UACPI_STATUS_TIMEOUT;
    case sys::Error::AccessDenied:
    case sys::Error::SecurityViolation:
      return UACPI_STATUS_DENIED;
    case sys::Error::NotImplemented:
      return UACPI_STATUS_UNIMPLEMENTED;
    case sys::Error::InvalidArgument:
    case sys::Error::InvalidAlignment:
    case sys::Error::InvalidFlags:
    case sys::Error::OutOfBounds:
      return UACPI_STATUS_INVALID_ARGUMENT;
    default:
      return UACPI_STATUS_INTERNAL_ERROR;
  }
}

[[nodiscard]] std::uint64_t deadline_from_ms(const std::uint16_t timeout_ms) noexcept {
  const std::uint64_t now = sys::time::now();
  const std::uint64_t delta = static_cast<std::uint64_t>(timeout_ms) * ONE_MS;
  return ((~0ul - now) < delta) ? ~0ul : (now + delta);
}

// Counting semaphore using rt::SpinLock + notification bell so uACPI spinlock-held signal calls
// never block on a sleeping Mutex.
struct AcpiSemaphore {
  rt::SpinLock lock{};
  sys::CapId bell{sys::NULL_CAP};
  std::uint32_t units{0};
  std::uint32_t waiters{0};

  explicit AcpiSemaphore(std::uint32_t initial) noexcept : units(initial) {
    if (const auto cap = sys::cap::create_notification()) {
      bell = *cap;
    }
  }

  ~AcpiSemaphore() noexcept {
    if (!bell.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, bell);
      bell = sys::NULL_CAP;
    }
  }

  void signal() noexcept {
    bool wake = false;
    sys::CapId target = sys::NULL_CAP;
    {
      rt::LockGuard guard{lock};
      if (units < ~std::uint32_t{0}) {
        ++units;
      }

      if (waiters > 0 && !bell.is_null()) {
        wake = true;
        target = bell;
      }
    }

    if (wake) {
      (void)sys::ipc::signal(target);
    }
  }

  [[nodiscard]] uacpi_status wait(std::uint16_t timeout_ms) noexcept {
    const auto try_consume = [&]() noexcept -> bool {
      rt::LockGuard guard{lock};
      if (units > 0) {
        --units;

        if (units > 0 && waiters > 0 && !bell.is_null()) {
          (void)sys::ipc::signal(bell);
        }

        return true;
      }

      return false;
    };

    if (try_consume()) {
      return UACPI_STATUS_OK;
    }

    if (timeout_ms == 0) {
      return UACPI_STATUS_TIMEOUT;
    }

    if (timeout_ms == TIMEOUT_INFINITE) {
      while (true) {
        sys::CapId target = sys::NULL_CAP;
        {
          rt::LockGuard guard{lock};
          if (units > 0) {
            --units;

            if (units > 0 && waiters > 0 && !bell.is_null()) {
              (void)sys::ipc::signal(bell);
            }

            return UACPI_STATUS_OK;
          }

          ++waiters;
          target = bell;
        }

        if (!target.is_null()) {
          (void)sys::ipc::wait(target);
        } else {
          sys::thread::yield();
        }

        rt::LockGuard guard{lock};
        if (waiters > 0) {
          --waiters;
        }
      }
    }

    const std::uint64_t deadline = deadline_from_ms(timeout_ms);
    std::uint32_t spins = 0;
    while (true) {
      if (try_consume()) {
        return UACPI_STATUS_OK;
      }

      const std::uint64_t now = sys::time::now();
      if (now >= deadline) {
        return UACPI_STATUS_TIMEOUT;
      }

      if (spins < 8) {
        ++spins;
        sys::thread::yield();
      } else {
        const std::uint64_t remaining = deadline - now;
        (void)sys::time::sleep_for(remaining < ONE_MS ? remaining : ONE_MS);
      }
    }
  }
};

// Physical MMIO mapping tracker
struct MmioMapping {
  void* virt_base{nullptr};
  void* user_ptr{nullptr};
  std::size_t mapped_bytes{0};
  sys::CapId mmio_cap{sys::NULL_CAP};
};

// Deferred workqueue
struct WorkItem {
  WorkItem* next{nullptr};
  uacpi_work_handler handler{nullptr};
  uacpi_handle ctx{nullptr};
  bool queued{false};
};

class WorkQueue {
  rt::SpinLock m_lock{};
  sys::CapId m_work_bell{sys::NULL_CAP};
  sys::CapId m_idle_bell{sys::NULL_CAP};
  WorkItem* m_head{nullptr};
  WorkItem* m_tail{nullptr};
  std::size_t m_in_flight{0};
  std::size_t m_idle_waiters{0};
  bool m_stopping{false};
  rt::Thread m_thread{};

  void run() noexcept {
    while (true) {
      uacpi_work_handler handler = nullptr;
      uacpi_handle ctx = nullptr;
      {
        rt::LockGuard guard{m_lock};
        if (m_head != nullptr) {
          WorkItem* const item = m_head;
          m_head = item->next;
          if (m_head == nullptr) {
            m_tail = nullptr;
          }

          item->next = nullptr;
          item->queued = false;
          handler = item->handler;
          ctx = item->ctx;
          ++m_in_flight;
        } else if (m_stopping) {
          return;
        }
      }

      if (handler == nullptr) {
        if (!m_work_bell.is_null()) {
          (void)sys::ipc::wait(m_work_bell);
        } else {
          sys::thread::yield();
        }

        continue;
      }

      // Invoked after unlinking so the handler may safely reschedule or free the item.
      handler(ctx);

      bool now_idle = false;
      sys::CapId idle_bell = sys::NULL_CAP;
      {
        rt::LockGuard guard{m_lock};
        --m_in_flight;
        if (m_head == nullptr && m_in_flight == 0 && m_idle_waiters > 0 && !m_idle_bell.is_null()) {
          now_idle = true;
          idle_bell = m_idle_bell;
        }
      }

      if (now_idle) {
        (void)sys::ipc::signal(idle_bell);
      }
    }
  }

 public:
  [[nodiscard]] sys::Result<void> start() noexcept {
    if (const auto b = sys::cap::create_notification()) {
      m_work_bell = *b;
    }

    if (const auto b = sys::cap::create_notification()) {
      m_idle_bell = *b;
    }

    auto t = rt::Thread::spawn(
        "acpi-wq", [](void* raw) noexcept { static_cast<WorkQueue*>(raw)->run(); }, this);
    if (!t) [[unlikely]] {
      if (!m_work_bell.is_null()) {
        (void)sys::cap::remove(sys::NULL_CAP, m_work_bell);
        m_work_bell = sys::NULL_CAP;
      }

      if (!m_idle_bell.is_null()) {
        (void)sys::cap::remove(sys::NULL_CAP, m_idle_bell);
        m_idle_bell = sys::NULL_CAP;
      }

      return std::unexpected(t.error());
    }

    m_thread = std::move(*t);
    return {};
  }

  void schedule(WorkItem* item, uacpi_work_handler handler, uacpi_handle ctx) noexcept {
    if (item == nullptr || handler == nullptr) [[unlikely]] {
      return;
    }

    sys::CapId bell;
    {
      rt::LockGuard guard{m_lock};
      if (m_stopping || item->queued) [[unlikely]] {
        return;
      }

      item->next = nullptr;
      item->handler = handler;
      item->ctx = ctx;
      item->queued = true;

      if (m_tail != nullptr) {
        m_tail->next = item;
      } else {
        m_head = item;
      }

      m_tail = item;
      bell = m_work_bell;
    }

    if (!bell.is_null()) {
      (void)sys::ipc::signal(bell);
    }
  }

  [[nodiscard]] bool is_idle() noexcept {
    rt::LockGuard guard{m_lock};
    return m_head == nullptr && m_in_flight == 0;
  }

  void wait_for_completion() noexcept {
    while (true) {
      sys::CapId bell = sys::NULL_CAP;
      {
        rt::LockGuard guard{m_lock};
        if (m_head == nullptr && m_in_flight == 0) {
          if (m_idle_waiters > 0 && !m_idle_bell.is_null()) {
            (void)sys::ipc::signal(m_idle_bell);
          }

          return;
        }

        ++m_idle_waiters;
        bell = m_idle_bell;
      }

      if (!bell.is_null()) {
        (void)sys::ipc::wait(bell);
      } else {
        sys::thread::yield();
      }

      rt::LockGuard guard{m_lock};
      if (m_idle_waiters > 0) {
        --m_idle_waiters;
      }
    }
  }

  void stop() noexcept {
    sys::CapId bell;
    {
      rt::LockGuard guard{m_lock};
      m_stopping = true;
      bell = m_work_bell;
    }

    if (!bell.is_null()) {
      (void)sys::ipc::signal(bell);
    }

    if (m_thread.joinable()) {
      (void)m_thread.join();
    }

    if (!m_work_bell.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, m_work_bell);
      m_work_bell = sys::NULL_CAP;
    }

    if (!m_idle_bell.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, m_idle_bell);
      m_idle_bell = sys::NULL_CAP;
    }
  }
};

// SCI / GSI interrupt listener
struct IrqBinding {
  uacpi_u32 gsi{0};
  uacpi_interrupt_handler handler{nullptr};
  uacpi_handle ctx{nullptr};
  sys::CapId irq_cap{sys::NULL_CAP};
  sys::CapId notif_cap{sys::NULL_CAP};
  const std::atomic<std::uint32_t>* irq_disable_depth{nullptr};
  std::atomic<std::uint32_t>* active_irqs{nullptr};
  std::atomic<bool> stop{false};
  rt::Thread thread{};

  static void thread_entry(void* raw) noexcept {
    const auto* self = static_cast<IrqBinding*>(raw);
    while (!self->stop.load(std::memory_order_acquire)) {
      const auto bits = sys::ipc::wait(self->notif_cap);
      if (!bits || self->stop.load(std::memory_order_acquire)) {
        break;
      }

      while (self->irq_disable_depth != nullptr &&
             self->irq_disable_depth->load(std::memory_order_acquire) != 0 &&
             !self->stop.load(std::memory_order_acquire)) {
        sys::thread::yield();
      }

      if (self->stop.load(std::memory_order_acquire)) {
        break;
      }

      if (self->active_irqs != nullptr) {
        self->active_irqs->fetch_add(1, std::memory_order_acquire);
      }

      if (self->handler != nullptr) {
        (void)self->handler(self->ctx);
      }

      if (self->active_irqs != nullptr) {
        self->active_irqs->fetch_sub(1, std::memory_order_release);
      }

      (void)sys::dev::irq_ack(self->irq_cap);
    }
  }

  void teardown() noexcept {
    stop.store(true, std::memory_order_release);
    if (!notif_cap.is_null()) {
      (void)sys::ipc::signal(notif_cap);
    }

    if (thread.joinable()) {
      (void)thread.join();
    }

    if (!irq_cap.is_null()) {
      (void)sys::dev::irq_unbind(irq_cap);
      (void)sys::cap::remove(sys::NULL_CAP, irq_cap);
      irq_cap = sys::NULL_CAP;
    }

    if (!notif_cap.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, notif_cap);
      notif_cap = sys::NULL_CAP;
    }
  }
};

// Global OSAL state
struct OsalState {
  std::uint64_t rsdp_phys{0};
  sys::CapId device_memory{sys::NULL_CAP};
  sys::CapId io_port{sys::NULL_CAP};
  sys::CapId irq_control{sys::NULL_CAP};
  bool initialized{false};

  rt::Mutex mmio_lock{};
  ulib::Vector<MmioMapping> mappings{};

  rt::Mutex irq_lock{};
  ulib::Vector<IrqBinding*> irqs{};
  std::atomic<std::uint32_t> active_irqs{0};

  rt::Mutex pci_lock{};
  osal::PciOps pci_ops{};

  WorkQueue work_queue{};
  std::atomic<std::uint32_t> irq_disable_depth{0};
};

OsalState g_state{};

// Pack/unpack uacpi_pci_address directly into a non-zero uacpi_handle (zero heap allocs).
// Bit 63 is set so segment=0, bus=0, device=0, function=0 still yields a non-null handle.
constexpr std::uint64_t PCI_HANDLE_TAG = 1ul << 63;

[[nodiscard]] uacpi_handle pack_pci_handle(uacpi_pci_address addr) noexcept {
  const std::uintptr_t bits = PCI_HANDLE_TAG | (static_cast<std::uintptr_t>(addr.segment) << 16) |
                              (static_cast<std::uintptr_t>(addr.bus) << 8) |
                              (static_cast<std::uintptr_t>(addr.device & 0x1F) << 3) |
                              static_cast<std::uintptr_t>(addr.function & 0x7);
  return reinterpret_cast<uacpi_handle>(bits);
}

[[nodiscard]] bool unpack_pci_handle(uacpi_handle handle, uacpi_pci_address& out) noexcept {
  const auto bits = reinterpret_cast<std::uintptr_t>(handle);
  if ((bits & PCI_HANDLE_TAG) == 0) {
    return false;
  }

  out.segment = static_cast<uacpi_u16>((bits >> 16) & 0xFFFF);
  out.bus = static_cast<uacpi_u8>((bits >> 8) & 0xFF);
  out.device = static_cast<uacpi_u8>((bits >> 3) & 0x1F);
  out.function = static_cast<uacpi_u8>(bits & 0x7);
  return true;
}

struct ResolvedSci {
  std::uint32_t gsi{0};
  sys::GsiFlags flags{sys::GsiFlags::LevelActiveLow};
};

[[nodiscard]] ResolvedSci resolve_sci_gsi(std::uint32_t irq) noexcept {
  ResolvedSci resolved{.gsi = irq, .flags = sys::GsiFlags::LevelActiveLow};

  uacpi_table madt_tbl{};
  if (uacpi_table_find_by_signature(ACPI_MADT_SIGNATURE, &madt_tbl) != UACPI_STATUS_OK ||
      madt_tbl.hdr == nullptr) {
    return resolved;
  }

  struct IsoCtx {
    std::uint32_t irq;
    ResolvedSci out;
  } ctx{.irq = irq, .out = resolved};

  (void)uacpi_for_each_subtable(
      madt_tbl.hdr, sizeof(acpi_madt),
      [](uacpi_handle user, acpi_entry_hdr* hdr) noexcept -> uacpi_iteration_decision {
        if (hdr->type != ACPI_MADT_ENTRY_TYPE_INTERRUPT_SOURCE_OVERRIDE ||
            hdr->length < sizeof(acpi_madt_interrupt_source_override)) {
          return UACPI_ITERATION_DECISION_CONTINUE;
        }

        auto* c = static_cast<IsoCtx*>(user);
        const auto* iso = reinterpret_cast<const acpi_madt_interrupt_source_override*>(hdr);
        if (iso->bus == 0 && iso->source == c->irq) {
          c->out.gsi = iso->gsi;

          const bool edge = (iso->flags & ACPI_MADT_TRIGGERING_MASK) == ACPI_MADT_TRIGGERING_EDGE;
          const bool active_high =
              (iso->flags & ACPI_MADT_POLARITY_MASK) == ACPI_MADT_POLARITY_ACTIVE_HIGH;

          // ACPI SCI conforms to Level + Active-Low when flags are conforming (0b00).
          sys::GsiFlags f = sys::GsiFlags::EdgeActiveHigh;
          if (!edge) {
            f = f | sys::GsiFlags::Level;
          }

          if (!active_high) {
            f = f | sys::GsiFlags::ActiveLow;
          }

          c->out.flags = f;
          return UACPI_ITERATION_DECISION_BREAK;
        }

        return UACPI_ITERATION_DECISION_CONTINUE;
      },
      &ctx);

  (void)uacpi_table_unref(&madt_tbl);
  return ctx.out;
}

template <sys::dev::IoPortWidth T>
[[nodiscard]] uacpi_status io_read_impl(uacpi_handle handle, uacpi_size offset,
                                        T* out_value) noexcept {
  if (handle == nullptr || out_value == nullptr || offset >= 0x10000) [[unlikely]] {
    return UACPI_STATUS_INVALID_ARGUMENT;
  }

  const sys::CapId cap{static_cast<std::uint32_t>(reinterpret_cast<std::uint64_t>(handle))};
  auto res = sys::dev::ioport_read<T>(cap, static_cast<std::uint32_t>(offset));
  if (!res) [[unlikely]] {
    return map_error(res.error());
  }

  *out_value = *res;
  return UACPI_STATUS_OK;
}

template <sys::dev::IoPortWidth T>
[[nodiscard]] uacpi_status io_write_impl(uacpi_handle handle, uacpi_size offset, T value) noexcept {
  if (handle == nullptr || offset >= 0x10000u) [[unlikely]] {
    return UACPI_STATUS_INVALID_ARGUMENT;
  }

  const sys::CapId cap{static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(handle))};
  const auto res = sys::dev::ioport_write<T>(cap, static_cast<std::uint32_t>(offset), value);
  return res ? UACPI_STATUS_OK : map_error(res.error());
}

template <typename T>
[[nodiscard]] uacpi_status pci_read_impl(uacpi_handle handle, uacpi_size offset,
                                         T* out_value) noexcept {
  uacpi_pci_address addr{};
  if (out_value == nullptr || !unpack_pci_handle(handle, addr)) [[unlikely]] {
    return UACPI_STATUS_INVALID_ARGUMENT;
  }

  osal::PciOps ops;
  {
    rt::LockGuard guard{g_state.pci_lock};
    ops = g_state.pci_ops;
  }

  if (ops.read == nullptr) [[unlikely]] {
    return UACPI_STATUS_UNIMPLEMENTED;
  }

  std::uint32_t raw = 0;
  const uacpi_status st = ops.read(ops.ctx, addr, offset, sizeof(T), &raw);
  if (st == UACPI_STATUS_OK) {
    *out_value = static_cast<T>(raw);
  }

  return st;
}

template <typename T>
[[nodiscard]] uacpi_status pci_write_impl(uacpi_handle handle, uacpi_size offset,
                                          T value) noexcept {
  uacpi_pci_address addr{};
  if (!unpack_pci_handle(handle, addr)) [[unlikely]] {
    return UACPI_STATUS_INVALID_ARGUMENT;
  }

  osal::PciOps ops;
  {
    rt::LockGuard guard{g_state.pci_lock};
    ops = g_state.pci_ops;
  }

  if (ops.write == nullptr) [[unlikely]] {
    return UACPI_STATUS_UNIMPLEMENTED;
  }

  return ops.write(ops.ctx, addr, offset, sizeof(T), static_cast<std::uint32_t>(value));
}
}  // namespace

namespace osal {
sys::Result<void> init(const rt::StartupInfo& info) noexcept {
  if (g_state.initialized) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidState);
  }

  g_state.rsdp_phys = info.rsdp_phys;
  g_state.device_memory = info.find_cap("device_memory");
  g_state.io_port = info.find_cap("io_port");
  g_state.irq_control = info.find_cap("irq_control");

  if (g_state.rsdp_phys == 0 || g_state.device_memory.is_null() || g_state.io_port.is_null() ||
      g_state.irq_control.is_null()) [[unlikely]] {
    return std::unexpected(sys::Error::NotFound);
  }

  const auto wq = g_state.work_queue.start();
  if (!wq) [[unlikely]] {
    return std::unexpected(wq.error());
  }

  g_state.initialized = true;
  return {};
}

void set_pci_ops(const PciOps& ops) noexcept {
  rt::LockGuard guard{g_state.pci_lock};
  g_state.pci_ops = ops;
}

void shutdown() noexcept {
  if (!g_state.initialized) [[unlikely]] {
    return;
  }

  // Detach IRQ bindings under lock, then join/teardown unlocked so handlers cannot deadlock.
  ulib::Vector<IrqBinding*> to_stop{};
  {
    rt::LockGuard guard{g_state.irq_lock};
    to_stop = std::move(g_state.irqs);
    g_state.irqs.clear();
  }

  for (IrqBinding* binding : to_stop.view()) {
    binding->teardown();
    binding->~IrqBinding();
    rt::heap::free(binding);
  }

  g_state.work_queue.stop();

  {
    rt::LockGuard guard{g_state.mmio_lock};
    for (const MmioMapping& m : g_state.mappings.view()) {
      (void)sys::mem::unmap(m.virt_base);
      (void)sys::cap::remove(sys::NULL_CAP, m.mmio_cap);
    }

    g_state.mappings.clear();
  }

  g_state.rsdp_phys = 0;
  g_state.device_memory = sys::NULL_CAP;
  g_state.io_port = sys::NULL_CAP;
  g_state.irq_control = sys::NULL_CAP;
  g_state.initialized = false;
}
}  // namespace osal
}  // namespace user::acpi

extern "C" {
using namespace user;
using namespace user::acpi;

uacpi_status uacpi_kernel_get_rsdp(uacpi_phys_addr* out_rsdp_address) {
  if (out_rsdp_address == nullptr) [[unlikely]] {
    return UACPI_STATUS_INVALID_ARGUMENT;
  }

  if (g_state.rsdp_phys == 0) [[unlikely]] {
    return UACPI_STATUS_NOT_FOUND;
  }

  *out_rsdp_address = g_state.rsdp_phys;
  return UACPI_STATUS_OK;
}

void uacpi_kernel_log(const uacpi_log_level lvl, const uacpi_char* const str) {
  if (str == nullptr) {
    return;
  }

  std::string_view msg{str};
  while (msg.ends_with('\n')) {
    msg.remove_suffix(1);
  }

  switch (lvl) {
    case UACPI_LOG_ERROR:
      rt::log::error("{}", msg);
      break;
    case UACPI_LOG_WARN:
      rt::log::warn("{}", msg);
      break;
    case UACPI_LOG_INFO:
      rt::log::info("{}", msg);
      break;
    case UACPI_LOG_DEBUG:
      rt::log::debug("{}", msg);
      break;
    case UACPI_LOG_TRACE:
      rt::log::trace("{}", msg);
      break;
  }
}

// Physical MMIO Mapping
void* uacpi_kernel_map(uacpi_phys_addr addr, uacpi_size len) {
  if (len == 0 || g_state.device_memory.is_null()) [[unlikely]] {
    return UACPI_MAP_FAILED;
  }

  const std::uint64_t phys_base = maths::align_down(static_cast<std::uint64_t>(addr), PAGE_SIZE);
  const std::size_t page_offset = static_cast<std::size_t>(addr - phys_base);
  const auto total = maths::checked_add<std::size_t>(page_offset, len);
  const auto map_size = total ? maths::align_up_checked(*total, PAGE_SIZE) : std::nullopt;
  if (!map_size || *map_size == 0) [[unlikely]] {
    return UACPI_MAP_FAILED;
  }

  const auto mmio_cap = sys::dev::memory_create(g_state.device_memory, phys_base, *map_size,
                                                sys::CacheMode::Uncacheable);
  if (!mmio_cap) [[unlikely]] {
    return UACPI_MAP_FAILED;
  }

  const auto virt = sys::dev::mmio_map(*mmio_cap);
  if (!virt) [[unlikely]] {
    (void)sys::cap::remove(sys::NULL_CAP, *mmio_cap);
    return UACPI_MAP_FAILED;
  }

  void* user_ptr = static_cast<std::byte*>(*virt) + page_offset;
  {
    rt::LockGuard guard{g_state.mmio_lock};
    const MmioMapping mapping{
        .virt_base = *virt,
        .user_ptr = user_ptr,
        .mapped_bytes = *map_size,
        .mmio_cap = *mmio_cap,
    };

    if (!g_state.mappings.push_back(mapping)) [[unlikely]] {
      (void)sys::mem::unmap(*virt);
      (void)sys::cap::remove(sys::NULL_CAP, *mmio_cap);
      return UACPI_MAP_FAILED;
    }
  }

  return user_ptr;
}

void uacpi_kernel_unmap(void* addr, uacpi_size) {
  if (addr == nullptr || addr == UACPI_MAP_FAILED) {
    return;
  }

  MmioMapping found{};
  bool matched = false;
  {
    rt::LockGuard guard{g_state.mmio_lock};
    for (std::size_t i = 0; i < g_state.mappings.size(); ++i) {
      if (g_state.mappings[i].user_ptr == addr) {
        found = g_state.mappings[i];
        g_state.mappings.swap_erase(g_state.mappings.begin() + i);
        matched = true;
        break;
      }
    }
  }

  if (matched) {
    (void)sys::mem::unmap(found.virt_base);
    (void)sys::cap::remove(sys::NULL_CAP, found.mmio_cap);
  }
}

// Heap Allocation
void* uacpi_kernel_alloc(uacpi_size size) { return rt::heap::alloc(size == 0 ? 1 : size); }

void* uacpi_kernel_alloc_zeroed(uacpi_size size) {
  return rt::heap::calloc(1, size == 0 ? 1 : size);
}

#ifdef UACPI_SIZED_FREES
void uacpi_kernel_free(void* mem, uacpi_size) { rt::heap::free(mem); }
#else
void uacpi_kernel_free(void* mem) { rt::heap::free(mem); }
#endif

// x86 I/O Port Space
uacpi_status uacpi_kernel_io_map(uacpi_io_addr base, uacpi_size len, uacpi_handle* out_handle) {
  if (out_handle == nullptr || len == 0 || base > 0xFFFFu || len > 0x10000u) [[unlikely]] {
    return UACPI_STATUS_INVALID_ARGUMENT;
  }

  if (g_state.io_port.is_null()) [[unlikely]] {
    return UACPI_STATUS_DENIED;
  }

  const auto derived =
      sys::dev::ioport_derive(g_state.io_port, static_cast<std::uint32_t>(base),
                              static_cast<std::uint32_t>(len), sys::CapRights::ReadWrite);
  if (!derived) [[unlikely]] {
    return map_error(derived.error());
  }

  *out_handle = reinterpret_cast<uacpi_handle>(static_cast<std::uintptr_t>(derived->raw()));
  return UACPI_STATUS_OK;
}

void uacpi_kernel_io_unmap(uacpi_handle handle) {
  if (handle == nullptr) {
    return;
  }

  const sys::CapId cap{static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(handle))};
  (void)sys::cap::remove(sys::NULL_CAP, cap);
}

uacpi_status uacpi_kernel_io_read8(uacpi_handle h, uacpi_size off, uacpi_u8* out) {
  return io_read_impl<std::uint8_t>(h, off, out);
}

uacpi_status uacpi_kernel_io_read16(uacpi_handle h, uacpi_size off, uacpi_u16* out) {
  return io_read_impl<std::uint16_t>(h, off, out);
}

uacpi_status uacpi_kernel_io_read32(uacpi_handle h, uacpi_size off, uacpi_u32* out) {
  return io_read_impl<std::uint32_t>(h, off, out);
}

uacpi_status uacpi_kernel_io_write8(uacpi_handle h, uacpi_size off, uacpi_u8 in_value) {
  return io_write_impl<std::uint8_t>(h, off, in_value);
}

uacpi_status uacpi_kernel_io_write16(uacpi_handle h, uacpi_size off, uacpi_u16 in_value) {
  return io_write_impl<std::uint16_t>(h, off, in_value);
}

uacpi_status uacpi_kernel_io_write32(uacpi_handle h, uacpi_size off, uacpi_u32 in_value) {
  return io_write_impl<std::uint32_t>(h, off, in_value);
}

// PCI Configuration Space
uacpi_status uacpi_kernel_pci_device_open(uacpi_pci_address address, uacpi_handle* out_handle) {
  if (out_handle == nullptr || address.device >= 32 || address.function >= 8) [[unlikely]] {
    return UACPI_STATUS_INVALID_ARGUMENT;
  }

  *out_handle = pack_pci_handle(address);
  return UACPI_STATUS_OK;
}

void uacpi_kernel_pci_device_close(uacpi_handle) {}

uacpi_status uacpi_kernel_pci_read8(uacpi_handle device, uacpi_size off, uacpi_u8* value) {
  return pci_read_impl<std::uint8_t>(device, off, value);
}

uacpi_status uacpi_kernel_pci_read16(uacpi_handle device, uacpi_size off, uacpi_u16* value) {
  return pci_read_impl<std::uint16_t>(device, off, value);
}

uacpi_status uacpi_kernel_pci_read32(uacpi_handle device, uacpi_size off, uacpi_u32* value) {
  return pci_read_impl<std::uint32_t>(device, off, value);
}

uacpi_status uacpi_kernel_pci_write8(uacpi_handle device, uacpi_size off, uacpi_u8 value) {
  return pci_write_impl<std::uint8_t>(device, off, value);
}

uacpi_status uacpi_kernel_pci_write16(uacpi_handle device, uacpi_size off, uacpi_u16 value) {
  return pci_write_impl<std::uint16_t>(device, off, value);
}

uacpi_status uacpi_kernel_pci_write32(uacpi_handle device, uacpi_size off, uacpi_u32 value) {
  return pci_write_impl<std::uint32_t>(device, off, value);
}

// Time, Stall, and Sleep
uacpi_u64 uacpi_kernel_get_nanoseconds_since_boot() { return sys::time::now(); }

void uacpi_kernel_stall(uacpi_u8 usec) {
  const std::uint64_t start = sys::time::now();
  const std::uint64_t duration = static_cast<std::uint64_t>(usec) * ONE_US;
  while (sys::time::now() - start < duration) {
    asm volatile("pause" ::: "memory");
  }
}

void uacpi_kernel_sleep(uacpi_u64 msec) {
  if (msec == 0) {
    sys::thread::yield();
    return;
  }

  const auto ns = maths::checked_mul<std::uint64_t>(msec, ONE_MS);
  (void)sys::time::sleep_for(ns.value_or(~0ul));  // sleep for 584.55 years if msec overflows
}

uacpi_handle uacpi_kernel_create_spinlock() {
  void* mem = rt::heap::alloc(sizeof(rt::SpinLock));
  return mem != nullptr ? new (mem) rt::SpinLock{} : nullptr;
}

void uacpi_kernel_free_spinlock(uacpi_handle handle) {
  if (handle == nullptr) {
    return;
  }

  auto* lock = static_cast<rt::SpinLock*>(handle);
  lock->~SpinLock();
  rt::heap::free(lock);
}

uacpi_cpu_flags uacpi_kernel_lock_spinlock(uacpi_handle handle) {
  if (handle != nullptr) {
    static_cast<rt::SpinLock*>(handle)->lock();
  }

  return 0;
}

void uacpi_kernel_unlock_spinlock(uacpi_handle handle, uacpi_cpu_flags) {
  if (handle != nullptr) {
    static_cast<rt::SpinLock*>(handle)->unlock();
  }
}

uacpi_handle uacpi_kernel_create_semaphore(uacpi_u32 initial_units) {
  void* mem = rt::heap::alloc(sizeof(AcpiSemaphore));
  return mem != nullptr ? new (mem) AcpiSemaphore{initial_units} : nullptr;
}

void uacpi_kernel_free_semaphore(uacpi_handle handle) {
  if (handle == nullptr) {
    return;
  }

  auto* sem = static_cast<AcpiSemaphore*>(handle);
  sem->~AcpiSemaphore();
  rt::heap::free(sem);
}

uacpi_status uacpi_kernel_wait_for_semaphore(uacpi_handle handle, uacpi_u16 timeout) {
  if (handle == nullptr) [[unlikely]] {
    return UACPI_STATUS_INVALID_ARGUMENT;
  }

  return static_cast<AcpiSemaphore*>(handle)->wait(timeout);
}

void uacpi_kernel_signal_semaphore(uacpi_handle handle) {
  if (handle != nullptr) {
    static_cast<AcpiSemaphore*>(handle)->signal();
  }
}

uacpi_thread_id uacpi_kernel_get_thread_id() {
  return reinterpret_cast<uacpi_thread_id>(sys::thread::id());
}

// Firmware Requests, Interrupts, and Deferred Work
uacpi_status uacpi_kernel_handle_firmware_request(uacpi_firmware_request* req) {
  if (req == nullptr) {
    return UACPI_STATUS_INVALID_ARGUMENT;
  }

  switch (req->type) {
    case UACPI_FIRMWARE_REQUEST_TYPE_BREAKPOINT:
      rt::log::warn("AML breakpoint encountered");
      return UACPI_STATUS_OK;
    case UACPI_FIRMWARE_REQUEST_TYPE_FATAL:
      rt::log::error("AML fatal error type={:#x} code={:#x} arg={:#x}", req->fatal.type,
                     req->fatal.code, req->fatal.arg);
      return UACPI_STATUS_OK;
    default:
      return UACPI_STATUS_INVALID_ARGUMENT;
  }
}

uacpi_status uacpi_kernel_install_interrupt_handler(uacpi_u32 irq, uacpi_interrupt_handler handler,
                                                    uacpi_handle ctx,
                                                    uacpi_handle* out_irq_handle) {
  if (handler == nullptr || out_irq_handle == nullptr) [[unlikely]] {
    return UACPI_STATUS_INVALID_ARGUMENT;
  }

  if (g_state.irq_control.is_null()) [[unlikely]] {
    return UACPI_STATUS_DENIED;
  }

  void* mem = rt::heap::alloc(sizeof(IrqBinding));
  if (mem == nullptr) [[unlikely]] {
    return UACPI_STATUS_OUT_OF_MEMORY;
  }

  const ResolvedSci sci = resolve_sci_gsi(irq);
  auto* binding = new (mem) IrqBinding{};
  binding->gsi = sci.gsi;
  binding->handler = handler;
  binding->ctx = ctx;
  binding->irq_disable_depth = &g_state.irq_disable_depth;
  binding->active_irqs = &g_state.active_irqs;

  const auto destroy_binding = [&]() noexcept {
    binding->teardown();
    binding->~IrqBinding();
    rt::heap::free(binding);
  };

  auto notif = sys::cap::create_notification();
  if (!notif) [[unlikely]] {
    destroy_binding();
    return map_error(notif.error());
  }

  binding->notif_cap = *notif;

  auto irq_cap = sys::dev::irq_create_gsi(g_state.irq_control, sci.gsi, 0, sci.flags);
  if (!irq_cap) [[unlikely]] {
    destroy_binding();
    return map_error(irq_cap.error());
  }

  binding->irq_cap = *irq_cap;

  auto bound = sys::dev::irq_bind(binding->irq_cap, binding->notif_cap, 1);
  if (!bound) [[unlikely]] {
    destroy_binding();
    return map_error(bound.error());
  }

  auto thread = rt::Thread::spawn("acpi-irq", &IrqBinding::thread_entry, binding);
  if (!thread) [[unlikely]] {
    destroy_binding();
    return map_error(thread.error());
  }

  binding->thread = std::move(*thread);

  bool pushed;
  {
    rt::LockGuard guard{g_state.irq_lock};
    pushed = g_state.irqs.push_back(binding).has_value();
  }

  if (!pushed) [[unlikely]] {
    // Teardown unlocked so joining the IRQ thread cannot contend on irq_lock.
    destroy_binding();
    return UACPI_STATUS_OUT_OF_MEMORY;
  }

  *out_irq_handle = binding;
  return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_uninstall_interrupt_handler(uacpi_interrupt_handler handle,
                                                      uacpi_handle irq_handle) {
  if (handle == nullptr || irq_handle == nullptr) [[unlikely]] {
    return UACPI_STATUS_INVALID_ARGUMENT;
  }

  auto* target = static_cast<IrqBinding*>(irq_handle);
  bool found = false;
  {
    rt::LockGuard guard{g_state.irq_lock};
    for (std::size_t i = 0; i < g_state.irqs.size(); ++i) {
      if (g_state.irqs[i] == target && g_state.irqs[i]->handler == handle) {
        g_state.irqs.swap_erase(g_state.irqs.begin() + i);
        found = true;
        break;
      }
    }
  }

  if (!found) [[unlikely]] {
    return UACPI_STATUS_NOT_FOUND;
  }

  target->teardown();
  target->~IrqBinding();
  rt::heap::free(target);
  return UACPI_STATUS_OK;
}

uacpi_handle uacpi_kernel_create_work_item(void) {
  void* mem = rt::heap::alloc(sizeof(WorkItem));
  return mem != nullptr ? new (mem) WorkItem{} : nullptr;
}

void uacpi_kernel_free_work_item(uacpi_handle handle) {
  if (handle == nullptr) {
    return;
  }

  auto* item = static_cast<WorkItem*>(handle);
  item->~WorkItem();
  rt::heap::free(item);
}

void uacpi_kernel_schedule_work(uacpi_work_type, uacpi_handle work_item, uacpi_work_handler handler,
                                uacpi_handle ctx) {
  g_state.work_queue.schedule(static_cast<WorkItem*>(work_item), handler, ctx);
}

uacpi_status uacpi_kernel_wait_for_work_completion() {
  while (true) {
    while (g_state.active_irqs.load(std::memory_order_acquire) != 0) {
      sys::thread::yield();
    }

    g_state.work_queue.wait_for_completion();
    if (g_state.active_irqs.load(std::memory_order_acquire) == 0 && g_state.work_queue.is_idle()) {
      return UACPI_STATUS_OK;
    }
  }
}

uacpi_interrupt_state uacpi_kernel_disable_interrupts() {
  return g_state.irq_disable_depth.fetch_add(1, std::memory_order_acquire);
}

void uacpi_kernel_restore_interrupts(uacpi_interrupt_state) {
  std::uint32_t cur = g_state.irq_disable_depth.load(std::memory_order_relaxed);
  while (cur > 0 && !g_state.irq_disable_depth.compare_exchange_weak(
                        cur, cur - 1, std::memory_order_release, std::memory_order_relaxed)) {
  }
}
}
