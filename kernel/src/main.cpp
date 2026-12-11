#include <expected>
#include <maths.hpp>
#include <span>
#include <vector.hpp>

#include "boot/boot.hpp"
#include "core/cap.hpp"
#include "core/cspace.hpp"
#include "core/ipc/driver_caps.hpp"
#include "core/ipc/object_cap.hpp"
#include "core/syscall/abi.hpp"
#include "crypto/random.hpp"
#include "drivers/acpi.hpp"
#include "drivers/clock.hpp"
#include "drivers/pci.hpp"
#include "hal/hal.hpp"
#include "hal/iommu/iommu.hpp"
#include "hal/smp/percpu.hpp"
#include "hal/smp/smp.hpp"
#include "memory/memory.hpp"
#include "memory/pmm/daemon.hpp"
#include "memory/vmm/vma/vma.hpp"
#include "patch/static_call.hpp"
#include "proc/elf.hpp"
#include "proc/process.hpp"
#include "sched/reaper.hpp"
#include "sched/scheduler.hpp"
#include "sched/workqueue.hpp"
#include "utils/logger.hpp"

#ifdef EREBUS_KERNEL_TESTS
#include "ktest.hpp"
#endif

namespace kernel {
namespace {
struct EdidDimensionsMm {
  std::uint16_t width_mm{0};
  std::uint16_t height_mm{0};
};

// Extracts physical panel dimensions from an EDID 1.x base block.
[[nodiscard]] constexpr EdidDimensionsMm parse_edid_dimensions(
    std::span<const std::uint8_t> edid) noexcept {
  constexpr std::size_t EDID_BLOCK_SIZE = 128;
  constexpr std::array<std::uint8_t, 8> MAGIC = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};

  if (edid.size() < EDID_BLOCK_SIZE) {
    return {};
  }

  for (std::size_t i = 0; i < MAGIC.size(); ++i) {
    if (edid[i] != MAGIC[i]) {
      return {};
    }
  }

  std::uint8_t checksum = 0;
  for (std::size_t i = 0; i < EDID_BLOCK_SIZE; ++i) {
    checksum = static_cast<std::uint8_t>(checksum + edid[i]);
  }

  if (checksum != 0) {
    return {};
  }

  // Detailed Timing Descriptor 1 at bytes 54..71: non-zero pixel clock indicates a valid timing.
  const std::uint16_t pixel_clock =
      static_cast<std::uint16_t>(edid[54]) | (static_cast<std::uint16_t>(edid[55]) << 8);
  if (pixel_clock != 0) {
    const std::uint16_t w_mm =
        static_cast<std::uint16_t>(edid[66]) | (static_cast<std::uint16_t>(edid[68] & 0xF0) << 4);
    const std::uint16_t h_mm =
        static_cast<std::uint16_t>(edid[67]) | (static_cast<std::uint16_t>(edid[68] & 0x0F) << 8);
    if (w_mm != 0 && h_mm != 0) {
      return {.width_mm = w_mm, .height_mm = h_mm};
    }
  }

  // Fallback: bytes 21 and 22 store width/height in cm only when both are non-zero.
  if (edid[21] != 0 && edid[22] != 0) {
    return {
        .width_mm = static_cast<std::uint16_t>(edid[21] * 10),
        .height_mm = static_cast<std::uint16_t>(edid[22] * 10),
    };
  }

  return {};
}

std::expected<void, Error> populate_framebuffer(
    core::ipc::CSpace& cspace, core::syscall::BootInfo::Framebuffer& out) noexcept {
  const limine_framebuffer_response* resp = boot::framebuffer_request.response;
  if (resp == nullptr || resp->framebuffer_count == 0 || resp->framebuffers == nullptr ||
      resp->framebuffers[0] == nullptr) {
    return {};
  }

  const limine_framebuffer& fb = *resp->framebuffers[0];
  if (fb.address == nullptr || fb.memory_model != LIMINE_FRAMEBUFFER_RGB || fb.width == 0 ||
      fb.height == 0 || (fb.bpp != 16 && fb.bpp != 24 && fb.bpp != 32)) {
    utils::logger::warn("init: ignoring unsupported Limine framebuffer ({}x{} bpp={} model={})",
                        fb.width, fb.height, fb.bpp, fb.memory_model);
    return {};
  }

  const std::uint64_t min_pitch = fb.width * (fb.bpp / 8);
  if (fb.pitch < min_pitch || fb.width > ~0u || fb.height > ~0u || fb.pitch > ~0u) [[unlikely]] {
    return {};
  }

  const auto raw_bytes = klib::maths::checked_mul<std::uint64_t>(fb.pitch, fb.height);
  if (!raw_bytes || *raw_bytes == 0) [[unlikely]] {
    return {};
  }

  const auto addr = reinterpret_cast<std::uintptr_t>(fb.address);
  const std::uintptr_t hhdm = boot::hhdm_request.response->offset;
  const std::uint64_t phys_raw = addr >= hhdm ? addr - hhdm : addr;
  const std::uint64_t phys_aligned = klib::maths::align_down(phys_raw, memory::PAGE_SIZE);
  const std::uint64_t page_offset = phys_raw - phys_aligned;

  const auto span_bytes = klib::maths::checked_add(page_offset, *raw_bytes);
  const auto mapped_bytes =
      span_bytes ? klib::maths::align_up_checked(*span_bytes, memory::PAGE_SIZE) : std::nullopt;
  if (!mapped_bytes || *mapped_bytes > ~std::uint32_t{0}) [[unlikely]] {
    return std::unexpected(Error::OutOfBounds);
  }

  auto region = core::ipc::MmioRegion::create(memory::PhysicalAddress{phys_aligned}, *mapped_bytes,
                                              memory::vmm::CacheMode::WriteCombining);
  if (!region) [[unlikely]] {
    utils::logger::warn("init: failed to create framebuffer MmioRegion: {:#x}",
                        std::to_underlying(region.error()));
    return {};
  }

  constexpr auto FB_RIGHTS = core::ipc::CapRights::Read | core::ipc::CapRights::Write |
                             core::ipc::CapRights::Mint | core::ipc::CapRights::Revoke;
  const auto cap_id = cspace.insert(**region, FB_RIGHTS);
  if (!cap_id) [[unlikely]] {
    return std::unexpected(cap_id.error());
  }

  EdidDimensionsMm dims{};
  if (fb.edid != nullptr && fb.edid_size >= 128) {
    dims = parse_edid_dimensions(
        {static_cast<const std::uint8_t*>(fb.edid), static_cast<std::size_t>(fb.edid_size)});
  }

  out = core::syscall::BootInfo::Framebuffer{
      .mmio = cap_id->raw(),
      .page_offset = static_cast<std::uint32_t>(page_offset),
      .mapped_bytes = static_cast<std::uint32_t>(*mapped_bytes),
      .width = static_cast<std::uint32_t>(fb.width),
      .height = static_cast<std::uint32_t>(fb.height),
      .pitch = static_cast<std::uint32_t>(fb.pitch),
      .bpp = fb.bpp,
      .red_mask_size = fb.red_mask_size,
      .red_mask_shift = fb.red_mask_shift,
      .green_mask_size = fb.green_mask_size,
      .green_mask_shift = fb.green_mask_shift,
      .blue_mask_size = fb.blue_mask_size,
      .blue_mask_shift = fb.blue_mask_shift,
      .edid_width_mm = dims.width_mm,
      .edid_height_mm = dims.height_mm,
      .rotation = resp->revision >= 2 && fb.upright_rotation <= 3
                      ? static_cast<std::uint8_t>(fb.upright_rotation)
                      : std::uint8_t{0},
      .reserved = {},
  };

  return {};
}

std::expected<void, Error> give_ipc_context(sched::Thread& thread, void*) noexcept {
  auto cspace = core::ipc::CSpace::create_charged(thread.process()->quota());
  if (!cspace) [[unlikely]] {
    return std::unexpected(cspace.error());
  }

  return core::ipc::ThreadCap::attach(thread, cspace->get()).transform([](const auto&) {});
}

std::expected<core::ipc::CapRef<core::ipc::SharedVmObject>, Error> make_initrd_vmo(
    const limine_file& file, memory::Quota* quota) noexcept {
  if (file.address == nullptr || file.size == 0) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  if (!klib::maths::align_up_checked(file.size, memory::PAGE_SIZE)) [[unlikely]] {
    return std::unexpected(Error::InvalidArgument);
  }

  auto vmo = core::ipc::SharedVmObject::create(file.size, memory::vmm::PageSize::Size4K, quota);
  if (!vmo) [[unlikely]] {
    return vmo;
  }

  const auto* src = static_cast<const std::byte*>(file.address);
  memory::vmm::VMObject* object = (*vmo)->vm_object();
  const std::size_t pages = (*vmo)->pages();

  for (std::size_t page = 0; page < pages; ++page) {
    const auto phys = object->get_page(page);
    if (!phys) [[unlikely]] {
      return std::unexpected(phys.error());
    }

    const std::size_t offset = page * memory::PAGE_SIZE;
    const std::size_t chunk = std::min(memory::PAGE_SIZE, file.size - offset);
    auto* dest = memory::DirectMap::as<std::byte>(*phys);
    klib::memcpy(dest, src + offset, chunk);
    if (chunk < memory::PAGE_SIZE) {
      klib::memset(dest + chunk, 0, memory::PAGE_SIZE - chunk);
    }
  }

  return vmo;
}

// give_ipc_context(), plus the root task's boot information page (BootInfo), whose address goes
// in RDI. See docs/boot.md.
std::expected<void, Error> give_root_context(sched::Thread& thread, void*) noexcept {
  if (const auto given = give_ipc_context(thread, nullptr); !given) [[unlikely]] {
    return given;
  }

  using core::syscall::BootInfo;
  core::ipc::CSpace* const cspace = thread.ipc_context()->cspace();
  const auto give =
      [&](const auto& made,
          core::ipc::CapRights rights =
              core::ipc::CapRights::DriverFull) -> std::expected<std::uint32_t, Error> {
    return made.and_then([&](const auto& object) { return cspace->insert(*object, rights); })
        .transform([](const core::ipc::CapId id) { return id.raw(); });
  };

  BootInfo info{};
  info.magic = BootInfo::MAGIC;
  info.version = BootInfo::VERSION;
  info.cpu_count = hw::smp::possible_cpus();

  if (hw::iommu::status().dma_remapping) {
    const auto iommu = give(core::ipc::IommuControl::create());
    if (!iommu) [[unlikely]] {
      return std::unexpected(iommu.error());
    }

    info.iommu = *iommu;
  }

  const auto irq_control = give(core::ipc::IrqControl::create());
  const auto device_memory = give(core::ipc::DeviceMemory::create());
  const auto io_port = give(core::ipc::IoPort::create(0, core::ipc::IoPort::MAX_PORTS));
  if (!irq_control || !device_memory || !io_port) [[unlikely]] {
    const Error err = !irq_control     ? irq_control.error()
                      : !device_memory ? device_memory.error()
                                       : io_port.error();
    return std::unexpected(err);
  }

  info.irq_control = *irq_control;
  info.device_memory = *device_memory;
  info.io_port = *io_port;

  const auto* rsdp = boot::rsdp_request.response;
  if (rsdp != nullptr && rsdp->address != nullptr && boot::hhdm_request.response != nullptr) {
    const auto addr = reinterpret_cast<std::uintptr_t>(rsdp->address);
    const std::uintptr_t hhdm = boot::hhdm_request.response->offset;
    info.rsdp_phys = addr >= hhdm ? addr - hhdm : addr;
  }

  const auto fb_res = populate_framebuffer(*cspace, info.framebuffer);
  if (!fb_res) [[unlikely]] {
    return fb_res;
  }

  const auto* modules = boot::module_request.response;
  const std::span mods = (modules && modules->modules)
                             ? std::span{modules->modules, modules->module_count}
                             : std::span<limine_file* const>{};

  const limine_file* initrd_file = (mods.size() >= 2) ? mods[1] : nullptr;
  if (initrd_file && initrd_file->address && initrd_file->size > 0) {
    constexpr auto INITRD_RIGHTS =
        core::ipc::CapRights::Read | core::ipc::CapRights::Mint | core::ipc::CapRights::Revoke;

    const auto initrd =
        give(make_initrd_vmo(*initrd_file, thread.process()->quota()), INITRD_RIGHTS);
    if (!initrd) [[unlikely]] {
      return std::unexpected(initrd.error());
    }

    info.initrd = *initrd;
    info.initrd_size = initrd_file->size;
  }

  // As many pieces as there are: every window the MCFG lists, cut around what the kernel keeps.
  klib::Vector<drivers::pci::ConfigPiece> pieces;
  klib::Vector<BootInfo::PciConfig> entries;
  const std::size_t count = drivers::pci::user_config({});
  if (!pieces.resize(count) || !entries.reserve(count)) [[unlikely]] {
    return std::unexpected(Error::OutOfMemory);
  }

  (void)drivers::pci::user_config(pieces.view());
  for (const drivers::pci::ConfigPiece& piece : pieces.view()) {
    const auto mmio = give(core::ipc::MmioRegion::create(piece.base, piece.bytes));
    if (!mmio) [[unlikely]] {
      return std::unexpected(mmio.error());
    }

    (void)entries.push_back(BootInfo::PciConfig{.mmio = *mmio,
                                                .segment = piece.segment,
                                                .start_bus = piece.start_bus,
                                                .end_bus = piece.end_bus,
                                                .offset = piece.offset,
                                                .bytes = piece.bytes});
  }

  const auto pci_bytes = klib::maths::checked_mul(count, sizeof(BootInfo::PciConfig));
  const auto bytes =
      pci_bytes ? klib::maths::checked_add(sizeof(BootInfo), *pci_bytes) : std::nullopt;
  if (!bytes || *bytes > ~std::uint32_t{0}) [[unlikely]] {
    return std::unexpected(Error::OutOfMemory);
  }

  info.size = static_cast<std::uint32_t>(*bytes);
  info.pci_config_count = static_cast<std::uint32_t>(count);
  info.pci_config_offset = sizeof(BootInfo);

  // Written, then made read-only: it is what the kernel said, not something to change.
  using memory::vmm::AccessFlags;
  memory::vmm::AddressSpace* const space = thread.process()->address_space();
  const auto mapped = klib::maths::align_up_checked(*bytes, memory::PAGE_SIZE);
  if (!mapped) [[unlikely]] {
    return std::unexpected(Error::OutOfMemory);
  }

  const auto at = space->alloc(*mapped, AccessFlags::Read | AccessFlags::Write | AccessFlags::User);
  if (!at) [[unlikely]] {
    return std::unexpected(at.error());
  }

  return space->write_bytes(*at, std::as_bytes(std::span{&info, 1}))
      .and_then([&]() -> std::expected<void, Error> {
        if (entries.size() == 0) {
          return {};
        }

        return space->write_bytes(*at + info.pci_config_offset, std::as_bytes(entries.view()));
      })
      .and_then([&] { return space->protect(*at, *mapped, AccessFlags::Read | AccessFlags::User); })
      .transform([&] { thread.set_user_argument(at->value()); });
}

// Starts the first boot module in ring 3 under process 0. The test kernel waits for it, to learn
// how the user tests went; the plain kernel detaches it. Null without a module.
proc::Process* start_root_task() noexcept {
  const limine_module_response* modules = boot::module_request.response;
  if (modules == nullptr || modules->module_count == 0 || modules->modules == nullptr ||
      modules->modules[0] == nullptr) {
    utils::logger::warn("init: no root task among the boot modules, so nothing runs in ring 3\n");
    return nullptr;
  }

  const limine_file& file = *modules->modules[0];
  const std::span image{static_cast<const std::byte*>(file.address), file.size};

  const sched::UserThreadCreateOptions opts{
      .priority = sched::PriorityClass::Normal,
      .preferred_cpu = hw::percpu::id(),
      .pinned = true,
  };

  const auto spawned =
      proc::elf::spawn_from_elf("root_task", image, 0, opts, nullptr, &give_root_context, nullptr);
  if (!spawned) {
    utils::logger::fatal("init: cannot start the root task from {}: {:#x}\n", file.path,
                         std::to_underlying(spawned.error()));
  }

  utils::logger::info("init: started {} (pid {}, tid {}) from {} at {:#x}\n",
                      spawned->process->name(), spawned->process->pid(), spawned->tid, file.path,
                      spawned->image.entry.value());
  return spawned->process;
}
}  // namespace

[[noreturn]] void kmain(void* stack) {
  const memory::VirtualAddress bsp_stack{stack};

#ifdef EREBUS_KERNEL_TESTS
  // The test kernel keeps the APs for its multi-CPU tests.
  hw::smp::set_ap_main(&testing::run_on_ap);
#endif

  hw::smp::initialize(bsp_stack);

  // Who may reach memory, before any device gets DMA or an interrupt. The IOMMU needs PCI
  // configuration space for that, and nothing else of PCI, which is user space's.
  drivers::pci::initialize();
  hw::iommu::initialize();

  // The kernel's own threads, now that every CPU can run them.
  sched::reaper::initialize();
  sched::workqueue::initialize();
  core::ipc::initialize();
  memory::pmm::initialize_daemons();
  proc::initialize();
  // Faults nothing resolved go to the thread's fault endpoint first, if it has one.
  proc::set_fault_forwarder(&core::ipc::ThreadCap::forward_fault);

  utils::logger::info("Hello, World!\n");

#ifdef EREBUS_KERNEL_TESTS
  // The root task is the user test image here, which the tests start and wait for in turn.
  testing::run_all(&start_root_task);
#else
  // Nobody waits for it, so it goes when it's done rather than staying a zombie.
  if (proc::Process* const root = start_root_task()) {
    root->detach();
  }
#endif

  sched::Scheduler::enter_idle_loop();
}

extern "C" [[noreturn]] void _start() noexcept {
  boot::validate();

  hw::percpu::early_initialize();
  utils::logger::info("Hello, World!\n");
  hw::initialize();
  crypto::random::initialize();

  drivers::acpi::early_initialize();
  memory::initialize();

  drivers::SystemClock::initialize();

  if (auto res = patch::StaticCallPatcher::apply_patches(); !res) {
    utils::logger::fatal("Failed to apply static call patches: error {:#x}\n", res.error());
  }

  hw::patch_static_calls();
  memory::vmm::patch_static_calls();
  drivers::SystemClock::patch_static_calls();
  crypto::random::patch_static_calls();

  const auto bsp_rsp = memory::vmm::kernel_space()->alloc(
      KSTACK_SIZE, memory::vmm::AccessFlags::Read | memory::vmm::AccessFlags::Write |
                       memory::vmm::AccessFlags::Stack | memory::vmm::AccessFlags::Populate);
  if (!bsp_rsp) {
    utils::logger::fatal("Failed to allocate BSP stack! error : {}\n",
                         std::to_underlying(bsp_rsp.error()));
  }

  const memory::VirtualAddress stack = *bsp_rsp + KSTACK_SIZE;
  hw::execute_on_new_stack(stack.value(), stack.as<void>(), kmain);
  // WARNING: Don't add anything here. The kernel has jumped to kmain() and will
  // continue executing from there.
}
}  // namespace kernel
