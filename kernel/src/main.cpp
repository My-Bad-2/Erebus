#include <expected>
#include <span>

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
#include "utils/maths.hpp"
#include "utils/vector.hpp"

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

// give_ipc_context(), plus the root task's boot information page (BootInfo), whose address goes
// in RDI. See docs/boot.md.
std::expected<void, Error> give_root_context(sched::Thread& thread, void*) noexcept {
  if (const auto given = give_ipc_context(thread, nullptr); !given) [[unlikely]] {
    return given;
  }

  using core::syscall::BootInfo;
  core::ipc::CSpace* const cspace = thread.ipc_context()->cspace();
  const auto give = [&](const auto& made) -> std::expected<std::uint32_t, Error> {
    return made
        .and_then([&](const auto& object) {
          return cspace->insert(*object, core::ipc::CapRights::DriverFull);
        })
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
  if (!irq_control || !device_memory) [[unlikely]] {
    return std::unexpected(!irq_control ? irq_control.error() : device_memory.error());
  }

  info.irq_control = *irq_control;
  info.device_memory = *device_memory;

  // As many pieces as there are: every window the MCFG lists, cut around what the kernel keeps.
  utils::Vector<drivers::pci::ConfigPiece> pieces;
  utils::Vector<BootInfo::PciConfig> entries;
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

  const std::size_t bytes = sizeof(BootInfo) + count * sizeof(BootInfo::PciConfig);
  if (bytes > ~std::uint32_t{0}) [[unlikely]] {
    return std::unexpected(Error::OutOfMemory);
  }

  info.size = static_cast<std::uint32_t>(bytes);
  info.pci_config_count = static_cast<std::uint32_t>(count);
  info.pci_config_offset = sizeof(BootInfo);

  // Written, then made read-only: it is what the kernel said, not something to change.
  using memory::vmm::AccessFlags;
  memory::vmm::AddressSpace* const space = thread.process()->address_space();
  const std::size_t mapped = utils::maths::align_up(bytes, memory::PAGE_SIZE);
  const auto at = space->alloc(mapped, AccessFlags::Read | AccessFlags::Write | AccessFlags::User);
  if (!at) [[unlikely]] {
    return std::unexpected(at.error());
  }

  return space->write_bytes(*at, std::as_bytes(std::span{&info, 1}))
      .and_then([&]() -> std::expected<void, Error> {
        if (entries.size() == 0) {
          return {};
        }

        return space->write_bytes(
            *at + static_cast<memory::VirtualAddress::OffsetType>(info.pci_config_offset),
            std::as_bytes(entries.view()));
      })
      .and_then([&] { return space->protect(*at, mapped, AccessFlags::Read | AccessFlags::User); })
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
