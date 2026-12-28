export module erebus.blk_server:backend;

import std;
export import erebus.rt;
export import erebus.sys;

export namespace user::blk_server {
struct IoRequest {
  rt::blk::IoOp op{rt::blk::IoOp::Read};
  rt::blk::IoFlags flags{rt::blk::IoFlags::None};
  std::uint64_t lba{0};
  std::uint32_t block_count{0};
  std::span<std::byte> data{};
  sys::CapId vmo{sys::NULL_CAP};
  std::size_t vmo_offset{0};
  std::uint16_t placement_handle{0};
};

class BlockBackend {
 public:
  virtual ~BlockBackend() noexcept = default;

  [[nodiscard]] virtual rt::blk::DeviceInfo info() const noexcept = 0;
  [[nodiscard]] virtual sys::Result<std::uint32_t> execute(const IoRequest& req) noexcept = 0;
};
}  // namespace user::blk_server
