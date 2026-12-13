#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "blk_server/backend.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"

namespace user::ramdisk {
class RamDiskBackend final : public blk_server::BlockBackend {
  sys::CapId m_vmo{sys::NULL_CAP};
  std::byte* m_data{nullptr};
  std::size_t m_size_bytes{0};
  rt::blk::DeviceInfo m_info{};

  RamDiskBackend(sys::CapId vmo, std::byte* data, std::size_t size_bytes,
                 const rt::blk::DeviceInfo& info) noexcept;

 public:
  RamDiskBackend() noexcept = default;
  RamDiskBackend(const RamDiskBackend&) = delete;
  RamDiskBackend& operator=(const RamDiskBackend&) = delete;
  RamDiskBackend(RamDiskBackend&& other) noexcept;
  RamDiskBackend& operator=(RamDiskBackend&& other) noexcept;
  ~RamDiskBackend() noexcept override;

  [[nodiscard]] static sys::Result<RamDiskBackend> create(std::string_view name,
                                                          std::uint32_t block_size,
                                                          std::uint64_t block_count) noexcept;

  [[nodiscard]] rt::blk::DeviceInfo info() const noexcept override { return m_info; }
  [[nodiscard]] sys::Result<std::uint32_t> execute(
      const blk_server::IoRequest& req) noexcept override;
};
}  // namespace user::ramdisk
