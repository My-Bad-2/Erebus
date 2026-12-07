#include "rt/elf.hpp"

#include <elf.h>
#include <string.h>

#include <array>
#include <bit>
#include <maths.hpp>
#include <optional>

#include "sys/syscalls.hpp"

namespace user::rt::elf {
namespace {
constexpr std::size_t PAGE_SIZE = 4096;
constexpr std::uint64_t USER_MIN_ADDR = PAGE_SIZE;
constexpr std::uint64_t USER_MAX_ADDR = 0x0000'8000'0000'0000ull;
constexpr std::size_t MAX_LOAD_SEGMENTS = 32;

struct ValidatedSegment {
  Elf64_Phdr phdr{};
  std::uint64_t seg_base{0};
  std::uint64_t seg_end{0};
  sys::AccessFlags access{sys::AccessFlags::None};
};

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
                                             const ValidatedSegment& seg) noexcept {
  const Elf64_Phdr& phdr = seg.phdr;
  const std::uint64_t page_off = phdr.p_vaddr - seg.seg_base;
  const std::size_t seg_bytes = static_cast<std::size_t>(seg.seg_end - seg.seg_base);

  const auto vmo = sys::cap::create_vmo(seg_bytes);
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
  auto* target_addr = reinterpret_cast<void*>(seg.seg_base);
  const auto mapped = sys::mem::map_object(*vmo, seg.access, 0, 0, target_addr, child_proc);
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

  if (magic != kElfMagic || ehdr.e_ident[EI_CLASS] != ELFCLASS64 ||
      ehdr.e_ident[EI_DATA] != ELFDATA2LSB || ehdr.e_ident[EI_VERSION] != EV_CURRENT) {
    return false;
  }

  if (ehdr.e_type != ET_EXEC || ehdr.e_machine != EM_X86_64 || ehdr.e_version != EV_CURRENT) {
    return false;
  }

  return ehdr.e_ehsize >= sizeof(Elf64_Ehdr) && ehdr.e_phentsize >= sizeof(Elf64_Phdr) &&
         ehdr.e_phnum > 0 && ehdr.e_entry >= USER_MIN_ADDR && ehdr.e_entry < USER_MAX_ADDR;
}
}  // namespace

sys::Result<std::uint64_t> load_into(sys::CapId child_proc,
                                     std::span<const std::byte> image) noexcept {
  if (child_proc.is_null() || image.size() < sizeof(Elf64_Ehdr)) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  Elf64_Ehdr ehdr{};
  ulib::memcpy(&ehdr, image.data(), sizeof(ehdr));

  if (!is_valid_elf(ehdr)) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  const auto ph_bytes =
      ulib::maths::checked_mul(std::size_t{ehdr.e_phnum}, std::size_t{ehdr.e_phentsize});
  const auto ph_end =
      ph_bytes ? ulib::maths::checked_add(std::size_t{ehdr.e_phoff}, *ph_bytes) : std::nullopt;
  if (!ph_end || *ph_end > image.size()) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  std::array<ValidatedSegment, MAX_LOAD_SEGMENTS> segments{};
  std::size_t load_count = 0;
  bool entry_in_segment = false;
  bool entry_executable = false;

  for (std::uint16_t i = 0; i < ehdr.e_phnum; ++i) {
    Elf64_Phdr phdr{};
    const std::size_t off = ehdr.e_phoff + std::size_t{i} * ehdr.e_phentsize;
    ulib::memcpy(&phdr, image.data() + off, sizeof(phdr));

    if (phdr.p_type != PT_LOAD) {
      continue;
    }

    if (phdr.p_filesz > phdr.p_memsz || phdr.p_offset > image.size() ||
        phdr.p_filesz > image.size() - phdr.p_offset) [[unlikely]] {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    if (phdr.p_memsz == 0) {
      continue;
    }

    if (phdr.p_align > 1) {
      const auto align = phdr.p_align;

      if (align > 1) {
        const bool is_power_of_two = std::has_single_bit(align);
        const bool is_congruent = ((phdr.p_vaddr ^ phdr.p_offset) & (align - 1)) == 0;

        if (!is_power_of_two || !is_congruent) [[unlikely]] {
          return std::unexpected(sys::Error::InvalidAlignment);
        }
      }
    }

    auto access = segment_access(phdr.p_flags);
    if (!access) [[unlikely]] {
      return std::unexpected(access.error());
    }

    const std::uint64_t seg_base = ulib::maths::align_down(phdr.p_vaddr, PAGE_SIZE);
    const auto vaddr_end = ulib::maths::checked_add(phdr.p_vaddr, phdr.p_memsz);
    const auto seg_end =
        vaddr_end ? ulib::maths::align_up_checked(*vaddr_end, PAGE_SIZE) : std::nullopt;
    if (!seg_end || seg_base < USER_MIN_ADDR || *seg_end > USER_MAX_ADDR) [[unlikely]] {
      return std::unexpected(sys::Error::OutOfBounds);
    }

    for (std::size_t j = 0; j < load_count; ++j) {
      if (seg_base < segments[j].seg_end && *seg_end > segments[j].seg_base) [[unlikely]] {
        return std::unexpected(sys::Error::AlreadyMapped);
      }
    }

    if (load_count >= MAX_LOAD_SEGMENTS) [[unlikely]] {
      return std::unexpected(sys::Error::OutOfMemory);
    }

    if (ehdr.e_entry >= phdr.p_vaddr && ehdr.e_entry < *vaddr_end) {
      entry_in_segment = true;
      entry_executable = (phdr.p_flags & PF_X) != 0;
    }

    segments[load_count++] = ValidatedSegment{
        .phdr = phdr,
        .seg_base = seg_base,
        .seg_end = *seg_end,
        .access = *access,
    };
  }

  if (load_count == 0 || !entry_in_segment) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  if (!entry_executable) [[unlikely]] {
    return std::unexpected(sys::Error::SecurityViolation);
  }

  for (std::size_t i = 0; i < load_count; ++i) {
    if (const auto loaded = load_segment(child_proc, image, segments[i]); !loaded) [[unlikely]] {
      for (std::size_t j = 0; j < i; ++j) {
        (void)sys::mem::unmap(reinterpret_cast<void*>(segments[j].seg_base), child_proc);
      }

      return std::unexpected(loaded.error());
    }
  }

  return ehdr.e_entry;
}

sys::Result<Spawned> spawn(std::string_view name, std::span<const std::byte> image,
                           std::uint64_t arg) noexcept {
  const auto proc = sys::proc::create(name);
  if (!proc) [[unlikely]] {
    return std::unexpected(proc.error());
  }

  const auto abort_child = [&] {
    (void)sys::proc::exit(-1, *proc);
    (void)sys::cap::remove(sys::NULL_CAP, *proc);
  };

  const auto entry = load_into(*proc, image);
  if (!entry) [[unlikely]] {
    abort_child();
    return std::unexpected(entry.error());
  }

  const auto entry_fn = reinterpret_cast<void (*)(std::uint64_t)>(*entry);
  auto thread = sys::thread::spawn(name, entry_fn, arg, *proc);
  if (!thread) [[unlikely]] {
    abort_child();
    return std::unexpected(thread.error());
  }

  return Spawned{
      .process = *proc,
      .thread = *thread,
      .entry = *entry,
  };
}
}  // namespace user::rt::elf