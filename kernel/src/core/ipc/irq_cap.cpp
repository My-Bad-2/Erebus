#include <algorithm>
#include <bit>
#include <cstdint>
#include <expected>
#include <optional>
#include <utility>

#include "core/ipc/driver_caps.hpp"
#include "driver_caps_internal.hpp"
#include "hal/apic/ioapic.hpp"
#include "hal/apic/lapic.hpp"
#include "hal/interrupts/interrupt_manager.hpp"
#include "hal/iommu/iommu.hpp"
#include "hal/smp/ipi.hpp"
#include "hal/smp/percpu.hpp"
#include "hal/smp/smp.hpp"
#include "sched/scheduler.hpp"
#include "utils/assert.hpp"

namespace kernel::core::ipc {
// One IOAPIC pin and everyone on it. PCI INTx lines are shared by several functions, so a pin keeps
// every handler that takes it. A level-triggered one is masked when it fires, and comes back once
// every handler listening has acknowledged.
struct GsiLine {
  bool in_use{false};
  bool kernels{false};      // The kernel's own: nobody joins it.
  bool owns_vector{false};  // From the line pool, and goes back to it with the line.
  std::uint8_t vector{0};
  std::uint32_t gsi{0};
  hw::apic::TriggerMode trigger{hw::apic::TriggerMode::Edge};
  hw::apic::PinPolarity polarity{hw::apic::PinPolarity::High};
  std::uint32_t handlers{0};  // Under g_lines_lock.

  utils::QSpinlock lock{};  // Protects listening, unacknowledged, masked, and the IOAPIC mask bit.
  std::uint32_t listening{0};
  std::uint32_t unacknowledged{0};  // Listening handlers the last interrupt still waits for.
  bool masked{true};

  [[nodiscard]] bool level() const noexcept { return trigger == hw::apic::TriggerMode::Level; }

  // Requires: lock held.
  void set_masked(const bool mask) noexcept {
    if (masked != mask) {
      masked = mask;
      (void)(mask ? hw::apic::io_apic_manager.mask_gsi(gsi)
                  : hw::apic::io_apic_manager.unmask_gsi(gsi));
    }
  }

  // Requires: lock held. Open while someone listens, unless a level interrupt waits for them.
  void settle() noexcept { set_masked(listening == 0 || (level() && unacknowledged != 0)); }
};

namespace {
constexpr std::size_t MAX_LINES = 64;
std::array<GsiLine, MAX_LINES> g_lines{};
sched::Mutex g_lines_lock{};
std::uint32_t g_line_vectors{0};  // Bit n: FIRST_LINE_VECTOR + n is allocated.
static_assert(IrqHandler::LAST_LINE_VECTOR - IrqHandler::FIRST_LINE_VECTOR + 1 == 32);

[[nodiscard]] constexpr bool is_line_vector(const std::uint8_t vector) noexcept {
  return vector >= IrqHandler::FIRST_LINE_VECTOR && vector <= IrqHandler::LAST_LINE_VECTOR;
}

[[nodiscard]] std::expected<GsiLine*, Error> take_line(std::uint32_t gsi, std::uint32_t apic_id,
                                                       std::uint8_t vector,
                                                       hw::apic::TriggerMode trigger,
                                                       hw::apic::PinPolarity polarity,
                                                       bool kernels) noexcept {
  const utils::NakedGuard guard{g_lines_lock};

  GsiLine* free_slot = nullptr;
  for (GsiLine& line : g_lines) {
    if (!line.in_use) {
      free_slot = free_slot != nullptr ? free_slot : &line;
      continue;
    }

    if (line.gsi != gsi) {
      continue;
    }

    if (line.kernels || kernels) [[unlikely]] {
      return std::unexpected(Error::SecurityViolation);
    }

    if (line.trigger != trigger || line.polarity != polarity) [[unlikely]] {
      return std::unexpected(Error::InvalidArgument);
    }

    ++line.handlers;
    return &line;
  }

  if (free_slot == nullptr) [[unlikely]] {
    return std::unexpected(Error::OutOfMemory);
  }

  std::uint8_t chosen = vector;
  if (chosen == 0) {
    const std::uint32_t free_bits = ~g_line_vectors;
    if (free_bits == 0) [[unlikely]] {
      return std::unexpected(Error::OutOfMemory);
    }

    chosen = static_cast<std::uint8_t>(IrqHandler::FIRST_LINE_VECTOR + std::countr_zero(free_bits));
  }

  auto routed =
      hw::apic::io_apic_manager.route_direct_gsi(gsi, chosen, apic_id, polarity, trigger, true);
  if (!routed) [[unlikely]] {
    return std::unexpected(routed.error());
  }

  if (vector == 0) {
    g_line_vectors |= 1u << (chosen - IrqHandler::FIRST_LINE_VECTOR);
  }

  GsiLine& line = *free_slot;
  line.in_use = true;
  line.kernels = kernels;
  line.owns_vector = vector == 0;
  line.vector = chosen;
  line.gsi = gsi;
  line.trigger = trigger;
  line.polarity = polarity;
  line.handlers = 1;
  line.listening = 0;
  line.unacknowledged = 0;
  line.masked = true;
  return &line;
}

// Requires: the handler is off the line's vector and listens no more.
void give_back_line(GsiLine& line) noexcept {
  const utils::NakedGuard guard{g_lines_lock};
  if (--line.handlers != 0) {
    return;
  }

  (void)hw::apic::io_apic_manager.mask_gsi(line.gsi);
  if (line.owns_vector) {
    g_line_vectors &= ~(1u << (line.vector - IrqHandler::FIRST_LINE_VECTOR));
  }

  line.in_use = false;
}

// Whether any of count vectors from first waits at the calling CPU's local APIC.
struct PendingLook {
  std::uint8_t first;
  std::uint32_t count;
  bool pending;
};

void look_for_pending(void* arg) noexcept {
  auto* look = static_cast<PendingLook*>(arg);
  for (std::uint32_t i = 0; i < look->count; ++i) {
    look->pending = look->pending ||
                    hw::percpu::lapic().is_requested(static_cast<std::uint8_t>(look->first + i));
  }
}

void drain(const std::uint32_t cpu, const std::uint8_t first, const std::uint32_t count) noexcept {
  while (true) {
    PendingLook look{.first = first, .count = count, .pending = false};
    if (!hw::ipi::call(cpu, &look_for_pending, &look) || !look.pending) {
      return;
    }

    sched::Scheduler::yield();
  }
}

[[nodiscard]] std::expected<CapRef<IrqHandler>, Error> handler_on_line(
    GsiLine& line, memory::Quota* quota) noexcept {
  auto handler = IrqHandler::create_charged(quota, line.vector);
  if (!handler) [[unlikely]] {
    give_back_line(line);
  }

  return handler;
}
}  // namespace

IrqHandler::IrqHandler(std::uint8_t vector) noexcept
    : m_placements{
          Placement{.handler = this, .first = vector},
          Placement{.handler = this},
      },
      m_registrations{
          hw::interrupts::InterruptRegistration{&IrqHandler::on_interrupt, &m_placements[0]},
          hw::interrupts::InterruptRegistration{&IrqHandler::on_interrupt, &m_placements[1]},
      } {}

IrqHandler::~IrqHandler() noexcept {
  // Disarm interrupt sources and retire handlers before cancelling/flushing m_finisher so an
  // in-flight interrupt cannot re-queue m_finisher after flush().
  m_finish_on.store(0, std::memory_order_release);

  if (m_remapped) {
    hw::iommu::release(*m_remapped);
  }

  if (m_line != nullptr) {
    Guard guard{m_line->lock};
    if (std::exchange(m_listening, false)) {
      --m_line->listening;
    }

    if (std::exchange(m_awaiting_ack, false)) {
      --m_line->unacknowledged;
    }

    m_line->settle();
  }

  retire(m_current);
  if (m_leaving) {
    retire(static_cast<std::uint8_t>(1 - m_current));
  }

  (void)sched::workqueue::pool(0).cancel(m_finisher);
  sched::workqueue::pool(0).flush(m_finisher);

  if (m_line != nullptr) {
    give_back_line(*std::exchange(m_line, nullptr));
  }

  if (Notification* notification = std::exchange(m_notification, nullptr)) {
    notification->release_ref();
  }
}

hw::interrupts::InterruptStatus IrqHandler::on_interrupt(const hw::interrupts::Event& event,
                                                         void* context) noexcept {
  const auto* placement = static_cast<const Placement*>(context);
  IrqHandler* handler = placement->handler;
  handler->m_count.fetch_add(1, std::memory_order_relaxed);

  // First interrupt through a move's new message: retire the old vectors on a worker thread.
  const auto index = static_cast<std::uint64_t>(placement - handler->m_placements.data());
  std::uint64_t waiting = handler->m_finish_on.load(std::memory_order_acquire);
  if (waiting != 0 && (waiting & 0xFF) == index + 1 &&
      handler->m_finish_on.compare_exchange_strong(waiting, 0, std::memory_order_acq_rel)) {
    handler->m_finishing.store(static_cast<std::uint32_t>(waiting >> 8), std::memory_order_release);
    (void)sched::workqueue::pool(0).queue(handler->m_finisher);
  }

  // Lock ordering: m_line->lock (outer) before handler->m_lock (inner).
  if (GsiLine* line = handler->m_line; line != nullptr && line->level()) {
    Guard guard{line->lock};
    if (handler->m_listening && !handler->m_awaiting_ack) {
      handler->m_awaiting_ack = true;
      ++line->unacknowledged;
    }

    line->set_masked(true);
  }

  Guard guard{handler->m_lock};
  if (handler->m_notification != nullptr) {
    std::uint64_t bits = handler->m_badge;
    if (handler->m_vector_count > 1) {
      bits = (bits & (~bits + 1)) << (event.vector - placement->first);
    }

    handler->m_notification->signal(bits);
  }

  return hw::interrupts::InterruptStatus::Handled;
}

void IrqHandler::register_handler(const std::uint8_t index) noexcept {
  using hw::interrupts::InterruptManager;
  Placement& placement = m_placements[index];
  placement.registered = true;
  if (m_dynamic) {
    InterruptManager::register_handler(placement.cpu, placement.first, m_vector_count,
                                       &m_registrations[index]);
  } else {
    InterruptManager::register_handler(placement.first, &m_registrations[index]);
  }
}

void IrqHandler::retire(const std::uint8_t index) noexcept {
  using hw::interrupts::InterruptManager;
  Placement& placement = m_placements[index];
  if (placement.registered) {
    if (m_dynamic) {
      drain(placement.cpu, placement.first, m_vector_count);
      InterruptManager::unregister_handler(placement.cpu, placement.first, m_vector_count,
                                           &m_registrations[index]);
    } else {
      InterruptManager::unregister_handler(placement.first, &m_registrations[index]);
    }

    placement.registered = false;
  }

  if (placement.owned) {
    InterruptManager::free_vectors(placement.cpu, placement.first, m_vector_count);
    placement.owned = false;
  }
}

std::expected<CapRef<IrqHandler>, Error> IrqHandler::create_vector(std::uint8_t vector) noexcept {
  if (vector < FIRST_VECTOR || vector > LAST_VECTOR || is_line_vector(vector) ||
      hw::interrupts::InterruptManager::is_dynamic_vector(vector)) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  auto handler = create(vector);
  if (handler) [[likely]] {
    (*handler)->register_handler(0);
  }

  return handler;
}

std::expected<CapRef<IrqHandler>, Error> IrqHandler::create_gsi(
    std::uint32_t gsi, std::uint8_t vector, std::uint32_t target_apic_id,
    hw::apic::PinPolarity polarity, hw::apic::TriggerMode trigger) noexcept {
  if (vector < FIRST_VECTOR || vector > LAST_VECTOR || is_line_vector(vector) ||
      hw::interrupts::InterruptManager::is_dynamic_vector(vector)) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  const auto line = take_line(gsi, target_apic_id, vector, trigger, polarity, true);
  if (!line) [[unlikely]] {
    return std::unexpected(line.error());
  }

  auto handler = handler_on_line(**line, nullptr);
  if (handler) [[likely]] {
    (*handler)->m_line = *line;
    (*handler)->register_handler(0);
  }

  return handler;
}

std::expected<CapRef<IrqHandler>, Error> IrqHandler::create_shared_gsi(
    std::uint32_t gsi, std::uint32_t cpu, hw::apic::TriggerMode trigger,
    hw::apic::PinPolarity polarity, memory::Quota* quota) noexcept {
  if (!is_cpu_online(cpu)) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  const auto line = take_line(gsi, hw::smp::entry(cpu).apic_id, 0, trigger, polarity, false);
  if (!line) [[unlikely]] {
    return std::unexpected(line.error());
  }

  auto handler = handler_on_line(**line, quota);
  if (handler) [[likely]] {
    (*handler)->m_line = *line;
    (*handler)->register_handler(0);
  }

  return handler;
}

std::optional<std::uint32_t> IrqHandler::gsi() const noexcept {
  return m_line != nullptr ? std::optional{m_line->gsi} : std::nullopt;
}

bool IrqHandler::is_level_triggered() const noexcept {
  return m_line != nullptr && m_line->level();
}

bool IrqHandler::is_masked() const noexcept {
  if (m_line == nullptr) {
    return false;
  }

  Guard guard{m_line->lock};
  return m_line->masked;
}

std::expected<CapRef<IrqHandler>, Error> IrqHandler::create_msi(hw::iommu::Source source,
                                                                std::uint32_t cpu,
                                                                std::uint32_t count,
                                                                memory::Quota* quota) noexcept {
  using hw::interrupts::InterruptManager;

  if (count == 0 || count > MAX_MSI_MESSAGES || !std::has_single_bit(count)) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  if (!is_cpu_online(cpu)) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  const std::uint32_t apic_id = hw::smp::entry(cpu).apic_id;
  const bool remapping = hw::iommu::status().interrupt_remapping;
  if (!remapping && apic_id > hw::apic::max_direct_destination()) [[unlikely]] {
    return std::unexpected(Error::NotImplemented);
  }

  const auto vector = InterruptManager::allocate_vectors(cpu, count);
  if (!vector) [[unlikely]] {
    return std::unexpected(Error::OutOfMemory);
  }

  MsiMessage message{.address = hw::apic::msi_address(apic_id), .data = *vector};
  std::optional<hw::iommu::Remapped> remapped;
  if (remapping) {
    const auto route = hw::iommu::remap_msi(
        source, hw::iommu::Interrupt{.destination = apic_id, .vector = *vector}, count);
    if (!route) [[unlikely]] {
      InterruptManager::free_vectors(cpu, *vector, count);
      return std::unexpected(route.error());
    }

    remapped = route->handle;
    message = MsiMessage{.address = route->address, .data = route->data};
  }

  KASSERT((message.address >> 32) == 0);

  auto handler = create_charged(quota, *vector);
  if (!handler) [[unlikely]] {
    if (remapped) {
      hw::iommu::release(*remapped);
    }

    InterruptManager::free_vectors(cpu, *vector, count);
    return handler;
  }

  IrqHandler& made = **handler;
  made.m_dynamic = true;
  made.m_vector_count = count;
  made.m_placements[0].cpu = cpu;
  made.m_placements[0].owned = true;
  made.m_remapped = remapped;
  made.m_msi = message;
  made.register_handler(0);
  return handler;
}

std::expected<IrqHandler::MsiMessage, Error> IrqHandler::move_to(CapRights rights,
                                                                 std::uint32_t cpu) noexcept {
  using hw::interrupts::InterruptManager;

  if (!has_rights(rights, CapRights::Manage)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  if (!m_dynamic) [[unlikely]] {
    return std::unexpected(Error::NotImplemented);
  }

  if (!is_cpu_online(cpu)) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  const utils::NakedGuard guard{m_move_lock};
  if (m_leaving) [[unlikely]] {
    return std::unexpected(Error::InvalidState);
  }

  if (m_placements[m_current].cpu == cpu) {
    return m_msi;
  }

  const std::uint32_t apic_id = hw::smp::entry(cpu).apic_id;
  if (!m_remapped && apic_id > hw::apic::max_direct_destination()) [[unlikely]] {
    return std::unexpected(Error::NotImplemented);
  }

  const auto vector = InterruptManager::allocate_vectors(cpu, m_vector_count);
  if (!vector) [[unlikely]] {
    return std::unexpected(Error::OutOfMemory);
  }

  const auto from = m_current;
  const auto to = static_cast<std::uint8_t>(1 - from);
  m_placements[to] = Placement{
      .handler = this,
      .cpu = cpu,
      .first = *vector,
      .registered = false,
      .owned = true,
  };

  register_handler(to);

  if (m_remapped) {
    const auto moved = hw::iommu::retarget(
        *m_remapped, hw::iommu::Interrupt{.destination = apic_id, .vector = *vector});
    if (!moved) [[unlikely]] {
      retire(to);
      return std::unexpected(moved.error());
    }

    m_current = to;
    retire(from);
    return m_msi;
  }

  m_current = to;
  m_leaving = true;
  m_msi = MsiMessage{.address = hw::apic::msi_address(apic_id), .data = *vector};
  ++m_moves;
  m_finish_on.store((std::uint64_t{m_moves} << 8) | (to + 1u), std::memory_order_release);
  return m_msi;
}

void IrqHandler::finish_later(void* self) noexcept {
  auto* handler = static_cast<IrqHandler*>(self);
  const utils::NakedGuard guard{handler->m_move_lock};
  if (handler->m_leaving &&
      handler->m_finishing.load(std::memory_order_acquire) == handler->m_moves) {
    handler->retire(static_cast<std::uint8_t>(1 - handler->m_current));
    handler->m_leaving = false;
  }
}

std::expected<void, Error> IrqHandler::finish_move(const CapRights rights) noexcept {
  if (!has_rights(rights, CapRights::Manage)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  const utils::NakedGuard guard{m_move_lock};
  m_finish_on.store(0, std::memory_order_release);
  if (m_leaving) {
    retire(static_cast<std::uint8_t>(1 - m_current));
    m_leaving = false;
  }

  return {};
}

std::expected<void, Error> IrqHandler::set_notification(CapRights rights,
                                                        Notification& notification,
                                                        std::uint64_t badge) noexcept {
  if (!has_rights(rights, CapRights::Manage)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  if (badge == 0 || (m_vector_count > 1 && (badge >> std::countr_zero(badge)) != default_badge()))
      [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  notification.add_ref();
  Notification* previous;
  if (m_line != nullptr) {
    Guard line_guard{m_line->lock};

    {
      Guard guard{m_lock};
      previous = std::exchange(m_notification, &notification);
      m_badge = badge;
    }

    if (!std::exchange(m_listening, true)) {
      ++m_line->listening;
    }

    m_line->settle();
  } else {
    Guard guard{m_lock};
    previous = std::exchange(m_notification, &notification);
    m_badge = badge;
  }

  if (previous != nullptr) {
    previous->release_ref();
  }

  return {};
}

std::expected<void, Error> IrqHandler::clear_notification(CapRights rights) noexcept {
  if (!has_rights(rights, CapRights::Manage)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  Notification* previous;
  if (m_line != nullptr) {
    Guard line_guard{m_line->lock};
    if (std::exchange(m_listening, false)) {
      --m_line->listening;
    }

    if (std::exchange(m_awaiting_ack, false)) {
      --m_line->unacknowledged;
    }

    m_line->settle();
    Guard guard{m_lock};
    previous = std::exchange(m_notification, nullptr);
    m_badge = 0;
  } else {
    Guard guard{m_lock};
    previous = std::exchange(m_notification, nullptr);
    m_badge = 0;
  }

  if (previous != nullptr) {
    previous->release_ref();
  }

  return {};
}

std::expected<void, Error> IrqHandler::acknowledge(CapRights rights) noexcept {
  if (!has_rights(rights, CapRights::Manage)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  if (m_line != nullptr) {
    Guard guard{m_line->lock};
    if (std::exchange(m_awaiting_ack, false)) {
      --m_line->unacknowledged;
      m_line->settle();
    }
  }

  return {};
}

std::expected<CapRef<IrqHandler>, Error> IrqControl::create_msi(CapRights rights,
                                                                hw::iommu::Source function,
                                                                std::uint32_t cpu,
                                                                std::uint32_t count,
                                                                memory::Quota* quota) noexcept {
  if (!has_rights(rights, CapRights::Manage)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  return IrqHandler::create_msi(function, cpu, count, quota);
}

std::expected<CapRef<IrqHandler>, Error> IrqControl::create_gsi(CapRights rights, std::uint32_t gsi,
                                                                std::uint32_t cpu,
                                                                hw::apic::TriggerMode trigger,
                                                                hw::apic::PinPolarity polarity,
                                                                memory::Quota* quota) noexcept {
  if (!has_rights(rights, CapRights::Manage)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  return IrqHandler::create_shared_gsi(gsi, cpu, trigger, polarity, quota);
}
}  // namespace kernel::core::ipc
