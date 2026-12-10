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
