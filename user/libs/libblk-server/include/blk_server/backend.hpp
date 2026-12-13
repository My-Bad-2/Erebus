#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "rt/blk.hpp"
#include "sys/errors.hpp"

namespace user::blk_server {
struct IoRequest {
  rt::blk::IoOp op{rt::blk::IoOp::Read};
  std::uint64_t lba{0};
  std::uint32_t block_count{0};
  std::span<std::byte> data{};
};

class BlockBackend {
 public:
  virtual ~BlockBackend() noexcept = default;

  [[nodiscard]] virtual rt::blk::DeviceInfo info() const noexcept = 0;
  [[nodiscard]] virtual sys::Result<std::uint32_t> execute(const IoRequest& req) noexcept = 0;
};
}  // namespace user::blk_server