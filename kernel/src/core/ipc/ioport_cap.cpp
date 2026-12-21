module erebus.kernel;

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
import :proc;
import :sched_core;
import :sched_sync;
import :thread;
import :vm;
import :vma;

namespace kernel::core::ipc {
namespace {
[[nodiscard]] constexpr bool fits_in_width(std::uint32_t value, std::uint8_t width) noexcept {
  switch (width) {
    case 1:
      return value <= 0xFF;
    case 2:
      return value <= 0xFFFF;
    case 4:
      return true;
    default:
      return false;
  }
}
}  // namespace

std::expected<CapRef<IoPort>, Error> IoPort::create(std::uint32_t base, std::uint32_t count,
                                                    memory::Quota* quota) noexcept {
  if (count == 0 || base >= MAX_PORTS || count > MAX_PORTS - base) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  // Allow the root [0, MAX_PORTS) delegator capability to exist; individual derived ranges and
  // direct I/O accesses still reject kernel-reserved ports.
  bool is_root_space = (base == 0 && count == MAX_PORTS);
  if (!is_root_space && is_reserved_range(base, count)) [[unlikely]] {
    return std::unexpected(Error::SecurityViolation);
  }

  return create_charged(quota, base, count);
}

std::expected<CapRef<IoPort>, Error> IoPort::derive(CapRights rights, std::uint32_t offset,
                                                    std::uint32_t count,
                                                    memory::Quota* quota) const noexcept {
  if (!has_rights(rights, CapRights::Mint)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  if (count == 0 || offset >= m_count || count > m_count - offset) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  std::uint32_t sub_base = m_base + offset;
  if (is_reserved_range(sub_base, count)) [[unlikely]] {
    return std::unexpected(Error::SecurityViolation);
  }

  return create_charged(quota, sub_base, count);
}

std::expected<std::uint32_t, Error> IoPort::read(CapRights rights, std::uint32_t offset,
                                                 std::uint8_t width) const noexcept {
  if (!has_rights(rights, CapRights::Read)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  if (!is_valid_width(width)) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  if (offset >= m_count || width > m_count - offset) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  std::uint32_t port = m_base + offset;
  if (is_reserved_range(port, width)) [[unlikely]] {
    return std::unexpected(Error::SecurityViolation);
  }

  auto hw_port = static_cast<std::uint16_t>(port);
  switch (width) {
    case 1:
      return hw::pmio::read<std::uint8_t>(hw_port);
    case 2:
      return hw::pmio::read<std::uint16_t>(hw_port);
    case 4:
      return hw::pmio::read<std::uint32_t>(hw_port);
    default:
      return std::unexpected(Error::InvalidArgument);
  }
}

std::expected<void, Error> IoPort::write(CapRights rights, std::uint32_t offset, std::uint8_t width,
                                         std::uint32_t value) const noexcept {
  if (!has_rights(rights, CapRights::Write)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  if (!is_valid_width(width) || !fits_in_width(value, width)) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  if (offset >= m_count || width > m_count - offset) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  std::uint32_t port = m_base + offset;
  if (is_reserved_range(port, width)) [[unlikely]] {
    return std::unexpected(Error::SecurityViolation);
  }

  auto hw_port = static_cast<std::uint16_t>(port);
  switch (width) {
    case 1:
      hw::pmio::write<std::uint8_t>(hw_port, static_cast<std::uint8_t>(value));
      return {};
    case 2:
      hw::pmio::write<std::uint16_t>(hw_port, static_cast<std::uint16_t>(value));
      return {};
    case 4:
      hw::pmio::write<std::uint32_t>(hw_port, value);
      return {};
    default:
      return std::unexpected(Error::InvalidArgument);
  }
}
}  // namespace kernel::core::ipc