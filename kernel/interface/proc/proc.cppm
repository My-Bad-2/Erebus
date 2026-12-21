module;

#include <elf.h>

export module erebus.kernel:proc;

export import erebus.api;
export import erebus.base;
export import erebus.containers;
import std;
export import :base;
export import :vm;
export import :thread;
export import :percpu;
export import :pagemap_detail;
export import :sched_core;
export import :sched_sync;

export namespace kernel::memory::vmm {
class AddressSpace;
}

export namespace kernel::hw::user {
struct ResumeFrame;
}

export namespace kernel::hw::interrupts {
struct Event;
}

export namespace kernel::proc {
using ::erebus::abi::ANY_CHILD;
using ::erebus::abi::ProcessId;

inline constexpr ProcessId KERNEL_PID = 0;

inline constexpr int EXIT_FAULT = -1;

inline constexpr std::uintptr_t USER_SPACE_BASE = 0x0000'0040'0000'0000;

enum class ProcessState : std::uint8_t {
  Running,  // Its threads run, or it has none yet.
  Stopped,  // Reserved for when something can stop a process. Nothing does yet.
  Exiting,  // exit() came. Threads are on their way out, and no new ones start.
  Zombie,   // Every thread is gone, and so is the address space. Waits for its parent.
  Dead,     // Collected. The object is about to go away.
};

struct ProcessChildTag {};

class alignas(std::hardware_destructive_interference_size) Process
    : public klib::SListNode<Process, ProcessChildTag> {
 public:
  static constexpr std::size_t MAX_NAME_LEN = 24;

  Process(const Process&) = delete;
  Process& operator=(const Process&) = delete;

  [[nodiscard]] static auto create(std::string_view name, Process* parent = nullptr) noexcept
      -> std::expected<Process*, Error>;

  [[nodiscard]] auto spawn_thread(std::string_view name, memory::VirtualAddress entry,
                                  std::uint64_t arg = 0,
                                  const sched::UserThreadCreateOptions& opts = {}) noexcept
      -> std::expected<sched::Thread*, Error>;

  using ThreadSetup = std::expected<void, Error> (*)(sched::Thread& thread, void* context) noexcept;

  [[nodiscard]] auto spawn_thread(std::string_view name, memory::VirtualAddress entry,
                                  std::uint64_t arg, const sched::UserThreadCreateOptions& opts,
                                  ThreadSetup setup, void* setup_context) noexcept
      -> std::expected<sched::Thread*, Error>;

  [[nodiscard]] auto fork(std::string_view name, memory::VirtualAddress entry,
                          std::uint64_t arg = 0, const sched::UserThreadCreateOptions& opts = {},
                          ThreadSetup setup = nullptr, void* setup_context = nullptr) noexcept
      -> std::expected<Process*, Error>;

  [[nodiscard]] auto fork_here(std::string_view name, const hw::user::ResumeFrame& at,
                               ThreadSetup setup = nullptr, void* setup_context = nullptr) noexcept
      -> std::expected<Process*, Error>;

  void exit(int status) noexcept;

  // Nobody will wait for this process: it goes as soon as it's done, or now if it is already.
  // The caller must not touch it afterwards.
  void detach() noexcept;

  // Requires: a thread that can sleep, normally one of this process (a kernel thread for process
  // 0), and the children were made by it or by someone who leaves the waiting to it.
  [[nodiscard]] auto wait_child(ProcessId target, int* out_status = nullptr) noexcept
      -> std::expected<ProcessId, Error>;

  [[nodiscard]] auto wait_child_for(ProcessId target, klib::Duration timeout,
                                    int* out_status = nullptr) noexcept
      -> std::expected<ProcessId, Error>;

  [[nodiscard]] ProcessId pid() const noexcept { return m_pid; }
  [[nodiscard]] std::string_view name() const noexcept { return std::string_view{m_name.data()}; }

  [[nodiscard]] ProcessState state() const noexcept {
    return m_state.load(std::memory_order_acquire);
  }

  [[nodiscard]] memory::Quota* quota() const noexcept { return m_quota.get(); }

  [[nodiscard]] memory::vmm::AddressSpace* address_space() const noexcept {
    return m_address_space;
  }

  [[nodiscard]] std::uint32_t live_threads() const noexcept {
    return m_live_threads.load(std::memory_order_relaxed);
  }

  [[nodiscard]] int exit_status() const noexcept { return m_exit_status; }

  // Requires: the caller has a reference already, or got the process from somewhere that keeps it
  // alive, its tree say.
  void retain() noexcept { m_refs.fetch_add(1, std::memory_order_relaxed); }
  void release() noexcept;
  [[nodiscard]] memory::vmm::AddressSpace* acquire_address_space() noexcept;
  void release_address_space() noexcept { m_space_users.fetch_sub(1, std::memory_order_release); }
  void discard() noexcept;

 private:
  Process() noexcept = default;
  ~Process() noexcept = default;

  [[nodiscard]] static Process* allocate(std::string_view name) noexcept;
  static void free(Process* process) noexcept;

  static void on_thread_destroyed(sched::Thread* thread, void* process) noexcept;
  static void finish_later(void* process) noexcept;
  void finish() noexcept;

  // Takes the address space away, waits for whoever borrowed it, and destroys it.
  void destroy_address_space() noexcept;
  [[nodiscard]] bool reap_locked(ProcessId target, int* out_status, ProcessId& found,
                                 Process*& zombie) noexcept;
  [[nodiscard]] bool has_child_locked(ProcessId target) const noexcept;

  [[nodiscard]] std::expected<void, Error> reserve_thread() noexcept;
  [[nodiscard]] auto launch_thread(const std::expected<sched::Thread*, Error>& created,
                                   ThreadSetup setup, void* setup_context) noexcept
      -> std::expected<sched::Thread*, Error>;

  // spawn_thread() with a copy of the calling thread. See fork_here().
  [[nodiscard]] auto spawn_thread_copy(std::string_view name, const hw::user::ResumeFrame& at,
                                       ThreadSetup setup, void* setup_context) noexcept
      -> std::expected<sched::Thread*, Error>;

  // A child with a copy of this address space, and no threads yet.
  [[nodiscard]] auto fork_address_space(std::string_view name) noexcept
      -> std::expected<Process*, Error>;

  friend void initialize() noexcept;

  ProcessId m_pid{KERNEL_PID};
  std::atomic<ProcessState> m_state{ProcessState::Running};
  memory::vmm::AddressSpace* m_address_space{nullptr};  // Taken away under m_lock.
  memory::QuotaRef m_quota{};                           // Set once, before anyone sees it.
  std::atomic<std::uint32_t> m_space_users{0};          // See acquire_address_space().
  std::atomic<std::uint32_t> m_refs{1};                 // The tree's, and retain()'s.
  int m_exit_status{0};

  // The process, its address space and the top of its page tables, counted against m_quota.
  memory::QuotaCharge m_footprint{};

  // Threads, and the state changes that have to agree with them, under m_lock.
  utils::QSpinlock m_lock{};
  klib::SList<sched::Thread, sched::ProcessThreadTag> m_threads{};
  std::atomic<std::uint32_t> m_live_threads{0};

  // The tree, under the lock for all of it (see docs/processes.md).
  Process* m_parent{nullptr};
  klib::SList<Process, ProcessChildTag> m_children{};
  bool m_detached{false};  // Nobody waits for it, so it goes as soon as it is done.

  sched::WaitQueue m_child_exit_wq{};  // Waiting for a child to be done.
  sched::WorkItem m_finish{&finish_later, this};
  std::array<char, MAX_NAME_LEN> m_name{};
};

[[nodiscard]] Process* kernel_process() noexcept;
[[nodiscard]] Process* current_process() noexcept;

// Requires: the heap, the scheduler and the workqueues work. Called once.
void initialize() noexcept;

// Who gets a fault from ring 3 that nothing resolved, before it ends the process: the faulting
// thread's handler, in core/ipc. True means it was dealt with, and the thread tries again. A
// thread told to exit meanwhile ends instead, and its fault doesn't end the process.
using FaultForwarder = bool (*)(const hw::interrupts::Event& event) noexcept;
void set_fault_forwarder(FaultForwarder forwarder) noexcept;
}  // namespace kernel::proc

export namespace kernel::proc::elf {
struct TlsTemplate {
  memory::VirtualAddress address{};  // Of the initialised part, in the loaded image.
  std::size_t file_size{0};          // Initialised bytes (.tdata).
  std::size_t memory_size{0};        // All of it, zeroed after the initialised part (.tbss).
  std::size_t alignment{0};

  [[nodiscard]] constexpr bool present() const noexcept { return memory_size != 0; }
};

struct LoadedImage {
  memory::VirtualAddress entry{};
  memory::VirtualAddress image_base{};  // Lowest page of the image.
  memory::VirtualAddress image_end{};   // Past its highest page.
  memory::VirtualAddress phdr_vaddr{};  // The program headers, if they are in the image.
  std::uint16_t phnum{0};
  std::uint16_t phent_size{0};
  std::uintptr_t load_bias{0};  // Added to every address in the file: 0 for ET_EXEC.
  TlsTemplate tls{};
  bool is_pie{false};
};

struct SpawnedProcess {
  Process* process{nullptr};
  sched::ThreadId tid{sched::INVALID_THREAD_ID};
  LoadedImage image{};
};

[[nodiscard]] auto validate(std::span<const std::byte> image) noexcept
    -> std::expected<const Elf64_Ehdr*, Error>;

[[nodiscard]] auto load(memory::vmm::AddressSpace& space, std::span<const std::byte> image,
                        memory::VirtualAddress pie_base = {}) noexcept
    -> std::expected<LoadedImage, Error>;

[[nodiscard]] auto spawn_from_elf(std::string_view name, std::span<const std::byte> image,
                                  std::uint64_t arg = 0,
                                  const sched::UserThreadCreateOptions& opts = {},
                                  Process* parent = nullptr, Process::ThreadSetup setup = nullptr,
                                  void* setup_context = nullptr) noexcept
    -> std::expected<SpawnedProcess, Error>;
}  // namespace kernel::proc::elf
