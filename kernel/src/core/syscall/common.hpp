#pragma once

#include <algorithm>
#include <chrono.hpp>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <span>
#include <string_view>
#include <type_traits>

#include "core/cap.hpp"
#include "core/cspace.hpp"
#include "core/errors.hpp"
#include "core/ipc/endpoint.hpp"
#include "core/ipc/message.hpp"
#include "core/syscall/abi.hpp"
#include "core/syscall/syscall.hpp"
#include "hal/interrupts/interrupts.hpp"
#include "memory/address.hpp"
#include "memory/quota.hpp"
#include "memory/vmm/pagemap/flags.hpp"
#include "memory/vmm/vma/vma.hpp"

namespace kernel::core::syscall {
class Frame {
  using Registers = hw::interrupts::RegisterContext;

  static constexpr std::uint64_t Registers::* ARGUMENTS[] = {
      &Registers::rdi, &Registers::rsi, &Registers::rdx,
      &Registers::r10, &Registers::r8,  &Registers::r9,
  };

 public:
  Frame(Registers& regs, const UserReturn& from) noexcept : m_regs(regs), m_from(from) {}

  [[nodiscard]] std::uint64_t number() const noexcept { return m_regs.rax; }
  [[nodiscard]] const Registers& registers() const noexcept { return m_regs; }
  [[nodiscard]] const UserReturn& from() const noexcept { return m_from; }

  template <std::size_t N>
  [[nodiscard]] std::uint64_t arg() const noexcept {
    static_assert(N < std::size(ARGUMENTS));
    return m_regs.*ARGUMENTS[N];
  }

  template <std::size_t N>
  [[nodiscard]] std::expected<ipc::CapId, Error> cap_arg() const noexcept {
    const std::uint64_t raw = arg<N>();
    if (raw > 0xFFFFFFFF) [[unlikely]] {
      return std::unexpected(Error::InvalidArgument);
    }

    return ipc::CapId{static_cast<std::uint32_t>(raw)};
  }

  template <std::size_t N>
  [[nodiscard]] memory::VirtualAddress address() const noexcept {
    return memory::VirtualAddress{arg<N>()};
  }

  [[nodiscard]] ipc::Message message() const noexcept {
    ipc::Message message;
    message.tag = ipc::MsgTag{m_regs.rsi};
    message.regs = {m_regs.rdx, m_regs.r10, m_regs.r8, m_regs.r9, m_regs.r12, m_regs.r13};
    return message;
  }

  void set_message(const ipc::Message& message) const noexcept {
    m_regs.rdi = message.badge;
    m_regs.rsi = message.tag.raw();
    m_regs.rdx = message.regs[0];
    m_regs.r10 = message.regs[1];
    m_regs.r8 = message.regs[2];
    m_regs.r9 = message.regs[3];
    m_regs.r12 = message.regs[4];
    m_regs.r13 = message.regs[5];
  }

  void set_second_result(const std::uint64_t value) const noexcept { m_regs.rdi = value; }
  void set_result(const std::int64_t rax) const noexcept {
    m_regs.rax = static_cast<std::uint64_t>(rax);
  }

 private:
  Registers& m_regs;
  const UserReturn& m_from;
};

using Handler = std::int64_t (*)(const Frame& frame) noexcept;

template <typename T>
[[nodiscard]] std::int64_t to_rax(const std::expected<T, Error>& result) noexcept {
  if (!result) [[unlikely]] {
    return encode_error(result.error());
  }

  if constexpr (std::is_void_v<T>) {
    return 0;
  } else if constexpr (std::is_same_v<T, ipc::CapId>) {
    return result->raw();
  } else if constexpr (std::is_same_v<T, memory::VirtualAddress> ||
                       std::is_same_v<T, memory::PhysicalAddress>) {
    return static_cast<std::int64_t>(result->value());
  } else {
    static_assert(std::is_integral_v<T>);
    return static_cast<std::int64_t>(*result);
  }
}

template <typename... Results>
[[nodiscard]] constexpr Error first_error(const Results&... results) noexcept {
  auto error = Error::Success;
  ((error = (error == Error::Success && !results.has_value()) ? results.error() : error), ...);
  return error;
}

[[nodiscard]] std::expected<ipc::ThreadIpcContext*, Error> caller_context() noexcept;

[[nodiscard]] std::expected<ipc::CSpace*, Error> caller_cspace() noexcept;

[[nodiscard]] memory::Quota* caller_quota() noexcept;

[[nodiscard]] std::expected<memory::vmm::AddressSpace*, Error> caller_space() noexcept;

[[nodiscard]] std::expected<ipc::CapRef<ipc::CSpace>, Error> resolve_cspace(
    ipc::CSpace& own, ipc::CapId id, ipc::CapRights required) noexcept;

[[nodiscard]] std::expected<void, Error> copy_from_user(memory::VirtualAddress from,
                                                        std::span<std::byte> out) noexcept;

[[nodiscard]] std::expected<void, Error> copy_to_user(memory::VirtualAddress to,
                                                      std::span<const std::byte> bytes) noexcept;

template <typename T>
  requires std::is_trivially_copyable_v<T>
[[nodiscard]] std::expected<void, Error> copy_to_user(memory::VirtualAddress to,
                                                      const T& value) noexcept {
  return copy_to_user(to, std::as_bytes(std::span{&value, 1}));
}

[[nodiscard]] std::expected<std::string_view, Error> copy_string_from_user(
    memory::VirtualAddress from, std::size_t length, std::span<char> out) noexcept;

[[nodiscard]] std::expected<memory::vmm::AccessFlags, Error> access_arg(
    std::uint64_t raw, memory::vmm::AccessFlags allowed) noexcept;

[[nodiscard]] std::expected<memory::vmm::PageSize, Error> page_size_arg(std::uint64_t raw) noexcept;

[[nodiscard]] std::expected<memory::vmm::CacheMode, Error> cache_mode_arg(
    std::uint64_t raw) noexcept;

[[nodiscard]] std::expected<ipc::CapRights, Error> rights_arg(std::uint64_t raw) noexcept;

[[nodiscard]] std::expected<memory::VirtualAddress, Error> hint_arg(std::uint64_t raw) noexcept;

[[nodiscard]] inline klib::Duration nanoseconds(std::uint64_t raw) noexcept {
  constexpr auto LONGEST = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
  return klib::Duration::nanoseconds(static_cast<std::int64_t>(std::min(raw, LONGEST)));
}

template <typename T>
[[nodiscard]] std::expected<ipc::Held<T>, Error> acquire_cap(
    ipc::CapId id, ipc::CapRights required = ipc::CapRights::None) noexcept {
  return caller_cspace().and_then(
      [&](const ipc::CSpace* cspace) { return cspace->template acquire<T>(id, required); });
}

template <typename T>
[[nodiscard]] std::expected<std::uint64_t, Error> resolve_badge(const ipc::Held<T>& held,
                                                                std::uint64_t requested) noexcept {
  if (ipc::has_cap_flag(held.flags, ipc::CapFlags::Badged)) {
    if (requested != 0 && requested != held.badge) [[unlikely]] {
      return std::unexpected(Error::SecurityViolation);
    }

    return held.badge;
  }

  if (requested != 0 && !ipc::has_rights(held.rights, ipc::CapRights::Mint)) [[unlikely]] {
    return std::unexpected(Error::AccessDenied);
  }

  return requested;
}

[[nodiscard]] std::expected<std::size_t, Error> size_arg(std::uint64_t raw) noexcept;
}  // namespace kernel::core::syscall
