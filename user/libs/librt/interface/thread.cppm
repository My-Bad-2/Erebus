export module erebus.rt:thread;

import std;
export import erebus.sys;
export import :sync;

export namespace user::rt {
namespace tls {
struct Tcb;
}  // namespace tls

class Thread {
 public:
  using Entry = void (*)(void* context) noexcept;

  constexpr Thread() noexcept = default;
  Thread(Thread&& other) noexcept;
  Thread& operator=(Thread&& other) noexcept;
  ~Thread() noexcept;

  Thread(const Thread&) = delete;
  Thread& operator=(const Thread&) = delete;

  [[nodiscard]] static sys::Result<Thread> spawn(std::string_view name, Entry entry,
                                                 void* context) noexcept;
  [[nodiscard]] bool joinable() const noexcept { return m_tcb != nullptr; }
  [[nodiscard]] sys::CapId cap() const noexcept;
  sys::Result<void> join() noexcept;

 private:
  explicit Thread(tls::Tcb* tcb) noexcept : m_tcb(tcb) {}
  tls::Tcb* m_tcb{nullptr};
};
}  // namespace user::rt
