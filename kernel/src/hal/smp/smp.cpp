#include "hal/smp/smp.hpp"

#include <algorithm>
#include <chrono.hpp>
#include <cstddef>
#include <memory>

#include "hal/apic/ioapic.hpp"
#include "hal/fpu.hpp"
#include "hal/hal.hpp"
#include "hal/interrupts/interrupts.hpp"
#include "hal/smp/ipi.hpp"
#include "hal/smp/percpu.hpp"
#include "hal/syscall.hpp"
#include "hal/timer/timer.hpp"
#include "internal.hpp"
#include "memory/heap.hpp"
#include "memory/memory.hpp"
#include "memory/pmm.hpp"
#include "memory/pmm/bootstrap.hpp"
#include "memory/vmm/vma/vma.hpp"
#include "sched/scheduler.hpp"
#include "sched/thread.hpp"
#include "utils/logger.hpp"
#include "utils/maths.hpp"
#include "utils/rcu/rcu.hpp"

namespace kernel::hw::smp {
namespace detail {
CpuEntry* g_cpus = nullptr;
std::atomic<std::uint64_t>* g_online_mask = nullptr;
std::uint32_t g_mask_words = 0;
std::atomic<std::uint32_t> g_online_count{0};
PerNumaNode** g_nodes = nullptr;
std::uint32_t g_node_count = 1;

std::uint32_t g_possible = 1;
std::uint32_t g_reported = 1;
}  // namespace detail

namespace {
using namespace klib::literals;
using detail::g_cpus;
using detail::g_online_count;
using detail::g_online_mask;
using detail::g_possible;
using detail::g_reported;

constexpr std::size_t AP_STACK_SIZE = KSTACK_SIZE;
constexpr std::size_t EXCEPTION_STACK_SIZE = 2 * memory::PAGE_SIZE;

constexpr auto AP_BOOT_TIMEOUT = 5_s;
bool g_cluster_dest = false;

memory::VirtualAddress g_lapic_mmio{};
std::uint64_t g_kernel_cr3 = 0;

void (*g_ap_main)() noexcept = nullptr;

// Calls `fn(id, info)` for every AP we use, with the dense ID it gets.
template <typename Fn>
void for_each_ap(const limine_mp_response* resp, Fn&& fn) noexcept {
  std::uint32_t id = 1;
  for (std::uint64_t i = 0; i < resp->cpu_count && id < g_possible; ++i) {
    limine_mp_info* info = resp->cpus[i];
    if (info->lapic_id != resp->bsp_lapic_id) {
      fn(id++, info);
    }
  }
}

[[nodiscard]] memory::VirtualAddress alloc_stack(std::size_t size, std::uint32_t cpu) noexcept {
  using memory::vmm::AccessFlags;
  const auto base = memory::vmm::kernel_space()->alloc(
      size, AccessFlags::Read | AccessFlags::Write | AccessFlags::Stack | AccessFlags::Populate);
  if (!base) {
    utils::logger::fatal("SMP: out of memory for the stacks of CPU {}\n", cpu);
  }

  return *base + size;
}

void build_registry(const limine_mp_response* resp) noexcept {
  const std::uint32_t words = utils::maths::div_round_up(g_possible, 64u);

  auto* cpus = static_cast<CpuEntry*>(
      memory::heap::kmalloc(sizeof(CpuEntry) * g_possible, alignof(CpuEntry)));
  auto* mask = static_cast<std::atomic<std::uint64_t>*>(memory::heap::kmalloc(
      sizeof(std::atomic<std::uint64_t>) * words, std::hardware_destructive_interference_size));
  if (!cpus || !mask) {
    utils::logger::fatal("SMP: out of memory for the registry of {} CPUs\n", g_possible);
  }

  std::uninitialized_default_construct_n(cpus, g_possible);
  std::uninitialized_value_construct_n(mask, words);

  cpus[0].area = percpu::self();
  if (resp) {
    cpus[0].apic_id = resp->bsp_lapic_id;
    for (std::uint64_t i = 0; i < resp->cpu_count; ++i) {
      if (resp->cpus[i]->lapic_id == resp->bsp_lapic_id) {
        cpus[0].acpi_uid = resp->cpus[i]->processor_id;
      }
    }

    for_each_ap(resp, [cpus](const std::uint32_t id, const limine_mp_info* info) {
      cpus[id].apic_id = info->lapic_id;
      cpus[id].acpi_uid = info->processor_id;
    });
  }

  g_online_mask = mask;
  detail::g_mask_words = words;
  g_cpus = cpus;
}

void build_numa_nodes() noexcept {
  const std::uint32_t nodes = std::max(memory::pmm::g_topology.active_nodes(), 1u);
  constexpr auto order = static_cast<std::uint8_t>(std::bit_width(
      (utils::maths::align_up(sizeof(PerNumaNode), memory::PAGE_SIZE) >> memory::PAGE_SHIFT_4KB) -
      1));

  auto* table = static_cast<PerNumaNode**>(memory::heap::kmalloc(sizeof(PerNumaNode*) * nodes));
  if (!table) {
    utils::logger::fatal("SMP: out of memory for the table of {} NUMA nodes\n", nodes);
  }

  for (std::uint32_t node = 0; node < nodes; ++node) {
    const auto block =
        memory::pmm::alloc_pages_on_node(node, memory::pmm::PageMobility::Unmovable, order);
    if (!block) {
      utils::logger::fatal("SMP: out of memory for NUMA node {}\n", node);
    }

    table[node] = new (memory::DirectMap::phys_to_virt(*block).as<PerNumaNode>()) PerNumaNode();
    table[node]->numa_id = node;
  }

  detail::g_nodes = table;
  detail::g_node_count = nodes;
}

void prepare_stacks(PerCpu* cpu, std::uint32_t id) noexcept {
  // Each with the CPU's PerCpu at its top, for the entry to find the GS base by (gdt.hpp).
  const auto ist_stack = [cpu, id] {
    const memory::VirtualAddress top =
        alloc_stack(EXCEPTION_STACK_SIZE, id) - gdt::IST_STACK_RESERVE;
    *top.as<PerCpu*>() = cpu;
    return top;
  };

  cpu->gdt_table.set_kernel_stack(cpu->stack_top)
      .set_interrupt_stack(gdt::DOUBLE_FAULT_IST, ist_stack())
      .set_interrupt_stack(gdt::NMI_IST, ist_stack())
      .set_interrupt_stack(gdt::MACHINE_CHECK_IST, ist_stack())
      .set_interrupt_stack(gdt::DEBUG_IST, ist_stack());
}

void bring_up_local(PerCpu* cpu) noexcept {
  CpuEntry& e = g_cpus[cpu->topology.get_cpu_id()];

  syscall::initialize();
  interrupts::initialize(cpu->stack_top, cpu->gdt_table.interrupt_stack(gdt::NMI_IST),
                         cpu->gdt_table.interrupt_stack(gdt::MACHINE_CHECK_IST),
                         cpu->gdt_table.interrupt_stack(gdt::DOUBLE_FAULT_IST));

  cpu->lapic.initialize(g_lapic_mmio, true);
  if (apic::io_apic_manager.supports_directed_eoi()) {
    cpu->lapic.enable_directed_eoi(true);
  }

  for (std::uint8_t lint = 0; lint < 2; ++lint) {
    if ((e.nmi_lints >> lint) & 1) {
      cpu->lapic.configure_nmi(
          lint == 0 ? apic::Reg::LvtLint0 : apic::Reg::LvtLint1,
          ((e.nmi_active_low >> lint) & 1) ? apic::PinPolarity::Low : apic::PinPolarity::High);
    }
  }

  if (cpu->lapic.id() != e.apic_id) [[unlikely]] {
    utils::logger::warn("SMP: CPU {} was listed with APIC ID {} but has {}\n",
                        cpu->topology.get_cpu_id(), e.apic_id, cpu->lapic.id());
  }

  e.apic_id = cpu->lapic.id();
  e.logical_dest = cpu->lapic.logical_id();

  timer::initialize_cpu();
  fpu::initialize();
}

void adopt_boot_stack(const PerCpu* cpu) noexcept {
  const std::uint32_t id = cpu->topology.get_cpu_id();
  const auto thread =
      sched::Thread::adopt_boot_thread(id, cpu->stack_top - KSTACK_SIZE, KSTACK_SIZE);
  if (!thread) {
    utils::logger::fatal("SMP: no thread for CPU {}: {:#x}\n", id,
                         std::to_underlying(thread.error()));
  }
}

[[nodiscard]] bool go_online(std::uint32_t cpu, CpuState from) noexcept {
  if (!g_cpus[cpu].state.compare_exchange_strong(from, CpuState::Online,
                                                 std::memory_order_seq_cst)) {
    return false;
  }

  g_online_mask[cpu / 64].fetch_or(1ul << (cpu % 64), std::memory_order_seq_cst);
  g_online_count.fetch_add(1, std::memory_order_seq_cst);

  // The TLB may still hold entries from before, so drop them all.
  std::atomic_thread_fence(std::memory_order_seq_cst);
  memory::vmm::tlb::ShootdownCoordinator::cpu_online();
  return true;
}

[[noreturn]] void ap_main(PerCpu* cpu) noexcept {
  initialize_secondary();
  memory::vmm::initialize_hw();
  percpu::install(cpu);

  // Load the kernel map again through the PCID manager so this CPU's bookkeeping matches what CR3
  // really holds.
  percpu::pcid_manager().load(&memory::vmm::kernel_space()->pagemap());
  cpu->info = profile_manager.register_cpu();

  bring_up_local(cpu);
  adopt_boot_stack(cpu);
  sched::Scheduler::initialize_cpu();

  const std::uint32_t id = percpu::id();
  if (!go_online(id, CpuState::Booting)) {
    dead_loop();
  }

  irq::enable();

  utils::logger::info("CPU {} online (APIC ID {}, node {})\n", id, g_cpus[id].apic_id,
                      g_cpus[id].numa_node);

  if (g_ap_main != nullptr) {
    g_ap_main();
  }

  sched::Scheduler::enter_idle_loop();
}

void ap_entry(limine_mp_info* info) noexcept {
  auto* cpu = reinterpret_cast<PerCpu*>(info->extra_argument);

  // The per-CPU area is only mapped in the kernel's page tables.
  write::cr3(CR3{g_kernel_cr3});
  execute_on_new_stack(cpu->stack_top.value(), cpu,
                       [](void* arg) { ap_main(static_cast<PerCpu*>(arg)); });
}

std::uint32_t start_aps(const limine_mp_response* resp) noexcept {
  if (!resp) {
    return 0;
  }

  g_kernel_cr3 = CR3::build_legacy(memory::vmm::kernel_space()->pagemap().root_phys()).raw();

  std::uint32_t started = 0;
  for_each_ap(resp, [&started](const std::uint32_t id, limine_mp_info* info) {
    using memory::vmm::AccessFlags;
    const auto area = memory::vmm::kernel_space()->alloc(
        sizeof(PerCpu), AccessFlags::Read | AccessFlags::Write | AccessFlags::Populate);
    if (!area) {
      utils::logger::fatal("SMP: out of memory for the per-CPU area of CPU {}\n", id);
    }

    CpuEntry& e = g_cpus[id];
    auto cpu = new (area->as<PerCpu>()) PerCpu();
    cpu->topology = CpuTopology{}.with_cpu_id(id).with_numa_node(e.numa_node);
    cpu->numa_node = node_area(e.numa_node);
    cpu->stack_top = alloc_stack(AP_STACK_SIZE, id);
    prepare_stacks(cpu, id);

    e.area = cpu;
    e.state.store(CpuState::Booting, std::memory_order_relaxed);

    // The AP starts as soon as it sees its entry point, so publish everything above first.
    info->extra_argument = reinterpret_cast<std::uint64_t>(cpu);
    __atomic_store_n(&info->goto_address, &ap_entry, __ATOMIC_RELEASE);
    ++started;
  });

  return started;
}

void wait_for_aps(const std::uint32_t started) noexcept {
  const bool all_up = detail::spin_until(
      [started] { return g_online_count.load(std::memory_order_acquire) == started + 1; },
      AP_BOOT_TIMEOUT);

  if (all_up) {
    return;
  }

  for (std::uint32_t cpu = 1; cpu < g_possible; ++cpu) {
    auto expected = CpuState::Booting;
    if (g_cpus[cpu].state.compare_exchange_strong(expected, CpuState::Failed)) {
      utils::logger::warn("SMP: CPU {} (APIC ID {}) did not come up, leaving it alone\n", cpu,
                          g_cpus[cpu].apic_id);
    }
  }
}
}  // namespace

bool all_online() noexcept { return g_online_count.load(std::memory_order_acquire) == g_reported; }
bool uses_cluster_destinations() noexcept { return g_cluster_dest; }
void set_ap_main(void (*const main)() noexcept) noexcept { g_ap_main = main; }

void initialize(const memory::VirtualAddress bsp_stack_top) noexcept {
  const limine_mp_response* resp = boot::mp_request.response;
  g_reported = resp && resp->cpu_count != 0 ? static_cast<std::uint32_t>(resp->cpu_count) : 1;
  g_possible = possible_cpus();

  if (g_reported > g_possible) [[unlikely]] {
    utils::logger::warn("SMP: firmware lists {} CPUs, only the first {} will be used\n", g_reported,
                        g_possible);
  }

  build_registry(resp);
  detail::assign_numa_nodes();
  detail::assign_nmi_sources();
  build_numa_nodes();

  PerCpu* bsp = percpu::self();
  WRITE_PCP(topology, CpuTopology{}.with_cpu_id(0).with_numa_node(g_cpus[0].numa_node));
  bsp->numa_node = node_area(g_cpus[0].numa_node);
  bsp->stack_top = bsp_stack_top;
  prepare_stacks(bsp, 0);

  const memory::PhysicalAddress lapic_phys{
      apic::BaseMsrSchema{read::msr(apic::IA32_APIC_BASE)}.get_base_address()
      << memory::PAGE_SHIFT_4KB};
  const auto lapic_mmio = memory::vmm::map_device_registers(lapic_phys, memory::PAGE_SIZE);
  if (!lapic_mmio) {
    utils::logger::fatal("SMP: failed to map the local APIC: {}\n",
                         std::to_underlying(lapic_mmio.error()));
  }

  g_lapic_mmio = *lapic_mmio;

  apic::io_apic_manager.initialize();
  bring_up_local(bsp);
  timer::initialize();

  sched::Thread::initialize_subsystem();
  utils::rcu::initialize();
  adopt_boot_stack(bsp);
  sched::Scheduler::initialize();

  g_cluster_dest =
      bsp->lapic.mode() == apic::ApicMode::x2APIC && !detail::fadt_forces_physical_destinations();

  ipi::initialize();
  if (!go_online(0, CpuState::Offline)) [[unlikely]] {
    utils::logger::fatal("SMP: the BSP is already online?\n");
  }

  irq::enable();

  wait_for_aps(start_aps(resp));
  sched::Scheduler::finish_bring_up();

  auto ipi_mode = "xAPIC physical";
  if (g_cluster_dest) {
    ipi_mode = "x2APIC cluster";
  } else if (bsp->lapic.mode() == apic::ApicMode::x2APIC) {
    ipi_mode = "x2APIC physical";
  }

  utils::logger::info("SMP: {} of {} CPUs online, {} NUMA node(s), {} IPIs\n", online_cpus(),
                      g_possible, memory::pmm::g_topology.active_nodes(), ipi_mode);
}
}  // namespace kernel::hw::smp
