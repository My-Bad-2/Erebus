module erebus.svc.orbis;

import erebus.base;
import erebus.crypto;
import erebus.libc;
import erebus.orbis;
import erebus.rt;
import erebus.sys;
import std;

namespace user::orbis_srv {
namespace {
struct PendingSlot {
  std::uint64_t tag{0};
  std::size_t dst_off{0};
  std::size_t buf_off{0};
  std::size_t bytes{0};
  std::uint32_t expected_blocks{0};
  bool active{false};
};

[[nodiscard]] constexpr orbis::FsError map_blk_error(sys::Error err) noexcept {
  switch (err) {
    case sys::Error::AccessDenied:
      return orbis::FsError::ReadOnlyVolume;
    case sys::Error::OutOfBounds:
      return orbis::FsError::OutOfBounds;
    case sys::Error::OutOfMemory:
      return orbis::FsError::OutOfMemory;
    default:
      return orbis::FsError::IoError;
  }
}

[[nodiscard]] std::size_t choose_pipeline_slots(std::uint32_t count,
                                                std::size_t total_window_sectors) noexcept {
  if (count <= total_window_sectors || total_window_sectors < 2) {
    return 1;
  }

  constexpr std::size_t RING_LIMIT = rt::blk::RING_CAPACITY / 2;
  std::size_t limit =
      std::min({BlkTransport::MAX_PIPELINE_SLOTS, total_window_sectors, RING_LIMIT});
  std::size_t slots = 1;
  while (slots * 2 <= limit) {
    slots *= 2;
  }

  return slots;
}
}  // namespace

void BlkTransport::DeviceChannel::close() noexcept {
  queue.close();

  if (!driver_ep.get().is_null() && buf_id != 0) {
    (void)rt::blk::DriverClient{driver_ep.get()}.unregister_buffer(buf_id);
    buf_id = 0;
  }

  if (io_buf != nullptr) {
    (void)sys::mem::unmap(io_buf);
    io_buf = nullptr;
    io_buf_bytes = 0;
  }

  io_vmo.reset();
  driver_ep.reset();
  info = {};
  next_tag = 1;
  fdp_on = false;
  zns_zone_secs = 0;
}

BlkTransport::DeviceChannel* BlkTransport::find_channel(std::uint16_t device_id) noexcept {
  if (device_id == 0) {
    return m_primary;
  }

  DeviceChannel* ch = m_secondary.lower_bound(
      device_id,
      [](const DeviceChannel& c, std::uint16_t id) noexcept { return c.device_id < id; });
  return (ch != nullptr && ch->device_id == device_id) ? ch : nullptr;
}

const BlkTransport::DeviceChannel* BlkTransport::find_channel(
    std::uint16_t device_id) const noexcept {
  if (device_id == 0) {
    return m_primary;
  }

  const DeviceChannel* ch = m_secondary.lower_bound(
      device_id,
      [](const DeviceChannel& c, std::uint16_t id) noexcept { return c.device_id < id; });
  return (ch != nullptr && ch->device_id == device_id) ? ch : nullptr;
}

BlkTransport::BlkTransport(BlkTransport&& other) noexcept
    : m_primary(std::exchange(other.m_primary, nullptr)),
      m_secondary(std::move(other.m_secondary)),
      m_device_count(std::exchange(other.m_device_count, 0)) {}

BlkTransport& BlkTransport::operator=(BlkTransport&& other) noexcept {
  if (this != &other) {
    close();
    m_primary = std::exchange(other.m_primary, nullptr);
    m_secondary = std::move(other.m_secondary);
    m_device_count = std::exchange(other.m_device_count, 0);
  }

  return *this;
}

sys::Result<BlkTransport::DeviceChannel*> BlkTransport::open_channel(
    std::uint16_t device_id, rt::blk::OpenedDevice opened, std::size_t io_window_bytes) noexcept {
  rt::UniqueCap driver_ep{opened.driver_ep};
  if (driver_ep.get().is_null() || opened.local_device_id == 0 || opened.info.block_size == 0 ||
      !ulib::maths::is_pow2(opened.info.block_size) || opened.info.block_size > orbis::BLOCK_SIZE)
      [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  std::uint64_t sectors_per_block = orbis::BLOCK_SIZE / opened.info.block_size;
  if (opened.info.block_count < sectors_per_block) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  std::size_t clamped = std::max(io_window_bytes, std::size_t{orbis::BLOCK_SIZE});
  auto window_aligned = ulib::maths::align_up_checked(clamped, sys::PAGE_SIZE);
  if (!window_aligned || *window_aligned == 0 ||
      *window_aligned > std::numeric_limits<std::uint32_t>::max()) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  std::size_t window_bytes = *window_aligned;
  std::size_t window_pages = window_bytes / sys::PAGE_SIZE;

  auto* ch = new DeviceChannel{};
  if (ch == nullptr) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfMemory);
  }

  auto vmo = sys::cap::create_vmo(window_bytes);
  if (!vmo) [[unlikely]] {
    delete ch;
    return std::unexpected(vmo.error());
  }

  rt::UniqueCap io_vmo{*vmo};
  auto mapped = sys::mem::map_object(io_vmo.get(), sys::AccessFlags::ReadWrite, 0, window_pages);
  if (!mapped) [[unlikely]] {
    delete ch;
    return std::unexpected(mapped.error());
  }

  auto* io_buf = static_cast<std::byte*>(*mapped);
  auto client = rt::blk::DriverClient{driver_ep.get()};
  auto buf_id = client.register_buffer(io_vmo.get(), window_bytes, /*writable=*/true);
  if (!buf_id) [[unlikely]] {
    (void)sys::mem::unmap(io_buf);
    delete ch;
    return std::unexpected(buf_id.error());
  }

  auto queue = rt::blk::QueueSession::open(driver_ep.get(), opened.local_device_id);
  if (!queue) [[unlikely]] {
    (void)client.unregister_buffer(*buf_id);
    (void)sys::mem::unmap(io_buf);
    delete ch;
    return std::unexpected(queue.error());
  }

  ch->device_id = device_id;
  ch->driver_ep = std::move(driver_ep);
  ch->info = opened.info;
  ch->queue = std::move(*queue);
  ch->io_vmo = std::move(io_vmo);
  ch->io_buf = io_buf;
  ch->io_buf_bytes = window_bytes;
  ch->buf_id = *buf_id;
  ch->next_tag = 1;
  return ch;
}

sys::Result<BlkTransport> BlkTransport::open(rt::blk::OpenedDevice opened,
                                             std::size_t io_window_bytes) noexcept {
  auto ch = open_channel(0, opened, io_window_bytes);
  if (!ch) [[unlikely]] {
    return std::unexpected(ch.error());
  }

  BlkTransport t{};
  t.m_primary = *ch;
  t.m_device_count = 1;
  return t;
}

sys::Result<void> BlkTransport::attach_device(std::uint16_t device_id, rt::blk::OpenedDevice opened,
                                              std::size_t io_window_bytes) noexcept {
  if (device_id == 0) [[unlikely]] {
    if (!opened.driver_ep.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, opened.driver_ep);
    }

    return std::unexpected(sys::Error::InvalidArgument);
  }

  auto ch = open_channel(device_id, opened, io_window_bytes);
  if (!ch) [[unlikely]] {
    return std::unexpected(ch.error());
  }

  if (DeviceChannel* existing = find_channel(device_id); existing != nullptr) {
    m_secondary.erase(*existing);
    existing->close();
    delete existing;
    --m_device_count;
  }

  m_secondary.insert(**ch);
  ++m_device_count;
  return {};
}

void BlkTransport::detach_device(std::uint16_t device_id) noexcept {
  if (device_id == 0) {
    return;
  }

  DeviceChannel* ch = find_channel(device_id);
  if (ch == nullptr) {
    return;
  }

  m_secondary.erase(*ch);
  ch->close();
  delete ch;
  if (m_device_count > 0) {
    --m_device_count;
  }
}

void BlkTransport::close() noexcept {
  while (DeviceChannel* ch = m_secondary.first()) {
    m_secondary.erase(*ch);
    ch->close();
    delete ch;
  }

  if (m_primary != nullptr) {
    m_primary->close();
    delete m_primary;
    m_primary = nullptr;
  }

  m_device_count = 0;
}

orbis::Result<void> BlkTransport::submit_and_verify(DeviceChannel& ch, const rt::blk::SqEntry& sqe,
                                                    std::uint32_t expected_blocks) noexcept {
  auto cqe = ch.queue.submit_sync(sqe);
  if (!cqe) [[unlikely]] {
    return std::unexpected(map_blk_error(cqe.error()));
  }

  if (cqe->user_data != sqe.user_data) [[unlikely]] {
    return std::unexpected(orbis::FsError::IoError);
  }

  if (cqe->status != sys::Error::Success) [[unlikely]] {
    return std::unexpected(map_blk_error(cqe->status));
  }

  if (expected_blocks != 0 && cqe->transferred_blocks != expected_blocks) [[unlikely]] {
    return std::unexpected(orbis::FsError::IoError);
  }

  return {};
}

orbis::Result<void> BlkTransport::read_channel(DeviceChannel& ch, std::uint64_t lba,
                                               std::uint32_t count,
                                               std::span<std::byte> out) noexcept {
  if (!ch.is_open()) [[unlikely]] {
    return std::unexpected(orbis::FsError::IoError);
  }

  if (count == 0) {
    return {};
  }

  auto end_lba = ulib::maths::checked_add(lba, static_cast<std::uint64_t>(count));
  auto total_bytes = ulib::maths::checked_mul<std::uint64_t>(count, ch.info.block_size);
  if (!end_lba || *end_lba > ch.info.block_count || !total_bytes || out.size() < *total_bytes)
      [[unlikely]] {
    return std::unexpected(orbis::FsError::OutOfBounds);
  }

  std::size_t total_window_sectors = ch.io_buf_bytes / ch.info.block_size;
  if (total_window_sectors == 0) [[unlikely]] {
    return std::unexpected(orbis::FsError::InvalidArgument);
  }

  std::size_t slot_count = choose_pipeline_slots(count, total_window_sectors);
  auto slot_sectors = static_cast<std::uint32_t>(std::min<std::size_t>(
      total_window_sectors / slot_count, std::numeric_limits<std::uint32_t>::max()));
  std::size_t slot_stride = std::size_t{slot_sectors} * ch.info.block_size;

  std::array<PendingSlot, MAX_PIPELINE_SLOTS> inflight{};
  std::size_t active = 0;
  std::uint32_t remaining = count;
  std::uint64_t cur_lba = lba;
  std::size_t dst_off = 0;
  orbis::FsError first_err = orbis::FsError::Ok;

  while (remaining > 0 || active > 0) {
    std::size_t submitted = 0;
    bool rang_last = false;
    for (std::size_t s = 0; s < slot_count && remaining > 0 && first_err == orbis::FsError::Ok;
         ++s) {
      if (inflight[s].active) {
        continue;
      }

      std::uint32_t chunk = std::min(remaining, slot_sectors);
      std::size_t chunk_bytes = std::size_t{chunk} * ch.info.block_size;
      std::uint64_t tag = ch.next_tag++;

      rt::blk::SqEntry sqe{
          .user_data = tag,
          .lba = cur_lba,
          .count = chunk,
          .buf_id = ch.buf_id,
          .buf_offset = static_cast<std::uint32_t>(s * slot_stride),
          .op = rt::blk::IoOp::Read,
          .flags = rt::blk::IoFlags::None,
      };

      bool is_last_in_wave = (remaining == chunk) || (active + 1 == slot_count);
      auto pushed = ch.queue.submit(sqe, is_last_in_wave);
      if (!pushed || !*pushed) [[unlikely]] {
        first_err = pushed ? orbis::FsError::IoError : map_blk_error(pushed.error());
        break;
      }

      rang_last = is_last_in_wave;
      inflight[s] = PendingSlot{
          .tag = tag,
          .dst_off = dst_off,
          .buf_off = s * slot_stride,
          .bytes = chunk_bytes,
          .expected_blocks = chunk,
          .active = true,
      };
      ++active;
      ++submitted;
      cur_lba += chunk;
      dst_off += chunk_bytes;
      remaining -= chunk;
    }

    // Flush any queued entries when a mid-wave submit fails before ringing the doorbell.
    if (submitted > 0 && !rang_last) {
      ch.queue.flush();
    }

    if (active == 0) {
      break;
    }

    auto cqe = ch.queue.wait_complete();
    if (!cqe) [[unlikely]] {
      return std::unexpected(map_blk_error(cqe.error()));
    }

    bool matched = false;
    for (std::size_t s = 0; s < slot_count; ++s) {
      if (!inflight[s].active || inflight[s].tag != cqe->user_data) {
        continue;
      }

      matched = true;
      inflight[s].active = false;
      --active;

      if (cqe->status != sys::Error::Success) [[unlikely]] {
        if (first_err == orbis::FsError::Ok) {
          first_err = map_blk_error(cqe->status);
        }
      } else if (cqe->transferred_blocks != inflight[s].expected_blocks) [[unlikely]] {
        if (first_err == orbis::FsError::Ok) {
          first_err = orbis::FsError::IoError;
        }
      } else if (first_err == orbis::FsError::Ok) {
        std::memcpy(out.data() + inflight[s].dst_off, ch.io_buf + inflight[s].buf_off,
                    inflight[s].bytes);
      }

      break;
    }

    if (!matched) [[unlikely]] {
      return std::unexpected(orbis::FsError::IoError);
    }
  }

  return first_err == orbis::FsError::Ok ? orbis::Result<void>{} : std::unexpected(first_err);
}

orbis::Result<void> BlkTransport::write_channel(DeviceChannel& ch, std::uint64_t lba,
                                                std::uint32_t count, std::span<const std::byte> in,
                                                bool fua, std::uint16_t placement_handle) noexcept {
  if (!ch.is_open()) [[unlikely]] {
    return std::unexpected(orbis::FsError::IoError);
  }

  if (ch.is_read_only()) [[unlikely]] {
    return std::unexpected(orbis::FsError::ReadOnlyVolume);
  }

  if (count == 0) {
    return {};
  }

  auto end_lba = ulib::maths::checked_add<std::uint64_t>(lba, count);
  auto total_bytes = ulib::maths::checked_mul<std::uint64_t>(count, ch.info.block_size);
  if (!end_lba || *end_lba > ch.info.block_count || !total_bytes || in.size() < *total_bytes)
      [[unlikely]] {
    return std::unexpected(orbis::FsError::OutOfBounds);
  }

  bool hw_fua = rt::blk::has_flag(ch.info.flags, rt::blk::DeviceFlags::SupportsFua);
  auto io_flags = (fua && hw_fua) ? rt::blk::IoFlags::Fua : rt::blk::IoFlags::None;

  std::size_t total_window_sectors = ch.io_buf_bytes / ch.info.block_size;
  if (total_window_sectors == 0) [[unlikely]] {
    return std::unexpected(orbis::FsError::InvalidArgument);
  }

  std::size_t slot_count = choose_pipeline_slots(count, total_window_sectors);
  auto slot_sectors = static_cast<std::uint32_t>(std::min<std::size_t>(
      total_window_sectors / slot_count, std::numeric_limits<std::uint32_t>::max()));
  std::size_t slot_stride = std::size_t{slot_sectors} * ch.info.block_size;

  std::array<PendingSlot, MAX_PIPELINE_SLOTS> inflight{};
  std::size_t active = 0;
  std::uint32_t remaining = count;
  std::uint64_t cur_lba = lba;
  std::size_t src_off = 0;
  orbis::FsError first_err = orbis::FsError::Ok;

  while (remaining > 0 || active > 0) {
    std::size_t submitted = 0;
    bool rang_last = false;
    for (std::size_t s = 0; s < slot_count && remaining > 0 && first_err == orbis::FsError::Ok;
         ++s) {
      if (inflight[s].active) {
        continue;
      }

      std::uint32_t chunk = std::min(remaining, slot_sectors);
      std::size_t chunk_bytes = std::size_t{chunk} * ch.info.block_size;
      std::size_t buf_off = s * slot_stride;
      std::memcpy(ch.io_buf + buf_off, in.data() + src_off, chunk_bytes);

      std::uint64_t tag = ch.next_tag++;
      rt::blk::SqEntry sqe{
          .user_data = tag,
          .lba = cur_lba,
          .count = chunk,
          .buf_id = ch.buf_id,
          .buf_offset = static_cast<std::uint32_t>(buf_off),
          .op = rt::blk::IoOp::Write,
          .flags = io_flags,
          .reserved = ch.fdp_on ? placement_handle : std::uint16_t{0},
      };

      bool is_last_in_wave = (remaining == chunk) || (active + 1 == slot_count);
      auto pushed = ch.queue.submit(sqe, is_last_in_wave);
      if (!pushed || !*pushed) [[unlikely]] {
        first_err = pushed ? orbis::FsError::IoError : map_blk_error(pushed.error());
        break;
      }

      rang_last = is_last_in_wave;
      inflight[s] = PendingSlot{
          .tag = tag,
          .expected_blocks = chunk,
          .active = true,
      };
      ++active;
      ++submitted;
      cur_lba += chunk;
      src_off += chunk_bytes;
      remaining -= chunk;
    }

    if (submitted > 0 && !rang_last) {
      ch.queue.flush();
    }

    if (active == 0) {
      break;
    }

    auto cqe = ch.queue.wait_complete();
    if (!cqe) [[unlikely]] {
      return std::unexpected(map_blk_error(cqe.error()));
    }

    bool matched = false;
    for (std::size_t s = 0; s < slot_count; ++s) {
      if (!inflight[s].active || inflight[s].tag != cqe->user_data) {
        continue;
      }

      matched = true;
      inflight[s].active = false;
      --active;

      if (cqe->status != sys::Error::Success) [[unlikely]] {
        if (first_err == orbis::FsError::Ok) {
          first_err = map_blk_error(cqe->status);
        }
      } else if (cqe->transferred_blocks != inflight[s].expected_blocks) [[unlikely]] {
        if (first_err == orbis::FsError::Ok) {
          first_err = orbis::FsError::IoError;
        }
      }

      break;
    }

    if (!matched) [[unlikely]] {
      return std::unexpected(orbis::FsError::IoError);
    }
  }

  if (first_err != orbis::FsError::Ok) [[unlikely]] {
    return std::unexpected(first_err);
  }

  if (fua && !hw_fua) {
    return flush_channel(ch);
  }

  return {};
}

orbis::Result<void> BlkTransport::flush_channel(DeviceChannel& ch) noexcept {
  if (!ch.is_open()) [[unlikely]] {
    return std::unexpected(orbis::FsError::IoError);
  }

  if (ch.is_read_only()) [[unlikely]] {
    return std::unexpected(orbis::FsError::ReadOnlyVolume);
  }

  if (!rt::blk::has_flag(ch.info.flags, rt::blk::DeviceFlags::SupportsFlush)) {
    return {};
  }

  rt::blk::SqEntry sqe{
      .user_data = ch.next_tag++,
      .lba = 0,
      .count = 0,
      .buf_id = 0,
      .buf_offset = 0,
      .op = rt::blk::IoOp::Flush,
      .flags = rt::blk::IoFlags::None,
  };

  return submit_and_verify(ch, sqe, 0);
}

orbis::Result<void> BlkTransport::discard_channel(DeviceChannel& ch, std::uint64_t lba,
                                                  std::uint32_t count) noexcept {
  if (!ch.is_open()) [[unlikely]] {
    return std::unexpected(orbis::FsError::IoError);
  }

  if (ch.is_read_only()) [[unlikely]] {
    return std::unexpected(orbis::FsError::ReadOnlyVolume);
  }

  if (count == 0 || !rt::blk::has_flag(ch.info.flags, rt::blk::DeviceFlags::SupportsDiscard)) {
    return {};
  }

  auto end_lba = ulib::maths::checked_add(lba, static_cast<std::uint64_t>(count));
  if (!end_lba || *end_lba > ch.info.block_count) [[unlikely]] {
    return std::unexpected(orbis::FsError::OutOfBounds);
  }

  rt::blk::SqEntry sqe{
      .user_data = ch.next_tag++,
      .lba = lba,
      .count = count,
      .buf_id = 0,
      .buf_offset = 0,
      .op = rt::blk::IoOp::Discard,
      .flags = rt::blk::IoFlags::None,
  };

  return submit_and_verify(ch, sqe, 0);
}

orbis::Result<void> BlkTransport::read_sectors(std::uint64_t lba, std::uint32_t count,
                                               std::span<std::byte> out) noexcept {
  if (m_primary == nullptr) [[unlikely]] {
    return std::unexpected(orbis::FsError::IoError);
  }

  return read_channel(*m_primary, lba, count, out);
}

orbis::Result<void> BlkTransport::write_sectors(std::uint64_t lba, std::uint32_t count,
                                                std::span<const std::byte> in, bool fua) noexcept {
  if (m_primary == nullptr) [[unlikely]] {
    return std::unexpected(orbis::FsError::IoError);
  }

  return write_channel(*m_primary, lba, count, in, fua, 0);
}

orbis::Result<void> BlkTransport::flush() noexcept {
  if (m_primary == nullptr) [[unlikely]] {
    return std::unexpected(orbis::FsError::IoError);
  }

  return flush_channel(*m_primary);
}

orbis::Result<void> BlkTransport::discard(std::uint64_t lba, std::uint32_t count) noexcept {
  if (m_primary == nullptr) [[unlikely]] {
    return std::unexpected(orbis::FsError::IoError);
  }

  return discard_channel(*m_primary, lba, count);
}

orbis::Result<void> BlkTransport::write_sectors_hinted(std::uint64_t lba, std::uint32_t count,
                                                       std::span<const std::byte> in, bool fua,
                                                       std::uint16_t placement_handle) noexcept {
  if (m_primary == nullptr) [[unlikely]] {
    return std::unexpected(orbis::FsError::IoError);
  }

  return write_channel(*m_primary, lba, count, in, fua, placement_handle);
}

orbis::Result<void> BlkTransport::write_device_sectors_hinted(
    std::uint16_t device_id, std::uint64_t lba, std::uint32_t count, std::span<const std::byte> in,
    bool fua, std::uint16_t placement_handle) noexcept {
  DeviceChannel* ch = find_channel(device_id);
  if (ch == nullptr || !ch->is_open()) [[unlikely]] {
    return std::unexpected(orbis::FsError::NotFound);
  }

  return write_channel(*ch, lba, count, in, fua, placement_handle);
}

orbis::Result<void> BlkTransport::zone_reset(std::uint64_t zone_start_lba) noexcept {
  if (m_primary == nullptr || !m_primary->is_open()) [[unlikely]] {
    return std::unexpected(orbis::FsError::IoError);
  }

  auto& ch = *m_primary;
  if (ch.zns_zone_secs == 0 ||
      !rt::blk::has_flag(ch.info.flags, rt::blk::DeviceFlags::SupportsDiscard)) {
    return std::unexpected(orbis::FsError::Unsupported);
  }

  auto zone_end = ulib::maths::checked_add(zone_start_lba, ch.zns_zone_secs);
  if ((zone_start_lba % ch.zns_zone_secs) != 0 || !zone_end || *zone_end > ch.info.block_count ||
      ch.zns_zone_secs > std::numeric_limits<std::uint32_t>::max()) [[unlikely]] {
    return std::unexpected(orbis::FsError::InvalidArgument);
  }

  return discard_channel(ch, zone_start_lba, static_cast<std::uint32_t>(ch.zns_zone_secs));
}

std::uint32_t BlkTransport::device_sector_size(std::uint16_t device_id) const noexcept {
  const DeviceChannel* ch = find_channel(device_id);
  return (ch != nullptr && ch->is_open()) ? ch->info.block_size : 0;
}

std::uint64_t BlkTransport::device_total_sectors(std::uint16_t device_id) const noexcept {
  const DeviceChannel* ch = find_channel(device_id);
  return (ch != nullptr && ch->is_open()) ? ch->info.block_count : 0;
}

orbis::Result<void> BlkTransport::read_device_sectors(std::uint16_t device_id, std::uint64_t lba,
                                                      std::uint32_t count,
                                                      std::span<std::byte> out) noexcept {
  DeviceChannel* ch = find_channel(device_id);
  if (ch == nullptr || !ch->is_open()) [[unlikely]] {
    return std::unexpected(orbis::FsError::NotFound);
  }

  return read_channel(*ch, lba, count, out);
}

orbis::Result<void> BlkTransport::write_device_sectors(std::uint16_t device_id, std::uint64_t lba,
                                                       std::uint32_t count,
                                                       std::span<const std::byte> in,
                                                       bool fua) noexcept {
  DeviceChannel* ch = find_channel(device_id);
  if (ch == nullptr || !ch->is_open()) [[unlikely]] {
    return std::unexpected(orbis::FsError::NotFound);
  }

  return write_channel(*ch, lba, count, in, fua, 0);
}

orbis::Result<void> BlkTransport::flush_device(std::uint16_t device_id) noexcept {
  DeviceChannel* ch = find_channel(device_id);
  if (ch == nullptr || !ch->is_open()) [[unlikely]] {
    return std::unexpected(orbis::FsError::NotFound);
  }

  return flush_channel(*ch);
}

orbis::Result<void> BlkTransport::discard_device(std::uint16_t device_id, std::uint64_t lba,
                                                 std::uint32_t count) noexcept {
  DeviceChannel* ch = find_channel(device_id);
  if (ch == nullptr || !ch->is_open()) [[unlikely]] {
    return std::unexpected(orbis::FsError::NotFound);
  }

  return discard_channel(*ch, lba, count);
}
}  // namespace user::orbis_srv
