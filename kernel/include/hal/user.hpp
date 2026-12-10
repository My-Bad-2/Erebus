#pragma once

#include <cstddef>
#include <cstdint>

#include "hal/interrupts/interrupts.hpp"
#include "hal/smp/gdt.hpp"
#include "memory/address.hpp"
#include "memory/memory.hpp"
#include "memory/vmm/pagemap/features.hpp"
#include "patch/static_call.hpp"

namespace kernel::hw::user {
inline constexpr std::uint16_t CODE_SELECTOR =
    std::to_underlying(gdt::with_rpl(gdt::Selector::UserCode, gdt::PrivilegeLevel::Ring3));
inline constexpr std::uint16_t DATA_SELECTOR =
    std::to_underlying(gdt::with_rpl(gdt::Selector::UserData, gdt::PrivilegeLevel::Ring3));
inline constexpr std::uint64_t INITIAL_RFLAGS = 0x202;

[[nodiscard, gnu::always_inline]] inline std::uintptr_t lower_half_end() noexcept {
  return memory::vmm::g_paging_features.lower_half_end;
}

[[nodiscard, gnu::always_inline]] inline std::uintptr_t user_space_end() noexcept {
  return lower_half_end() - memory::PAGE_SIZE;
}

[[nodiscard]] inline bool is_user_address(const memory::VirtualAddress addr) noexcept {
  return addr.value() >= memory::PAGE_SIZE && addr.value() < user_space_end();
}

[[nodiscard]] inline bool is_user_range(const memory::VirtualAddress addr,
                                        const std::size_t size) noexcept {
  return size == 0 || (is_user_address(addr) && size <= user_space_end() - addr.value());
}

struct ResumeFrame {
  interrupts::RegisterContext regs;
  std::uint64_t rip;
  std::uint64_t rsp;
  std::uint64_t rflags;
};

[[nodiscard]] constexpr std::uint64_t user_rflags(const std::uint64_t rflags) noexcept {
  constexpr std::uint64_t USER_CHANGEABLE = 0x0000'0000'0024'0DD5;  // CF PF AF ZF SF TF DF OF AC ID
  return (rflags & USER_CHANGEABLE) | INITIAL_RFLAGS;
}

// Requires: interrupts are off, and GS is the kernel's. The thread is a user thread whose address
// space is loaded, with its GS base in IA32_KERNEL_GS_BASE.
[[noreturn]] void enter(memory::VirtualAddress pc, memory::VirtualAddress sp,
                        std::uint64_t arg) noexcept;

// Requires: as for enter(), and frame.rip and frame.rsp are canonical lower-half addresses: a
// return to anything else would fault before ring 3, with the user's GS already loaded.
[[noreturn]] void resume(const ResumeFrame& frame) noexcept;
DECLARE_STATIC_CALL(void, clear_ac);

// Requires: in the kernel, with interrupts off or the thread otherwise unable to move.
DECLARE_STATIC_CALL(std::uint64_t, read_user_gs_base);
DECLARE_STATIC_CALL(void, write_user_gs_base, std::uint64_t base);
[[nodiscard, gnu::always_inline]] inline std::uint64_t read_gs_base() noexcept {
  return read_user_gs_base();
}

[[gnu::always_inline]] inline void write_gs_base(const std::uint64_t base) noexcept {
  write_user_gs_base(base);
}

[[nodiscard]] bool can_change_bases() noexcept;
DECLARE_STATIC_CALL(std::uint32_t, read_pkru);
}  // namespace kernel::hw::user
