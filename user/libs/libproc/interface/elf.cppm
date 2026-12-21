module;

#include <elf.h>

export module erebus.proc:elf;

import std;
import erebus.libc;
export import erebus.base;
export import erebus.sys;

export namespace user::rt::elf {
struct Spawned {
  sys::CapId process{sys::NULL_CAP};
  sys::CapId thread{sys::NULL_CAP};
  std::uint64_t entry{0};
};

// Validates an ELF64 image and maps all PT_LOAD segments into an existing child process.
// Returns the ELF entry point virtual address on success.
[[nodiscard]] sys::Result<std::uint64_t> load_into(sys::CapId child_proc,
                                                   std::span<const std::byte> image) noexcept;

// Loads a static ELF64 image into a new child process (W^X PT_LOAD segments) and starts its initial
// thread at e_entry with `arg` in RDI.
[[nodiscard]] sys::Result<Spawned> spawn(std::string_view name, std::span<const std::byte> image,
                                         std::uint64_t arg = 0) noexcept;
}  // namespace user::rt::elf