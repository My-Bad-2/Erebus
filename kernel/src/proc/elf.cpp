#include "proc/elf.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <expected>

#include "crypto/random.hpp"
#include "hal/user.hpp"
#include "memory/heap.hpp"
#include "memory/memory.hpp"
#include "memory/vmm/vma/vma.hpp"
#include "utils/maths.hpp"

namespace kernel::proc::elf {
namespace {
using memory::PAGE_SIZE;
using memory::VirtualAddress;
using memory::vmm::AccessFlags;

constexpr Elf64_Sxword TAG_RELRSZ = 35;
constexpr Elf64_Sxword TAG_RELR = 36;
constexpr Elf64_Sxword TAG_RELRENT = 37;

constexpr std::size_t MAX_LOAD_SEGMENTS = 16;

// Anywhere 2 MiB aligned in [4 MiB, 4 MiB + 64 GiB), keeping page zero unmapped and staying below
// default user heap/mmap allocations.
constexpr std::uintptr_t PIE_LOW = std::uintptr_t{4} << 20;
constexpr std::uintptr_t PIE_SPAN = std::uintptr_t{64} << 30;
constexpr std::uintptr_t PIE_ALIGN = std::uintptr_t{2} << 20;
static_assert(PIE_LOW + PIE_SPAN < USER_SPACE_BASE);

constexpr AccessFlags LOADING = AccessFlags::User | AccessFlags::Read | AccessFlags::Write;

struct Segment {
  std::uint64_t vaddr;
  std::uint64_t memsz;
  std::uint64_t offset;
  std::uint64_t filesz;
  AccessFlags access;
};

struct Plan {
  std::array<Segment, MAX_LOAD_SEGMENTS> segments{};
  std::size_t count{0};
  std::uint64_t low{~std::uint64_t{0}};
  std::uint64_t high{0};
  std::uint64_t max_align{PAGE_SIZE};
  const Elf64_Phdr* dynamic{nullptr};
  const Elf64_Phdr* tls{nullptr};
  const Elf64_Phdr* relro{nullptr};
  const Elf64_Phdr* phdr{nullptr};
};

struct ValidatedImage {
  const Elf64_Ehdr* ehdr;
  std::span<const Elf64_Phdr> phdrs;
};

struct Mapped {
  VirtualAddress base{};
  std::size_t size{0};
  AccessFlags access{};
};

template <typename T>
[[nodiscard]] auto view(const std::span<const std::byte> image, const std::uint64_t offset,
                        const std::uint64_t count) noexcept
    -> std::expected<std::span<const T>, Error> {
  const auto bytes = utils::maths::checked_mul(count, std::uint64_t{sizeof(T)});
  if (!bytes) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  const auto end = utils::maths::checked_add(offset, *bytes);
  if (!end || *end > image.size()) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  const std::byte* const at = image.data() + offset;
  if (reinterpret_cast<std::uintptr_t>(at) % alignof(T) != 0) [[unlikely]] {
    return std::unexpected(Error::InvalidAlignment);
  }

  return std::span{reinterpret_cast<const T*>(at), static_cast<std::size_t>(count)};
}

[[nodiscard]] constexpr auto access_of(std::uint32_t p_flags) noexcept
    -> std::expected<AccessFlags, Error> {
  if ((p_flags & (PF_W | PF_X)) == (PF_W | PF_X)) [[unlikely]] {
    return std::unexpected(Error::SecurityViolation);
  }

  auto access = AccessFlags::User;
  if ((p_flags & PF_R) != 0) {
    access = access | AccessFlags::Read;
  }

  if ((p_flags & PF_W) != 0) {
    access = access | AccessFlags::Write;
  }

  if ((p_flags & PF_X) != 0) {
    access = access | AccessFlags::Execute;
  }

  return access;
}

[[nodiscard]] bool range_in_segment(const Segment& seg, std::uint64_t vaddr, std::uint64_t size,
                                    bool page_rounded = false) noexcept {
  std::uint64_t base = page_rounded ? utils::maths::align_down(seg.vaddr, PAGE_SIZE) : seg.vaddr;
  const std::uint64_t end = page_rounded ? utils::maths::align_up(seg.vaddr + seg.memsz, PAGE_SIZE)
                                         : (seg.vaddr + seg.memsz);
  const std::uint64_t limit = end - base;
  return vaddr >= base && vaddr - base <= limit && size <= limit - (vaddr - base);
}

[[nodiscard]] bool is_in_image(const Plan& plan, std::uint64_t vaddr, std::uint64_t size,
                               bool require_writable_only, bool page_rounded = false) noexcept {
  for (std::size_t i = 0; i < plan.count; ++i) {
    const Segment& s = plan.segments[i];
    if (!range_in_segment(s, vaddr, size, page_rounded)) {
      continue;
    }

    if (require_writable_only && (!memory::vmm::has_flag(s.access, AccessFlags::Write) ||
                                  memory::vmm::has_flag(s.access, AccessFlags::Execute))) {
      return false;
    }

    return true;
  }

  return false;
}

[[nodiscard]] auto add_segment(Plan& plan, const Elf64_Phdr& ph,
                               std::span<const std::byte> image) noexcept
    -> std::expected<void, Error> {
  if (ph.p_align > 1 && !std::has_single_bit(ph.p_align)) [[unlikely]] {
    return std::unexpected(Error::InvalidAlignment);
  }

  if (ph.p_align > 1 && (ph.p_vaddr % ph.p_align) != (ph.p_offset % ph.p_align)) [[unlikely]] {
    return std::unexpected(Error::InvalidAlignment);
  }

  const auto access = access_of(ph.p_flags);
  if (!access) [[unlikely]] {
    return std::unexpected(access.error());
  }

  const auto vend = utils::maths::checked_add(ph.p_vaddr, ph.p_memsz);
  const auto file_end = utils::maths::checked_add(ph.p_offset, ph.p_filesz);
  if (ph.p_filesz > ph.p_memsz || !vend) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  if (!file_end || *file_end > image.size()) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  if (ph.p_memsz == 0) {
    return {};
  }

  if (plan.count == MAX_LOAD_SEGMENTS) [[unlikely]] {
    return std::unexpected(Error::NotImplemented);
  }

  const std::uint64_t first_page = utils::maths::align_down(ph.p_vaddr, PAGE_SIZE);
  const auto end_page = utils::maths::align_up_checked(*vend, PAGE_SIZE);
  if (!end_page || (plan.count != 0 && first_page < plan.high)) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  plan.segments[plan.count++] = Segment{
      .vaddr = ph.p_vaddr,
      .memsz = ph.p_memsz,
      .offset = ph.p_offset,
      .filesz = ph.p_filesz,
      .access = *access,
  };

  plan.low = std::min(plan.low, first_page);
  plan.high = *end_page;
  plan.max_align = std::max(plan.max_align, ph.p_align);
  return {};
}

[[nodiscard]] auto make_plan(std::span<const Elf64_Phdr> phdrs,
                             std::span<const std::byte> image) noexcept
    -> std::expected<Plan, Error> {
  Plan plan;
  for (const Elf64_Phdr& ph : phdrs) {
    switch (ph.p_type) {
      case PT_LOAD:
        if (const auto added = add_segment(plan, ph, image); !added) [[unlikely]] {
          return std::unexpected(added.error());
        }
        break;

      case PT_INTERP:
        return std::unexpected(Error::NotImplemented);

      case PT_GNU_STACK:
        if ((ph.p_flags & PF_X) != 0) [[unlikely]] {
          return std::unexpected(Error::SecurityViolation);
        }
        break;

      case PT_DYNAMIC:
        if (plan.dynamic != nullptr) [[unlikely]] {
          return std::unexpected(Error::InvalidArgument);
        }
        plan.dynamic = &ph;
        break;

      case PT_TLS:
        if (plan.tls != nullptr) [[unlikely]] {
          return std::unexpected(Error::InvalidArgument);
        }
        plan.tls = &ph;
        break;

      case PT_GNU_RELRO:
        if (plan.relro != nullptr) [[unlikely]] {
          return std::unexpected(Error::InvalidArgument);
        }
        plan.relro = &ph;
        break;

      case PT_PHDR:
        if (plan.phdr != nullptr) [[unlikely]] {
          return std::unexpected(Error::InvalidArgument);
        }
        plan.phdr = &ph;
        break;

      default:
        break;
    }
  }

  if (plan.count == 0) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  return plan;
}

[[nodiscard]] auto choose_bias(const Elf64_Ehdr& ehdr, const Plan& plan,
                               VirtualAddress pie_base) noexcept
    -> std::expected<std::uintptr_t, Error> {
  std::uint64_t base = plan.low;
  if (ehdr.e_type == ET_DYN) {
    if (!pie_base.is_null()) {
      const std::uint64_t required = std::max<std::uint64_t>(PAGE_SIZE, plan.max_align);
      if (!pie_base.is_aligned(required)) [[unlikely]] {
        return std::unexpected(Error::InvalidAlignment);
      }

      base = pie_base.value();
    } else {
      const std::uint64_t align = std::max<std::uint64_t>(PIE_ALIGN, plan.max_align);
      const std::uint64_t low = utils::maths::align_up(PIE_LOW, align);
      if (low >= PIE_LOW + PIE_SPAN || align > PIE_SPAN - (low - PIE_LOW)) [[unlikely]] {
        return std::unexpected(Error::InvalidAlignment);
      }

      const std::uint64_t slots = (PIE_LOW + PIE_SPAN - low) / align;
      base = low + crypto::random::below(slots) * align;
    }
  }

  if (!hw::user::is_user_range(VirtualAddress{base}, plan.high - plan.low)) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  return base - plan.low;
}

[[nodiscard]] auto file_offset_of(const Plan& plan, std::uint64_t vaddr,
                                  std::uint64_t size) noexcept
    -> std::expected<std::uint64_t, Error> {
  for (std::size_t i = 0; i < plan.count; ++i) {
    const Segment& s = plan.segments[i];
    if (vaddr >= s.vaddr && vaddr - s.vaddr <= s.filesz && size <= s.filesz - (vaddr - s.vaddr)) {
      return s.offset + (vaddr - s.vaddr);
    }
  }

  return std::unexpected(Error::OutOfBounds);
}

// Patches 64-bit words of the mapped image a page at a time.
class Patcher {
 public:
  explicit Patcher(memory::vmm::AddressSpace& space) noexcept : m_space(space) {}
  ~Patcher() noexcept { memory::heap::kfree(m_page); }

  Patcher(const Patcher&) = delete;
  Patcher& operator=(const Patcher&) = delete;

  [[nodiscard]] std::expected<void, Error> set(const std::uint64_t address,
                                               const std::uint64_t value) noexcept {
    return word(address).transform([value](std::uint64_t* slot) { *slot = value; });
  }

  [[nodiscard]] std::expected<void, Error> add(const std::uint64_t address,
                                               const std::uint64_t delta) noexcept {
    return word(address).transform([delta](std::uint64_t* slot) { *slot += delta; });
  }

  [[nodiscard]] std::expected<void, Error> flush() noexcept {
    if (!m_dirty) {
      return {};
    }

    m_dirty = false;
    return m_space.write_bytes(VirtualAddress{m_base}, std::span{m_page, PAGE_SIZE});
  }

 private:
  [[nodiscard]] std::expected<std::uint64_t*, Error> word(const std::uint64_t address) noexcept {
    if (address % sizeof(std::uint64_t) != 0) [[unlikely]] {
      return std::unexpected(Error::InvalidAlignment);
    }

    const std::uint64_t base = utils::maths::align_down(address, PAGE_SIZE);
    if (base != m_base || m_page == nullptr) {
      if (const auto flushed = flush(); !flushed) [[unlikely]] {
        return std::unexpected(flushed.error());
      }

      if (m_page == nullptr) {
        m_page = static_cast<std::byte*>(memory::heap::kmalloc(PAGE_SIZE, PAGE_SIZE));
        if (m_page == nullptr) [[unlikely]] {
          return std::unexpected(Error::OutOfMemory);
        }
      }

      if (const auto read = m_space.read_bytes(VirtualAddress{base}, std::span{m_page, PAGE_SIZE});
          !read) [[unlikely]] {
        m_base = ~std::uint64_t{0};
        return std::unexpected(read.error());
      }

      m_base = base;
    }

    m_dirty = true;
    return reinterpret_cast<std::uint64_t*>(m_page + (address - base));
  }

  memory::vmm::AddressSpace& m_space;
  std::byte* m_page{nullptr};
  std::uint64_t m_base{~std::uint64_t{0}};
  bool m_dirty{false};
};

[[nodiscard]] auto relocate(memory::vmm::AddressSpace& space,
                            const std::span<const std::byte> image, const Plan& plan,
                            const std::uintptr_t bias) noexcept -> std::expected<void, Error> {
  const Elf64_Phdr& dynamic = *plan.dynamic;
  if (dynamic.p_filesz % sizeof(Elf64_Dyn) != 0) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  const auto entries =
      view<Elf64_Dyn>(image, dynamic.p_offset, dynamic.p_filesz / sizeof(Elf64_Dyn));
  if (!entries) [[unlikely]] {
    return std::unexpected(entries.error());
  }

  std::uint64_t rela = 0;
  std::uint64_t rela_size = 0;
  std::uint64_t rela_entry = sizeof(Elf64_Rela);
  std::uint64_t relr = 0;
  std::uint64_t relr_size = 0;
  std::uint64_t relr_entry = sizeof(Elf64_Xword);
  for (const Elf64_Dyn& entry : *entries) {
    if (entry.d_tag == DT_NULL) {
      break;
    }

    const std::uint64_t value = entry.d_un.d_val;
    switch (entry.d_tag) {
      case DT_RELA:
        rela = value;
        break;
      case DT_RELASZ:
        rela_size = value;
        break;
      case DT_RELAENT:
        rela_entry = value;
        break;
      case TAG_RELR:
        relr = value;
        break;
      case TAG_RELRSZ:
        relr_size = value;
        break;
      case TAG_RELRENT:
        relr_entry = value;
        break;
      case DT_TEXTREL:
        return std::unexpected(Error::SecurityViolation);
      case DT_FLAGS:
        if ((value & DF_TEXTREL) != 0) [[unlikely]] {
          return std::unexpected(Error::SecurityViolation);
        }
        break;
      case DT_NEEDED:
        return std::unexpected(Error::NotImplemented);
      case DT_RELSZ:
      case DT_PLTRELSZ:
        if (value != 0) [[unlikely]] {
          return std::unexpected(Error::NotImplemented);
        }
        break;
      default:
        break;
    }
  }

  if (rela_entry != sizeof(Elf64_Rela) || rela_size % sizeof(Elf64_Rela) != 0 ||
      relr_entry != sizeof(Elf64_Xword) || relr_size % sizeof(Elf64_Xword) != 0) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  Patcher patcher{space};

  if (rela_size != 0) {
    const auto at = file_offset_of(plan, rela, rela_size);
    const auto relas = at.and_then([&](const std::uint64_t offset) {
      return view<Elf64_Rela>(image, offset, rela_size / sizeof(Elf64_Rela));
    });
    if (!relas) [[unlikely]] {
      return std::unexpected(relas.error());
    }

    for (const Elf64_Rela& r : *relas) {
      switch (ELF64_R_TYPE(r.r_info)) {
        case R_X86_64_NONE:
          break;
        case R_X86_64_RELATIVE: {
          if (ELF64_R_SYM(r.r_info) != 0) [[unlikely]] {
            return std::unexpected(Error::InvalidArgument);
          }

          if (!is_in_image(plan, r.r_offset, sizeof(std::uint64_t), true)) [[unlikely]] {
            return std::unexpected(Error::SecurityViolation);
          }

          const auto target = utils::maths::checked_add(r.r_offset, std::uint64_t{bias});
          if (!target) [[unlikely]] {
            return std::unexpected(Error::OutOfBounds);
          }

          if (const auto done = patcher.set(*target, bias + r.r_addend); !done) [[unlikely]] {
            return done;
          }
          break;
        }
        default:
          return std::unexpected(Error::NotImplemented);
      }
    }
  }

  if (relr_size != 0) {
    const auto at = file_offset_of(plan, relr, relr_size);
    const auto words = at.and_then([&](const std::uint64_t offset) {
      return view<Elf64_Xword>(image, offset, relr_size / sizeof(Elf64_Xword));
    });

    if (!words) [[unlikely]] {
      return std::unexpected(words.error());
    }

    bool has_base = false;
    std::uint64_t where_linked = 0;
    for (const Elf64_Xword word : *words) {
      if ((word & 1) == 0) {
        if (!is_in_image(plan, word, sizeof(std::uint64_t), true)) [[unlikely]] {
          return std::unexpected(Error::SecurityViolation);
        }

        const auto target = utils::maths::checked_add(word, std::uint64_t{bias});
        if (!target) [[unlikely]] {
          return std::unexpected(Error::OutOfBounds);
        }

        if (const auto done = patcher.add(*target, bias); !done) [[unlikely]] {
          return done;
        }

        const auto next = utils::maths::checked_add(word, std::uint64_t{sizeof(std::uint64_t)});
        if (!next) [[unlikely]] {
          return std::unexpected(Error::OutOfBounds);
        }

        where_linked = *next;
        has_base = true;
        continue;
      }

      if (!has_base) [[unlikely]] {
        return std::unexpected(Error::InvalidArgument);
      }

      for (std::uint64_t bits = word >> 1, at_linked = where_linked; bits != 0; bits >>= 1) {
        if ((bits & 1) != 0) {
          if (!is_in_image(plan, at_linked, sizeof(std::uint64_t), true)) [[unlikely]] {
            return std::unexpected(Error::SecurityViolation);
          }

          const auto target = utils::maths::checked_add(at_linked, std::uint64_t{bias});
          if (!target) [[unlikely]] {
            return std::unexpected(Error::OutOfBounds);
          }

          if (const auto done = patcher.add(*target, bias); !done) [[unlikely]] {
            return done;
          }
        }

        if (bits > 1) {
          const auto stepped =
              utils::maths::checked_add(at_linked, std::uint64_t{sizeof(std::uint64_t)});
          if (!stepped) [[unlikely]] {
            return std::unexpected(Error::OutOfBounds);
          }

          at_linked = *stepped;
        }
      }

      const auto next =
          utils::maths::checked_add(where_linked, std::uint64_t{63 * sizeof(std::uint64_t)});
      if (!next) [[unlikely]] {
        return std::unexpected(Error::OutOfBounds);
      }

      where_linked = *next;
    }
  }

  return patcher.flush();
}

[[nodiscard]] bool is_executable(const Plan& plan, const std::uint64_t vaddr) noexcept {
  for (std::size_t i = 0; i < plan.count; ++i) {
    const Segment& s = plan.segments[i];
    if (memory::vmm::has_flag(s.access, AccessFlags::Execute) && vaddr >= s.vaddr &&
        vaddr - s.vaddr < s.memsz) {
      return true;
    }
  }

  return false;
}

[[nodiscard]] auto validate_internal(const std::span<const std::byte> image) noexcept
    -> std::expected<ValidatedImage, Error> {
  const auto header = view<Elf64_Ehdr>(image, 0, 1);
  if (!header) [[unlikely]] {
    return std::unexpected(header.error());
  }

  const Elf64_Ehdr& ehdr = header->front();
  const bool valid_magic = klib::memcmp(ehdr.e_ident, ELFMAG, SELFMAG) == 0;

  const bool valid_ident = valid_magic && ehdr.e_ident[EI_CLASS] == ELFCLASS64 &&
                           ehdr.e_ident[EI_DATA] == ELFDATA2LSB &&
                           ehdr.e_ident[EI_VERSION] == EV_CURRENT;

  const bool valid_arch = ehdr.e_version == EV_CURRENT && ehdr.e_machine == EM_X86_64 &&
                          (ehdr.e_type == ET_EXEC || ehdr.e_type == ET_DYN);

  const bool valid_layout = ehdr.e_ehsize >= sizeof(Elf64_Ehdr) && ehdr.e_ehsize <= image.size() &&
                            ehdr.e_phnum > 0 && ehdr.e_phnum != PN_XNUM &&
                            ehdr.e_phentsize == sizeof(Elf64_Phdr);

  if (!valid_ident || !valid_arch || !valid_layout) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  const auto phdrs = view<Elf64_Phdr>(image, ehdr.e_phoff, ehdr.e_phnum);
  if (!phdrs) [[unlikely]] {
    return std::unexpected(phdrs.error());
  }

  return ValidatedImage{.ehdr = &ehdr, .phdrs = *phdrs};
}

struct ThreadNote {
  Process::ThreadSetup setup;
  void* context;
  sched::ThreadId tid{sched::INVALID_THREAD_ID};
};

std::expected<void, Error> note_thread(sched::Thread& thread, void* const raw) noexcept {
  auto& note = *static_cast<ThreadNote*>(raw);
  note.tid = thread.tid();
  return note.setup != nullptr ? note.setup(thread, note.context) : std::expected<void, Error>{};
}
}  // namespace

auto validate(const std::span<const std::byte> image) noexcept
    -> std::expected<const Elf64_Ehdr*, Error> {
  return validate_internal(image).transform([](const ValidatedImage& v) { return v.ehdr; });
}

auto load(memory::vmm::AddressSpace& space, const std::span<const std::byte> image,
          const VirtualAddress pie_base) noexcept -> std::expected<LoadedImage, Error> {
  const auto validated = validate_internal(image);
  if (!validated) [[unlikely]] {
    return std::unexpected(validated.error());
  }

  const Elf64_Ehdr& ehdr = *validated->ehdr;
  const auto plan = make_plan(validated->phdrs, image);
  if (!plan) [[unlikely]] {
    return std::unexpected(plan.error());
  }

  const auto bias = choose_bias(ehdr, *plan, pie_base);
  if (!bias) [[unlikely]] {
    return std::unexpected(bias.error());
  }

  if (!is_executable(*plan, ehdr.e_entry)) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  const bool is_pie = ehdr.e_type == ET_DYN;

  std::uint64_t tls_vaddr = 0;
  if (plan->tls != nullptr) {
    const Elf64_Phdr& tls = *plan->tls;
    if (tls.p_align > 1 && !std::has_single_bit(tls.p_align)) [[unlikely]] {
      return std::unexpected(Error::InvalidAlignment);
    }

    const auto tls_mend = utils::maths::checked_add(tls.p_vaddr, tls.p_memsz);
    const auto tls_fend = utils::maths::checked_add(tls.p_offset, tls.p_filesz);
    const auto tls_biased = utils::maths::checked_add(tls.p_vaddr, std::uint64_t{*bias});
    if (tls.p_filesz > tls.p_memsz || !tls_mend || !tls_biased ||
        !utils::maths::checked_add(*tls_mend, std::uint64_t{*bias})) [[unlikely]] {
      return std::unexpected(Error::InvalidArgument);
    }

    if (!tls_fend || *tls_fend > image.size()) [[unlikely]] {
      return std::unexpected(Error::OutOfBounds);
    }

    if (tls.p_filesz != 0 && !is_in_image(*plan, tls.p_vaddr, tls.p_filesz, false)) [[unlikely]] {
      return std::unexpected(Error::OutOfBounds);
    }

    tls_vaddr = *tls_biased;
  }

  std::uint64_t phdr_vaddr = 0;
  if (plan->phdr != nullptr) {
    const std::uint64_t phdrs_bytes = static_cast<std::uint64_t>(ehdr.e_phnum) * ehdr.e_phentsize;
    const auto biased_phdr = utils::maths::checked_add(plan->phdr->p_vaddr, std::uint64_t{*bias});
    if (!biased_phdr || !is_in_image(*plan, plan->phdr->p_vaddr, phdrs_bytes, false)) [[unlikely]] {
      return std::unexpected(Error::OutOfBounds);
    }

    phdr_vaddr = *biased_phdr;
  }

  std::uint64_t relro_start = 0;
  std::uint64_t relro_end = 0;
  if (plan->relro != nullptr) {
    const auto linked_end = utils::maths::checked_add(plan->relro->p_vaddr, plan->relro->p_memsz);
    const auto biased_start = utils::maths::checked_add(plan->relro->p_vaddr, std::uint64_t{*bias});
    const auto biased_end =
        linked_end ? utils::maths::checked_add(*linked_end, std::uint64_t{*bias}) : std::nullopt;
    if (!linked_end || !biased_start || !biased_end ||
        (plan->relro->p_memsz != 0 &&
         !is_in_image(*plan, plan->relro->p_vaddr, plan->relro->p_memsz, true, true)))
        [[unlikely]] {
      return std::unexpected(Error::OutOfBounds);
    }

    relro_start = utils::maths::align_down(*biased_start, PAGE_SIZE);
    relro_end = utils::maths::align_down(*biased_end, PAGE_SIZE);
  }

  std::array<Mapped, MAX_LOAD_SEGMENTS> mapped{};
  std::size_t mapped_count = 0;
  const auto fail = [&](const Error error) -> std::expected<LoadedImage, Error> {
    while (mapped_count != 0) {
      (void)space.free(mapped[--mapped_count].base);
    }

    return std::unexpected(error);
  };

  for (std::size_t i = 0; i < plan->count; ++i) {
    const Segment& s = plan->segments[i];
    const std::uint64_t first_page = utils::maths::align_down(s.vaddr, PAGE_SIZE);
    const std::size_t size = utils::maths::align_up(s.vaddr + s.memsz, PAGE_SIZE) - first_page;

    const auto base =
        space.alloc(size, LOADING, memory::vmm::CacheMode::WriteBack, memory::vmm::PageSize::Size4K,
                    memory::vmm::VMAType::Anonymous, 0, VirtualAddress{first_page + *bias});
    if (!base) [[unlikely]] {
      return fail(base.error());
    }

    mapped[mapped_count++] = Mapped{.base = *base, .size = size, .access = s.access};

    if (s.filesz != 0) {
      const auto copied =
          space.write_bytes(VirtualAddress{s.vaddr + *bias}, image.subspan(s.offset, s.filesz));
      if (!copied) [[unlikely]] {
        return fail(copied.error());
      }
    }
  }

  if (is_pie && plan->dynamic != nullptr) {
    if (const auto relocated = relocate(space, image, *plan, *bias); !relocated) [[unlikely]] {
      return fail(relocated.error());
    }
  }

  for (std::size_t i = 0; i < mapped_count; ++i) {
    if (mapped[i].access != LOADING) {
      if (const auto done = space.protect(mapped[i].base, mapped[i].size, mapped[i].access); !done)
          [[unlikely]] {
        return fail(done.error());
      }
    }
  }

  if (plan->relro != nullptr && relro_start < relro_end) {
    if (const auto done = space.protect(VirtualAddress{relro_start}, relro_end - relro_start,
                                        AccessFlags::User | AccessFlags::Read);
        !done) [[unlikely]] {
      return fail(done.error());
    }
  }

  LoadedImage result{
      .entry = VirtualAddress{ehdr.e_entry + *bias},
      .image_base = VirtualAddress{plan->low + *bias},
      .image_end = VirtualAddress{plan->high + *bias},
      .phdr_vaddr = VirtualAddress{phdr_vaddr},
      .phnum = ehdr.e_phnum,
      .phent_size = ehdr.e_phentsize,
      .load_bias = *bias,
      .is_pie = is_pie,
  };

  if (plan->phdr == nullptr) {
    for (std::size_t i = 0; i < plan->count; ++i) {
      const Segment& s = plan->segments[i];
      const std::uint64_t table = static_cast<std::uint64_t>(ehdr.e_phnum) * ehdr.e_phentsize;
      if (ehdr.e_phoff >= s.offset && ehdr.e_phoff - s.offset <= s.filesz &&
          table <= s.filesz - (ehdr.e_phoff - s.offset)) {
        result.phdr_vaddr = VirtualAddress{s.vaddr + (ehdr.e_phoff - s.offset) + *bias};
        break;
      }
    }
  }

  if (plan->tls != nullptr) {
    result.tls = TlsTemplate{
        .address = VirtualAddress{tls_vaddr},
        .file_size = plan->tls->p_filesz,
        .memory_size = plan->tls->p_memsz,
        .alignment = plan->tls->p_align,
    };
  }

  return result;
}

auto spawn_from_elf(const std::string_view name, const std::span<const std::byte> image,
                    const std::uint64_t arg, const sched::UserThreadCreateOptions& opts,
                    Process* const parent, const Process::ThreadSetup setup,
                    void* const setup_context) noexcept -> std::expected<SpawnedProcess, Error> {
  const auto created = Process::create(name, parent);
  if (!created) [[unlikely]] {
    return std::unexpected(created.error());
  }

  Process* const process = *created;
  const auto fail = [&](const Error error) -> std::expected<SpawnedProcess, Error> {
    process->discard();
    return std::unexpected(error);
  };

  memory::vmm::AddressSpace* const space = process->address_space();
  if (space == nullptr) [[unlikely]] {
    return fail(Error::InvalidState);
  }

  const auto loaded = load(*space, image);
  if (!loaded) [[unlikely]] {
    return fail(loaded.error());
  }

  ThreadNote note{.setup = setup, .context = setup_context};
  const auto thread = process->spawn_thread(name, loaded->entry, arg, opts, &note_thread, &note);
  if (!thread) [[unlikely]] {
    return fail(thread.error());
  }

  return SpawnedProcess{.process = process, .tid = note.tid, .image = *loaded};
}
}  // namespace kernel::proc::elf
