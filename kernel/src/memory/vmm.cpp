module;

#include <boot/limine.h>

#include <macros/bitfield.hpp>

module erebus.kernel;

import :base;
import std;
import :devices;
import :hal_core;
import :hal_cpu_io;
import :hal_drivers;
import :hal_patch_irq;
import :heap_rcu;
import :pagemap_detail;
import :percpu;
import :pmm;
import :sched_core;
import :sched_sync;
import :thread;
import :vm;
import :vma;

extern "C" {
extern std::uint8_t __image_base[];
extern std::uint8_t __limine_requests_start[];
extern std::uint8_t __limine_requests_end[];
extern std::uint8_t __text_start[];
extern std::uint8_t __text_end[];
extern std::uint8_t __rodata_start[];
extern std::uint8_t __data_start[];
extern std::uint8_t __bss_end[];
extern std::uint8_t __init_start[];
extern std::uint8_t __init_end[];
}

namespace kernel::memory::vmm {
namespace {
AddressSpace* g_kernel_space{nullptr};
constexpr std::uintptr_t KERNEL_VMA_HEAP_ADDR{0xFFFFC00000000000};
std::atomic<UserSpaceLookup> g_user_space_lookup{nullptr};

// Register blocks the kernel claimed for good. Lookups take no lock: a block is written before
// the count covering it goes up, and none is removed. The lock orders claims.
struct DeviceBlock {
  std::uint64_t start;
  std::uint64_t end;
};

struct DeviceBlockChunk {
  static constexpr std::size_t CHUNK_SIZE = 16;
  std::array<DeviceBlock, CHUNK_SIZE> blocks{};
  std::atomic<std::size_t> count{0};
  std::atomic<DeviceBlockChunk*> next{nullptr};
};

constinit DeviceBlockChunk g_first_device_chunk{};
DeviceBlockChunk* g_tail_device_chunk{&g_first_device_chunk};
utils::TicketSpinlock g_device_blocks_lock{};

[[nodiscard]] constexpr CacheMode determine_cache_mode(std::uint64_t limine_type) noexcept {
  switch (limine_type) {
    case LIMINE_MEMMAP_USABLE:
    case LIMINE_MEMMAP_ACPI_RECLAIMABLE:
    case LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE:
    case LIMINE_MEMMAP_EXECUTABLE_AND_MODULES:
      return CacheMode::WriteBack;
    case LIMINE_MEMMAP_FRAMEBUFFER:
      return CacheMode::WriteCombining;
    case LIMINE_MEMMAP_ACPI_NVS:
    case LIMINE_MEMMAP_RESERVED:
    case LIMINE_MEMMAP_RESERVED_MAPPED:
    default:
      return CacheMode::UncacheableMinus;
  }
}

struct PageFaultErrorCode {
 private:
  std::uint32_t m_data;

 public:
  explicit PageFaultErrorCode(std::uint32_t data) noexcept : m_data(data) {}

  BF_BIT_RO(present, 0)
  BF_BIT_RO(write, 1)
  BF_BIT_RO(user, 2)
  BF_BIT_RO(reserved_violation, 3)
  BF_BIT_RO(instruction_fetch, 4)
  BF_BIT_RO(protection_key, 5)
  BF_BIT_RO(shadow_stack, 6)
};

class PageFaultDispatcher {
  hw::interrupts::InterruptRegistration m_registration;
  static constexpr std::uint8_t PF_VECTOR =
      std::to_underlying(hw::interrupts::InterruptVector::PageFault);

  static hw::interrupts::InterruptStatus isr_trampoline(const hw::interrupts::Event& event,
                                                        void* ctx) noexcept {
    auto* self = static_cast<PageFaultDispatcher*>(ctx);
    return self->dispatch(event);
  }

  hw::interrupts::InterruptStatus dispatch(const hw::interrupts::Event& event) noexcept {
    using namespace hw::interrupts;

    auto fault_addr = VirtualAddress{event.payload};
    PageFaultErrorCode error_code{event.error_code};

    // Reserved bits mean corrupt page tables, and a protection key or shadow stack refusal would
    // repeat forever if retried like a stale TLB entry.
    if (error_code.get_reserved_violation() || error_code.get_protection_key() ||
        error_code.get_shadow_stack()) [[unlikely]] {
      return InterruptStatus::Unhandled;
    }

    // The upper half is the kernel's, for the kernel only. The lower half is the user's, and only
    // user code takes faults there: with SMAP, the kernel cannot even look at a page that is.
    AddressSpace* curr_space = nullptr;
    if (fault_addr.is_upper_half()) {
      curr_space = error_code.get_user() ? nullptr : kernel_space();
    } else if (error_code.get_user()) {
      UserSpaceLookup lookup = g_user_space_lookup.load(std::memory_order_acquire);
      curr_space = lookup != nullptr ? lookup() : nullptr;
    }

    if (curr_space == nullptr) [[unlikely]] {
      return InterruptStatus::Unhandled;
    }

    AccessFlags fault_type = error_code.get_write() ? AccessFlags::Write : AccessFlags::Read;

    if (error_code.get_user()) {
      fault_type |= AccessFlags::User;
    }

    if (error_code.get_instruction_fetch()) {
      fault_type |= AccessFlags::Execute;
    }

    // The address space lock may be held by a CPU waiting for our answer to a TLB shootdown, so
    // give the faulting context its interrupts back while we work.
    bool reenable = hw::RFlags{event.rflags}.get_interrupt_flag();
    if (reenable) {
      hw::irq::enable();
    }

    auto res = curr_space->handle_page_fault(fault_addr, fault_type);

    if (reenable) {
      hw::irq::disable();
    }

    return res ? InterruptStatus::Handled : InterruptStatus::Unhandled;
  }

 public:
  constexpr PageFaultDispatcher() noexcept
      : m_registration(&PageFaultDispatcher::isr_trampoline, this) {}

  void install() noexcept {
    hw::interrupts::InterruptManager::register_handler(PF_VECTOR, &m_registration);
  }
};

PageFaultDispatcher pf_dispatcher;

void map_or_die(PageMap& pagemap, VirtualAddress virt, PhysicalAddress phys, std::size_t size,
                AccessFlags flags, CacheMode cache) noexcept {
  if (auto res = pagemap.map_range(virt, phys, size, flags, cache); !res) [[unlikely]] {
    utils::logger::fatal("VMM: failed to map {} -> {} ({} bytes): error {}\n", virt, phys, size,
                         std::to_underlying(res.error()));
  }
}
}  // namespace

AddressSpace* kernel_space() noexcept { return g_kernel_space; }

void set_user_space_lookup(UserSpaceLookup lookup) noexcept {
  g_user_space_lookup.store(lookup, std::memory_order_release);
}

std::expected<VirtualAddress, Error> map_device_registers(PhysicalAddress phys,
                                                          std::size_t size) noexcept {
  if (size == 0) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  PhysicalAddress base = phys.align_down(PAGE_SIZE);
  std::size_t offset = phys.value() - base.value();
  auto unaligned_span = klib::maths::checked_add(offset, size);
  auto span =
      unaligned_span ? klib::maths::align_up_checked(*unaligned_span, PAGE_SIZE) : std::nullopt;
  if (!span) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  auto end = base.checked_add(*span);
  if (!end) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  // Claim before mapping, so no capability to the registers can be made once the kernel can touch
  // them. A block that can't be claimed isn't mapped; one that can't be mapped stays claimed.
  {
    utils::IrqSaveGuard guard{g_device_blocks_lock};
    DeviceBlockChunk* tail = g_tail_device_chunk;
    std::size_t count = tail->count.load(std::memory_order_relaxed);
    if (count == DeviceBlockChunk::CHUNK_SIZE) [[unlikely]] {
      auto* next = static_cast<DeviceBlockChunk*>(
          heap::kmalloc(sizeof(DeviceBlockChunk), alignof(DeviceBlockChunk)));
      if (next == nullptr) [[unlikely]] {
        return std::unexpected(Error::OutOfMemory);
      }

      std::construct_at(next);
      tail->next.store(next, std::memory_order_release);
      tail = next;
      g_tail_device_chunk = next;
      count = 0;
    }

    tail->blocks[count] = DeviceBlock{.start = base.value(), .end = end->value()};
    tail->count.store(count + 1, std::memory_order_release);
  }

  return g_kernel_space->map_mmio(base, *span).transform([offset](VirtualAddress va) {
    return va + static_cast<VirtualAddress::OffsetType>(offset);
  });
}

bool is_kernel_device(PhysicalAddress phys, std::size_t size) noexcept {
  std::uint64_t start = phys.value();
  std::uint64_t end = size > ~start ? ~0ul : start + size;
  for (const DeviceBlockChunk* chunk = &g_first_device_chunk; chunk != nullptr;
       chunk = chunk->next.load(std::memory_order_acquire)) {
    std::size_t count = chunk->count.load(std::memory_order_acquire);
    for (std::size_t i = 0; i < count; ++i) {
      if (start < chunk->blocks[i].end && chunk->blocks[i].start < end) {
        return true;
      }
    }
  }

  return false;
}

void initialize(std::span<limine_memmap_entry*> memmap) noexcept {
  initialize_hw();
  AddressSpace::initialize();

  g_kernel_space = new AddressSpace(VirtualAddress{KERNEL_VMA_HEAP_ADDR});
  if (!g_kernel_space->pagemap().has_root()) {
    utils::logger::fatal("vmm: no memory for the kernel's page tables\n");
  }

  PageMap& kernel_pagemap = g_kernel_space->pagemap();

  // Direct map of everything the firmware told us about. Entries are sorted and do not overlap,
  // but rounding to pages can make neighbours share a page; the first entry gets it.
  constexpr AccessFlags hhdm_flags = AccessFlags::Read | AccessFlags::Write;
  PhysicalAddress mapped_until{};

  for (const limine_memmap_entry* entry : memmap) {
    if (entry->type == LIMINE_MEMMAP_BAD_MEMORY) {
      continue;
    }

    auto phys_base = std::max(PhysicalAddress{entry->base}.align_down(PAGE_SIZE), mapped_until);
    auto phys_end = PhysicalAddress{entry->base + entry->length}.align_up(PAGE_SIZE);

    if (phys_base >= phys_end) {
      continue;
    }

    map_or_die(kernel_pagemap, DirectMap::phys_to_virt(phys_base), phys_base,
               static_cast<std::size_t>(phys_end - phys_base), hhdm_flags,
               determine_cache_mode(entry->type));
    mapped_until = phys_end;
  }

  DirectMap::initialize(DirectMap::base(), mapped_until.value());

  std::uint64_t kernel_phys_base = boot::executable_address_request.response->physical_base;
  std::uint64_t kernel_virt_base = boot::executable_address_request.response->virtual_base;

  auto map_kernel_section = [&](std::uint8_t* start, std::uint8_t* end, AccessFlags flags) {
    auto start_v = VirtualAddress(start).align_down(PAGE_SIZE);
    auto end_v = VirtualAddress(end).align_up(PAGE_SIZE);

    if (start_v >= end_v) {
      return;
    }

    auto phys_start = PhysicalAddress{start_v.value() - kernel_virt_base + kernel_phys_base};
    map_or_die(kernel_pagemap, start_v, phys_start, static_cast<std::size_t>(end_v - start_v),
               flags, CacheMode::WriteBack);
  };

  map_kernel_section(__limine_requests_start, __limine_requests_end,
                     AccessFlags::Read | AccessFlags::Write);
  map_kernel_section(__text_start, __text_end, AccessFlags::Read | AccessFlags::Execute);
  map_kernel_section(__rodata_start, __data_start, AccessFlags::Read);
  map_kernel_section(__data_start, __bss_end, AccessFlags::Read | AccessFlags::Write);
  map_kernel_section(__init_start, __init_end, AccessFlags::Read);

  hw::percpu::pcid_manager().load(&kernel_pagemap);
  pf_dispatcher.install();
  rmap::initialize();
}
}  // namespace kernel::memory::vmm
