#pragma once

#include <containers/vector.hpp>
#include <cstddef>
#include <span>

#include "fb/backend.hpp"
#include "sys/abi.hpp"

namespace user::fb {
class LimineFbBackend final : public DisplayBackend {
  LimineFbBackend() noexcept = default;
  void blit_rect(const SurfaceView& src, Rect r) noexcept;

  DisplayInfo m_info{};
  void* m_mapping{nullptr};
  std::uint8_t* m_vram{nullptr};
  ulib::Vector<std::uint8_t> m_stage{};  // WB scanline staging for 16/24-bpp & custom masks

 public:
  [[nodiscard]] static sys::Result<LimineFbBackend> create(
      const sys::BootInfo::Framebuffer& fb) noexcept;

  LimineFbBackend(const LimineFbBackend&) = delete;
  LimineFbBackend& operator=(const LimineFbBackend&) = delete;
  LimineFbBackend(LimineFbBackend&& other) noexcept;
  LimineFbBackend& operator=(LimineFbBackend&& other) noexcept;
  ~LimineFbBackend() noexcept override;

  [[nodiscard]] const DisplayInfo& info() const noexcept override { return m_info; }
  [[nodiscard]] sys::Result<void> present(const SurfaceView& src,
                                          std::span<const Rect> dirty) noexcept override;
};
}  // namespace user::fb