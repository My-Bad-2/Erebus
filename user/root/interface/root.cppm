export module erebus.svc.root;

export import erebus.containers;
export import erebus.proc;
export import erebus.rt;
export import erebus.sys;
import std;

export namespace user::root {
void run_fault_monitor(sys::CapId fault_endpoint) noexcept;
}  // namespace user::root

export namespace user::root {
class ServiceRegistry {
 public:
  explicit ServiceRegistry(sys::CapId endpoint) noexcept : m_endpoint(endpoint) {}
  ServiceRegistry(const ServiceRegistry&) = delete;
  ServiceRegistry& operator=(const ServiceRegistry&) = delete;
  ServiceRegistry(ServiceRegistry&&) = delete;
  ServiceRegistry& operator=(ServiceRegistry&&) = delete;
  ~ServiceRegistry() noexcept;

  void run() noexcept;

 private:
  struct Entry {
    ulib::AvlNode name_node{};
    ulib::AvlNode proto_node{};
    ulib::AvlNode owner_node{};
    ulib::AvlNode tracker_node{};
    rt::registry::NamePayload name{};
    rt::registry::ProtocolId protocol_id{rt::registry::PROTOCOL_NONE};
    std::uint32_t version{1};
    rt::registry::ServiceFlags flags{rt::registry::ServiceFlags::None};
    sys::CapRights client_rights{sys::CapRights::ClientCall};
    std::uint32_t release_owner_op{0};
    sys::CapId endpoint{sys::NULL_CAP};
    std::uint64_t owner_badge{0};
    std::uint64_t seq{0};

    [[nodiscard]] rt::registry::ServiceDesc desc() const noexcept {
      return {
          .name = name,
          .protocol_id = protocol_id,
          .version = version,
          .flags = flags,
          .owner_badge = owner_badge,
      };
    }
  };
  static_assert(std::is_standard_layout_v<Entry>);

  struct ByNameTraits : ulib::AvlMember<Entry, &Entry::name_node> {
    [[nodiscard]] static bool less(const Entry& a, const Entry& b) noexcept {
      return a.name.view() < b.name.view();
    }
  };

  struct ByProtocolTraits : ulib::AvlMember<Entry, &Entry::proto_node> {
    [[nodiscard]] static bool less(const Entry& a, const Entry& b) noexcept {
      return a.protocol_id != b.protocol_id ? a.protocol_id < b.protocol_id : a.seq < b.seq;
    }
  };

  struct ByOwnerTraits : ulib::AvlMember<Entry, &Entry::owner_node> {
    [[nodiscard]] static bool less(const Entry& a, const Entry& b) noexcept {
      return a.owner_badge != b.owner_badge ? a.owner_badge < b.owner_badge : a.seq < b.seq;
    }
  };

  struct TrackerTraits : ulib::AvlMember<Entry, &Entry::tracker_node> {
    [[nodiscard]] static bool less(const Entry& a, const Entry& b) noexcept {
      return a.seq < b.seq;
    }
  };

  struct Waiter {
    ulib::AvlNode wait_node{};
    ulib::AvlNode owner_node{};
    rt::registry::NamePayload name{};
    rt::registry::ProtocolId protocol_id{rt::registry::PROTOCOL_NONE};
    std::uint32_t min_version{0};
    std::uint32_t instance_index{0};
    std::uint64_t seq{0};
    sys::CapId reply_cap{sys::NULL_CAP};
    std::uint64_t owner_badge{0};
    bool by_protocol{false};
  };
  static_assert(std::is_standard_layout_v<Waiter>);

  struct NameWaiterTraits : ulib::AvlMember<Waiter, &Waiter::wait_node> {
    [[nodiscard]] static bool less(const Waiter& a, const Waiter& b) noexcept {
      std::string_view an = a.name.view();
      std::string_view bn = b.name.view();
      return an != bn ? an < bn : a.seq < b.seq;
    }
  };

  struct ProtoWaiterTraits : ulib::AvlMember<Waiter, &Waiter::wait_node> {
    [[nodiscard]] static bool less(const Waiter& a, const Waiter& b) noexcept {
      return a.protocol_id != b.protocol_id ? a.protocol_id < b.protocol_id : a.seq < b.seq;
    }
  };

  struct WaiterOwnerTraits : ulib::AvlMember<Waiter, &Waiter::owner_node> {
    [[nodiscard]] static bool less(const Waiter& a, const Waiter& b) noexcept {
      return a.owner_badge != b.owner_badge ? a.owner_badge < b.owner_badge : a.seq < b.seq;
    }
  };

  using NameTree = ulib::AvlTree<Entry, ByNameTraits>;
  using ProtocolTree = ulib::AvlTree<Entry, ByProtocolTraits>;
  using OwnerTree = ulib::AvlTree<Entry, ByOwnerTraits>;
  using TrackerTree = ulib::AvlTree<Entry, TrackerTraits>;
  using NameWaiterTree = ulib::AvlTree<Waiter, NameWaiterTraits>;
  using ProtoWaiterTree = ulib::AvlTree<Waiter, ProtoWaiterTraits>;
  using WaiterOwnerTree = ulib::AvlTree<Waiter, WaiterOwnerTraits>;

  sys::CapId m_endpoint;
  NameTree m_by_name{};
  ProtocolTree m_by_protocol{};
  OwnerTree m_by_owner{};
  TrackerTree m_trackers{};
  NameWaiterTree m_name_waiters{};
  ProtoWaiterTree m_proto_waiters{};
  WaiterOwnerTree m_waiters_by_owner{};
  std::size_t m_entry_count{0};
  std::size_t m_tracker_count{0};
  std::size_t m_waiter_count{0};
  std::uint64_t m_next_seq{1};

  [[nodiscard]] Entry* find_by_name(std::string_view name) noexcept;
  [[nodiscard]] Entry* find_by_protocol(rt::registry::ProtocolId protocol_id,
                                        std::uint32_t min_version,
                                        std::uint32_t instance_index) noexcept;
  void erase_entry(Entry* entry) noexcept;
  void erase_waiter(Waiter* waiter, bool send_abort) noexcept;
  void wake_waiters_for(const Entry& entry) noexcept;

  [[nodiscard]] rt::rpc::Reply register_entry(
      const rt::rpc::Request& req, const rt::registry::RegisterServiceReq& spec) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_register(const rt::rpc::Request& req) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_register_service(const rt::rpc::Request& req) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_lookup_protocol(const rt::rpc::Request& req,
                                                      bool wait) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_list_services(const rt::rpc::Request& req) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_query_trackers(const rt::rpc::Request& req) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_unregister_owner(const rt::rpc::Request& req) noexcept;
  [[nodiscard]] rt::rpc::Reply handle(const rt::rpc::Request& req) noexcept;
};
}  // namespace user::root

export namespace user::root {
// Owns the registry and fault-monitor endpoints and threads; revokes endpoints before joining
// so blocked supervisor threads unblock cleanly on every exit path.
struct Supervisors {
  sys::CapId registry_ep{sys::NULL_CAP};
  sys::CapId fault_ep{sys::NULL_CAP};
  std::optional<ServiceRegistry> registry{};
  rt::Thread registry_thread{};
  rt::Thread fault_thread{};

  Supervisors() noexcept = default;
  Supervisors(const Supervisors&) = delete;
  Supervisors& operator=(const Supervisors&) = delete;
  ~Supervisors() noexcept { stop(); }

  [[nodiscard]] sys::Result<void> start() noexcept;
  void stop() noexcept;
};
}  // namespace user::root

export namespace user::root {
// Holds transient bootstrap hardware channels and deduplicates initrd binary launches.
class ServiceContext {
 public:
  ServiceContext() noexcept = default;
  ServiceContext(const ServiceContext&) = delete;
  ServiceContext& operator=(const ServiceContext&) = delete;
  ServiceContext(ServiceContext&&) = delete;
  ServiceContext& operator=(ServiceContext&&) = delete;
  ~ServiceContext() noexcept;

  [[nodiscard]] sys::Result<void> init(const sys::BootInfo& bi) noexcept;

  [[nodiscard]] bool was_launched(std::string_view name) const noexcept;
  void record_launched(std::string_view name) noexcept;

  [[nodiscard]] sys::CapId pci_raw_ep() const noexcept { return m_pci_raw_ep; }
  void drop_ephemeral() noexcept;

 private:
  struct LaunchedName : ulib::AvlNode {
    std::array<char, rt::registry::MAX_SERVICE_NAME> buf{};
    std::size_t len{0};

    [[nodiscard]] std::string_view view() const noexcept { return {buf.data(), len}; }
  };

  struct LaunchedTraits {
    [[nodiscard]] static bool less(const LaunchedName& a, const LaunchedName& b) noexcept {
      return a.view() < b.view();
    }
  };

  ulib::AvlTree<LaunchedName, LaunchedTraits> m_launched{};
  sys::CapId m_pci_raw_ep{sys::NULL_CAP};
};

void configure_child_caps(rt::ProcessBuilder& builder, std::string_view name, std::uint64_t badge,
                          const sys::BootInfo& bi, const Supervisors& sup,
                          const ServiceContext& ctx) noexcept;
}  // namespace user::root

export namespace user::root {
class ProcessManager {
 public:
  ProcessManager() noexcept = default;
  ProcessManager(const ProcessManager&) = delete;
  ProcessManager& operator=(const ProcessManager&) = delete;
  ProcessManager(ProcessManager&&) = delete;
  ProcessManager& operator=(ProcessManager&&) = delete;
  ~ProcessManager() noexcept;

  void launch_initrd(const sys::BootInfo& bi, const Supervisors& sup, ServiceContext& ctx) noexcept;
  void launch_disk_services(const sys::BootInfo& bi, const Supervisors& sup,
                            ServiceContext& ctx) noexcept;
  void reap_all(sys::CapId registry_ep) noexcept;

 private:
  struct ChildNode {
    ulib::AvlNode pid_node{};
    ulib::AvlNode badge_node{};
    sys::ProcessId pid{0};
    std::uint64_t badge{0};
    rt::elf::Spawned spawned{};
  };
  static_assert(std::is_standard_layout_v<ChildNode>);

  struct ChildPidTraits : ulib::AvlMember<ChildNode, &ChildNode::pid_node> {
    [[nodiscard]] static bool less(const ChildNode& a, const ChildNode& b) noexcept {
      return a.pid < b.pid;
    }
  };

  struct ChildBadgeTraits : ulib::AvlMember<ChildNode, &ChildNode::badge_node> {
    [[nodiscard]] static bool less(const ChildNode& a, const ChildNode& b) noexcept {
      return a.badge < b.badge;
    }
  };

  using PidTree = ulib::AvlTree<ChildNode, ChildPidTraits>;
  using BadgeTree = ulib::AvlTree<ChildNode, ChildBadgeTraits>;

  PidTree m_by_pid{};
  BadgeTree m_by_badge{};
  std::uint64_t m_next_badge{2};
  sys::ProcessId m_orbis_pid{0};

  [[nodiscard]] bool spawn_elf(std::string_view name, std::span<const std::byte> elf_bytes,
                               const sys::BootInfo& bi, const Supervisors& sup,
                               ServiceContext& ctx) noexcept;
  [[nodiscard]] ChildNode* find_child_by_pid(sys::ProcessId pid) noexcept;
  [[nodiscard]] ChildNode* find_child_by_badge(std::uint64_t badge) noexcept;
  void cleanup_pid(sys::ProcessId target_pid, sys::CapId registry_ep) noexcept;
};
}  // namespace user::root
