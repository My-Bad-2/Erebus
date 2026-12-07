#include "rt/elf.hpp"

#include <elf.h>

#include <maths.hpp>

#include "string.h"
#include "sys/syscalls.hpp"

namespace user::rt::elf {
namespace {
constexpr std::size_t PAGE_SIZE = 4096;

[[nodiscard]] sys::Result<sys::AccessFlags> segment_access(std::uint32_t flags) noexcept {
  if ((flags & (PF_W | PF_X)) == (PF_W | PF_X)) [[unlikely]] {
    return std::unexpected(sys::Error::SecurityViolation);
  }

  sys::AccessFlags access = sys::AccessFlags::None;
  if ((flags & PF_R) != 0) {
    access = access | sys::AccessFlags::Read;
  }

  if ((flags & PF_W) != 0) {
    access = access | sys::AccessFlags::Write;
  }

  if ((flags & PF_X) != 0) {
    access = access | sys::AccessFlags::Execute;
  }

  return access;
}

[[nodiscard]] sys::Result<void> load_segment(sys::CapId child_proc,
                                             std::span<const std::byte> image,
                                             const Elf64_Phdr& phdr) noexcept {
  if (phdr.p_memsz == 0) {
    return {};
  }

  if (phdr.p_filesz > phdr.p_memsz || phdr.p_offset > image.size() ||
      phdr.p_filesz > image.size() - phdr.p_offset) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidAlignment);
  }

  auto access = segment_access(phdr.p_flags);
  if (!access) [[unlikely]] {
    return std::unexpected(access.error());
  }

  const std::uint64_t seg_base = ulib::maths::align_down(phdr.p_vaddr, PAGE_SIZE);
  const std::uint64_t page_off = phdr.p_vaddr - seg_base;
  const auto span = ulib::maths::checked_add(page_off, phdr.p_memsz);
  if (!span) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  const auto seg_bytes = ulib::maths::align_up_checked(*span, PAGE_SIZE);
  if (!seg_bytes) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  const auto vmo = sys::cap::create_vmo(*seg_bytes);
  if (!vmo) [[unlikely]] {
    return std::unexpected(vmo.error());
  }

  // Copy file payload into the freshly zeroed VmObject from our own address space.
  if (phdr.p_filesz > 0) {
    auto staging = sys::mem::map_object(*vmo, sys::AccessFlags::ReadWrite);
    if (!staging) [[unlikely]] {
      (void)sys::cap::remove(sys::NULL_CAP, *vmo);
      return std::unexpected(staging.error());
    }

    auto* dst = static_cast<std::byte*>(*staging) + page_off;
    ulib::memcpy(dst, image.data() + phdr.p_offset, phdr.p_filesz);
    (void)sys::mem::unmap(*staging);
  }

  // Map into the child at its exact link address with final W^X permissions.
  auto* target_addr = reinterpret_cast<void*>(seg_base);
  const auto mapped = sys::mem::map_object(*vmo, *access, 0, 0, target_addr, child_proc);
  (void)sys::cap::remove(sys::NULL_CAP, *vmo);

  if (!mapped) [[unlikely]] {
    return std::unexpected(mapped.error());
  }

  if (*mapped != target_addr) [[unlikely]] {
    (void)sys::mem::unmap(*mapped, child_proc);
    return std::unexpected(sys::Error::InvalidState);
  }

  return {};
}

constexpr bool is_valid_elf(const Elf64_Ehdr& ehdr) noexcept {
  constexpr std::string_view kElfMagic =
      "\x7F"
      "ELF";
  const std::string_view magic(reinterpret_cast<const char*>(ehdr.e_ident), 4);

  // 1. Validate identification bytes
  if (magic != kElfMagic || ehdr.e_ident[EI_CLASS] != ELFCLASS64 ||
      ehdr.e_ident[EI_DATA] != ELFDATA2LSB || ehdr.e_ident[EI_VERSION] != EV_CURRENT) {
    return false;
  }

  // 2. Validate architecture and binary type
  if (ehdr.e_type != ET_EXEC || ehdr.e_machine != EM_X86_64) {
    return false;
  }

  // 3. Validate program headers and entry point
  return ehdr.e_phentsize >= sizeof(Elf64_Phdr) && ehdr.e_phnum > 0 && ehdr.e_entry != 0;
}
}  // namespace

sys::Result<Spawned> spawn(std::string_view name, std::span<const std::byte> image,
                           std::uint64_t arg) noexcept {
  if (image.size() < sizeof(Elf64_Ehdr)) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  Elf64_Ehdr ehdr{};
  ulib::memcpy(&ehdr, image.data(), sizeof(ehdr));

  if (!is_valid_elf(ehdr)) {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  const auto ph_bytes = ulib::maths::checked_mul(static_cast<std::uint64_t>(ehdr.e_phnum),
                                                 static_cast<std::uint64_t>(ehdr.e_phentsize));
  if (!ph_bytes || ehdr.e_phoff > image.size() || *ph_bytes > image.size() - ehdr.e_phoff)
      [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  const auto proc = sys::proc::create(name);
  if (!proc) [[unlikely]] {
    return std::unexpected(proc.error());
  }

  const auto abort_child = [&] {
    (void)sys::proc::exit(-1, *proc);
    (void)sys::cap::remove(sys::NULL_CAP, *proc);
  };

  for (std::uint16_t i = 0; i < ehdr.e_phnum; ++i) {
    Elf64_Phdr phdr{};
    const std::size_t off = (ehdr.e_phoff + i * ehdr.e_phentsize);
    ulib::memcpy(&phdr, image.data() + off, sizeof(phdr));

    if (phdr.p_type != PT_LOAD) {
      continue;
    }

    if (const auto loaded = load_segment(*proc, image, phdr); !loaded) [[unlikely]] {
      abort_child();
      return std::unexpected(loaded.error());
    }
  }

  const auto entry_fn = reinterpret_cast<void (*)(std::uint64_t)>(ehdr.e_entry);
  const auto thread = sys::thread::spawn(name, entry_fn, arg, *proc);
  if (!thread) [[unlikely]] {
    abort_child();
    return std::unexpected(thread.error());
  }

  return Spawned{
      .process = *proc,
      .thread = *thread,
      .entry = ehdr.e_entry,
  };
}
}  // namespace user::rt::elf