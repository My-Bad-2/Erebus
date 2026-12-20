#pragma once

#include <containers/avl_tree.hpp>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "fb/backend.hpp"
#include "rt/fb.hpp"
#include "rt/rpc.hpp"
#include "rt/sync.hpp"
#include "sys/abi.hpp"

namespace user::fb {
struct ConsoleHooks {
  void* ctx{nullptr};
  void (*write)(void* ctx, std::string_view text) noexcept {nullptr};
  void (*clear)(void* ctx) noexcept {nullptr};
  void (*set_active)(void* ctx, bool active) noexcept {nullptr};
};

class FbService {
  struct SurfaceSlot : ulib::AvlNode {
    std::uint32_t id{0};
    std::uint64_t owner_badge{0};
    sys::CapId vmo{sys::NULL_CAP};
    const std::uint8_t* mapping{nullptr};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint32_t pitch{0};
    std::uint32_t active_presents{0};
    bool pending_destroy{false};
    SurfaceSlot* cleanup_next{nullptr};
  };

  struct SurfaceTraits {
    [[nodiscard]] static bool less(const SurfaceSlot& a, const SurfaceSlot& b) noexcept {
      return a.id < b.id;
    }
  };

  using SurfaceTree = ulib::AvlTree<SurfaceSlot, SurfaceTraits>;

  struct UnmapWork {
    const std::uint8_t* mapping{nullptr};
    sys::CapId vmo{sys::NULL_CAP};
  };

  DisplayBackend& m_backend;
  ConsoleHooks m_console{};
  // Lock order: m_present_lock -> m_table_lock (and m_present_lock -> Console::m_lock).
  rt::Mutex m_table_lock{};
  rt::Mutex& m_present_lock;
  SurfaceTree m_surfaces{};
  std::size_t m_live_surfaces{0};
  std::uint32_t m_next_id{1};
  bool m_console_suppressed{false};  // Guarded by m_present_lock.

  static void finish_unmap(const UnmapWork& work) noexcept;
  [[nodiscard]] SurfaceSlot* find_surface_locked(std::uint32_t id) noexcept;
  [[nodiscard]] std::uint32_t alloc_surface_id_locked() noexcept;
  void maybe_resume_console() noexcept;

  [[nodiscard]] rt::rpc::Reply handle_get_info() const noexcept;
  [[nodiscard]] rt::rpc::Reply handle_attach(const rt::rpc::Reader& req) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_detach(const rt::rpc::Reader& req) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_present(const rt::rpc::Reader& req) noexcept;
  [[nodiscard]] rt::rpc::Reply handle_console_write(const rt::rpc::Reader& req) const noexcept;
  [[nodiscard]] rt::rpc::Reply handle_console_clear() const noexcept;
  [[nodiscard]] rt::rpc::Reply handle_release_owner(const rt::rpc::Reader& req) noexcept;

  [[nodiscard]] bool has_live_surfaces_locked() const noexcept { return m_live_surfaces > 0; }

 public:
  explicit FbService(DisplayBackend& backend, rt::Mutex& present_lock,
                     const ConsoleHooks& console = {}) noexcept
      : m_backend(backend), m_console(console), m_present_lock(present_lock) {}
  ~FbService() noexcept;

  FbService(const FbService&) = delete;
  FbService& operator=(const FbService&) = delete;

  [[nodiscard]] rt::rpc::Reply handle(const rt::rpc::Reader& req) noexcept;
};
}  // namespace user::fb