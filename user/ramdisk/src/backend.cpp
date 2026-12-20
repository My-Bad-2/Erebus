#include "ramdisk/backend.hpp"

#include <bit>
#include <cstring>
#include <math/maths.hpp>
#include <utility>

#include "sys/syscalls.hpp"

namespace user::ramdisk {
RamDiskBackend::RamDiskBackend(sys::CapId vmo, std::byte* data, std::size_t size_bytes,
                               const rt::blk::DeviceInfo& info) noexcept
    : m_vmo(vmo), m_data(data), m_size_bytes(size_bytes), m_info(info) {}

RamDiskBackend::RamDiskBackend(RamDiskBackend&& other) noexcept
    : m_vmo(std::exchange(other.m_vmo, sys::NULL_CAP)),
      m_data(std::exchange(other.m_data, nullptr)),
      m_size_bytes(std::exchange(other.m_size_bytes, 0)),
      m_info(other.m_info) {}

RamDiskBackend& RamDiskBackend::operator=(RamDiskBackend&& other) noexcept {
  if (this != &other) {
    if (m_data != nullptr) {
      (void)sys::mem::unmap(m_data);
    }

    if (!m_vmo.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, m_vmo);
    }

    m_vmo = std::exchange(other.m_vmo, sys::NULL_CAP);
    m_data = std::exchange(other.m_data, nullptr);
    m_size_bytes = std::exchange(other.m_size_bytes, 0);
    m_info = other.m_info;
  }

  return *this;
}

RamDiskBackend::~RamDiskBackend() noexcept {
  if (m_data != nullptr) {
    (void)sys::mem::unmap(m_data);
  }

  if (!m_vmo.is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, m_vmo);
  }
}

sys::Result<RamDiskBackend> RamDiskBackend::create(std::string_view name, std::uint32_t block_size,
                                                   std::uint64_t block_count) noexcept {
  if (block_size < 512 || !std::has_single_bit(block_size) || block_count == 0) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  const auto raw_bytes = ulib::maths::checked_mul<std::uint64_t>(block_size, block_count);
  if (!raw_bytes) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  const auto vmo_bytes = ulib::maths::align_up_checked<std::size_t>(*raw_bytes, sys::PAGE_SIZE);
  if (!vmo_bytes) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  const auto vmo = sys::cap::create_vmo(*vmo_bytes);
  if (!vmo) [[unlikely]] {
    return std::unexpected(vmo.error());
  }

  const auto mapped = sys::mem::map_object(*vmo, sys::AccessFlags::ReadWrite);
  if (!mapped) [[unlikely]] {
    (void)sys::cap::remove(sys::NULL_CAP, *vmo);
    return std::unexpected(mapped.error());
  }

  std::memset(*mapped, 0, *raw_bytes);

  rt::blk::DeviceInfo info{
      .block_size = block_size,
      .block_count = block_count,
      .flags = rt::blk::DeviceFlags::SupportsFlush | rt::blk::DeviceFlags::SupportsDiscard |
               rt::blk::DeviceFlags::SupportsFua,
  };
  info.set_name(name);

  return RamDiskBackend{*vmo, static_cast<std::byte*>(*mapped), *raw_bytes, info};
}

sys::Result<std::uint32_t> RamDiskBackend::execute(const blk_server::IoRequest& req) noexcept {
  if (req.op == rt::blk::IoOp::Flush) {
    return 0;
  }

  if (m_data == nullptr || req.block_count == 0) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  if (req.lba > m_info.block_count || req.block_count > m_info.block_count - req.lba) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  const std::size_t byte_off = req.lba * m_info.block_size;
  const std::size_t byte_len = static_cast<std::size_t>(req.block_count) * m_info.block_size;

  switch (req.op) {
    case rt::blk::IoOp::Read:
      if (req.data.size() < byte_len) [[unlikely]] {
        return std::unexpected(sys::Error::InvalidArgument);
      }

      std::memcpy(req.data.data(), m_data + byte_off, byte_len);
      return req.block_count;

    case rt::blk::IoOp::Write:
      if (req.data.size() < byte_len) [[unlikely]] {
        return std::unexpected(sys::Error::InvalidArgument);
      }

      std::memcpy(m_data + byte_off, req.data.data(), byte_len);
      return req.block_count;

    case rt::blk::IoOp::Discard:
      std::memset(m_data + byte_off, 0, byte_len);
      return req.block_count;

    default:
      return std::unexpected(sys::Error::InvalidArgument);
  }
}
}  // namespace user::ramdisk
