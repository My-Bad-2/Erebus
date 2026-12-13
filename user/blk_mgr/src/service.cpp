#include "blk_mgr/service.hpp"

#include <string.h>

#include <algorithm>
#include <bit>
#include <kformat.hpp>
#include <maths.hpp>
#include <new>
#include <utility>
#include <vector.hpp>

#include "blk_mgr/partition.hpp"
#include "sys/syscalls.hpp"

namespace user::blk_mgr {
namespace {
// LBA 0 (MBR) + LBA 1 (GPT hdr) + LBA 2..33 (128 entries)
constexpr std::uint32_t PROBE_SECTORS = 34;
constexpr std::uint32_t MAX_BLOCK_BYTES = 65536;
}  // namespace

BlockManagerService::BlockManagerService(sys::CapId probe_notif) noexcept
    : m_probe_notif(probe_notif) {}

BlockManagerService::~BlockManagerService() noexcept {
  while (DeviceEntry* const dev = m_devices.first()) {
    erase_device(dev);
  }

  while (DriverEntry* const drv = m_drivers.first()) {
    m_drivers.erase(*drv);
    if (!drv->endpoint.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, drv->endpoint);
    }

    delete drv;
  }
}

BlockManagerService::DriverEntry* BlockManagerService::find_driver(
    std::uint32_t driver_id) noexcept {
  DriverEntry* const candidate = m_drivers.lower_bound(
      driver_id,
      [](const DriverEntry& item, std::uint32_t key) noexcept { return item.driver_id < key; });
  if (candidate != nullptr && candidate->driver_id == driver_id) {
    return candidate;
  }

  return nullptr;
}

BlockManagerService::DeviceEntry* BlockManagerService::find_device(
    std::uint32_t global_id) noexcept {
  DeviceEntry* const candidate = m_devices.lower_bound(
      global_id,
      [](const DeviceEntry& item, std::uint32_t key) noexcept { return item.global_id < key; });
  if (candidate != nullptr && candidate->global_id == global_id) {
    return candidate;
  }

  return nullptr;
}

void BlockManagerService::erase_device(DeviceEntry* dev) noexcept {
  m_devices.erase(*dev);
  m_devices_by_driver.erase(*dev);
  delete dev;
}

void BlockManagerService::erase_driver(DriverEntry* drv) noexcept {
  DeviceEntry* dev = m_devices_by_driver.lower_bound(
      drv->driver_id,
      [](const DeviceEntry& item, std::uint32_t key) noexcept { return item.driver_id < key; });
  while (dev != nullptr && dev->driver_id == drv->driver_id) {
    DeviceEntry* const next = DeviceDriverTree::next(*dev);
    erase_device(dev);
    dev = next;
  }

  m_drivers.erase(*drv);
  if (!drv->endpoint.is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, drv->endpoint);
  }

  delete drv;
}

rt::rpc::Reply BlockManagerService::handle(const rt::rpc::Request& req) noexcept {
  using rt::blk::MgrOp;
  using rt::rpc::Reply;

  switch (static_cast<MgrOp>(req.label())) {
    case MgrOp::RegisterDriver: {
      const auto body = req.read<rt::blk::RegisterDriverReq>();
      const sys::CapId drv_ep = req.cap(0);
      if (!body || drv_ep.is_null() || body->count == 0 ||
          body->count > rt::blk::MAX_DRIVER_DEVICES) [[unlikely]] {
        req.release_caps(0);
        return Reply::error(sys::Error::InvalidArgument);
      }

      for (std::uint32_t i = 0; i < body->count; ++i) {
        if (body->local_device_ids[i] == 0) [[unlikely]] {
          req.release_caps(0);
          return Reply::error(sys::Error::InvalidArgument);
        }

        for (std::uint32_t j = i + 1; j < body->count; ++j) {
          if (body->local_device_ids[i] == body->local_device_ids[j]) [[unlikely]] {
            req.release_caps(0);
            return Reply::error(sys::Error::InvalidArgument);
          }
        }
      }

      req.release_caps(1);

      rt::LockGuard guard{m_lock};
      auto* const driver = new (std::nothrow_t{}) DriverEntry{};
      if (driver == nullptr) [[unlikely]] {
        (void)sys::cap::remove(sys::NULL_CAP, drv_ep);
        return Reply::error(sys::Error::OutOfMemory);
      }

      std::uint32_t driver_id = 0;
      do {
        driver_id = m_next_driver_id++;
      } while (driver_id == 0 || find_driver(driver_id) != nullptr);

      driver->driver_id = driver_id;
      driver->owner_badge = req.badge();
      driver->endpoint = drv_ep;
      m_drivers.insert(*driver);

      for (std::uint32_t i = 0; i < body->count; ++i) {
        auto* const dev = new (std::nothrow_t{}) DeviceEntry{};
        if (dev == nullptr) [[unlikely]] {
          erase_driver(driver);
          return Reply::error(sys::Error::OutOfMemory);
        }

        std::uint32_t global_id = 0;
        do {
          global_id = m_next_global_id++;
        } while (global_id == 0 || find_device(global_id) != nullptr);

        rt::blk::DeviceInfo placeholder{};
        placeholder.device_id = global_id;

        dev->global_id = global_id;
        dev->driver_id = driver_id;
        dev->local_id = body->local_device_ids[i];
        dev->info = placeholder;
        dev->needs_probe = true;

        m_devices.insert(*dev);
        m_devices_by_driver.insert(*dev);
      }

      if (!m_probe_notif.is_null()) {
        (void)sys::ipc::signal(m_probe_notif);
      }

      return Reply::ok(rt::blk::DriverHandleReply{.driver_id = driver_id});
    }

    case MgrOp::ListDevices: {
      req.release_caps(0);
      const auto body = req.read<rt::blk::ListReq>();
      if (!body) [[unlikely]] {
        return Reply::error(body.error());
      }

      rt::blk::ListReply reply{};
      rt::LockGuard guard{m_lock};
      std::uint32_t seen = 0;
      for (const DeviceEntry* dev = m_devices.first(); dev != nullptr;
           dev = DeviceGlobalTree::next(*dev)) {
        if (dev->needs_probe) {
          continue;
        }

        if (seen >= body->start_index && reply.count < rt::blk::MAX_LIST_ENTRIES) {
          reply.entries[reply.count++] = dev->info;
        }

        ++seen;
      }

      reply.total = seen;
      return Reply::ok(reply);
    }

    case MgrOp::GetDeviceInfo: {
      req.release_caps(0);
      const auto body = req.read<rt::blk::GlobalIdReq>();
      if (!body) [[unlikely]] {
        return Reply::error(body.error());
      }

      rt::LockGuard guard{m_lock};
      const DeviceEntry* const dev = find_device(body->global_id);
      if (dev == nullptr || dev->needs_probe) {
        return Reply::error(sys::Error::NotFound);
      }

      return Reply::ok(dev->info);
    }

    case MgrOp::OpenDevice: {
      req.release_caps(0);
      const auto body = req.read<rt::blk::GlobalIdReq>();
      if (!body) [[unlikely]] {
        return Reply::error(body.error());
      }

      rt::LockGuard guard{m_lock};
      const DeviceEntry* const dev = find_device(body->global_id);
      if (dev == nullptr || dev->needs_probe) {
        return Reply::error(sys::Error::NotFound);
      }

      const DriverEntry* const drv = find_driver(dev->driver_id);
      if (drv == nullptr || drv->endpoint.is_null()) [[unlikely]] {
        return Reply::error(sys::Error::NotFound);
      }

      // Mint a badged client cap directly to the driver process (1-hop I/O, no Mint right).
      const std::uint64_t client_badge = req.badge() != 0 ? req.badge() : 1;
      const sys::CapTransfer driver_cap{
          .src_cap = drv->endpoint,
          .rights_mask = sys::CapRights::ClientCall | sys::CapRights::Grant,
          .new_badge = client_badge,
      };
      return Reply::ok(
          rt::blk::OpenDeviceReply{.local_device_id = dev->local_id, .info = dev->info},
          std::span{&driver_cap, 1});
    }

    case MgrOp::ReleaseOwner: {
      req.release_caps(0);
      if (req.badge() != 0) [[unlikely]] {
        return Reply::error(sys::Error::AccessDenied);
      }

      const auto body = req.read<rt::blk::OwnerReq>();
      if (!body || body->owner_badge == 0) [[unlikely]] {
        return Reply::error(sys::Error::InvalidArgument);
      }

      ulib::Vector<sys::CapId> active_driver_eps{};
      {
        rt::LockGuard guard{m_lock};
        for (DriverEntry* drv = m_drivers.first(); drv != nullptr;) {
          DriverEntry* const next = DriverTree::next(*drv);
          if (drv->owner_badge == body->owner_badge) {
            erase_driver(drv);
          } else if (!drv->endpoint.is_null()) {
            // Duplicate cap under m_lock so a concurrent ReleaseOwner cannot remove it mid-RPC.
            if (const auto dup = sys::cap::copy(sys::NULL_CAP, drv->endpoint, sys::NULL_CAP)) {
              if (!active_driver_eps.push_back(*dup)) {
                (void)sys::cap::remove(sys::NULL_CAP, *dup);
              }
            }
          }

          drv = next;
        }
      }

      // Forward ReleaseOwner outside m_lock so a slow driver cannot stall discovery.
      for (const sys::CapId ep : active_driver_eps) {
        (void)rt::blk::DriverClient{ep}.release_owner(body->owner_badge);
        (void)sys::cap::remove(sys::NULL_CAP, ep);
      }

      return Reply::ok();
    }

    default:
      req.release_caps(0);
      return Reply::error(sys::Error::NotImplemented);
  }
}

void BlockManagerService::probe_pending_disks() noexcept {
  while (true) {
    std::uint32_t global_id = 0;
    std::uint32_t driver_id = 0;
    std::uint32_t local_id = 0;
    sys::CapId drv_ep = sys::NULL_CAP;

    {
      rt::LockGuard guard{m_lock};
      for (DeviceEntry* dev = m_devices.first(); dev != nullptr;) {
        DeviceEntry* const next = DeviceGlobalTree::next(*dev);
        if (!dev->needs_probe) {
          dev = next;
          continue;
        }

        const DriverEntry* const drv = find_driver(dev->driver_id);
        const auto ep_dup = (drv != nullptr && !drv->endpoint.is_null())
                                ? sys::cap::copy(sys::NULL_CAP, drv->endpoint, sys::NULL_CAP)
                                : sys::Result<sys::CapId>{std::unexpected(sys::Error::NotFound)};
        if (!ep_dup) {
          erase_device(dev);
          dev = next;
          continue;
        }

        global_id = dev->global_id;
        driver_id = dev->driver_id;
        local_id = dev->local_id;
        drv_ep = *ep_dup;
        break;
      }
    }

    if (global_id == 0) {
      return;
    }

    struct EpGuard {
      sys::CapId ep;
      ~EpGuard() noexcept { (void)sys::cap::remove(sys::NULL_CAP, ep); }
    } ep_guard{drv_ep};

    const rt::blk::DriverClient client{drv_ep};
    const auto info = client.get_info(local_id);
    if (!info || info->block_size < 512 || !std::has_single_bit(info->block_size) ||
        info->block_size > MAX_BLOCK_BYTES) {
      rt::LockGuard guard{m_lock};
      if (DeviceEntry* const dev = find_device(global_id)) {
        erase_device(dev);
      }

      continue;
    }

    rt::blk::DeviceInfo published_info = *info;
    published_info.device_id = global_id;
    published_info.parent_id = 0;

    // Out-of-process partition probe over a temporary IoRing session.
    ulib::Vector<PartitionDesc> parts{};
    const std::uint32_t sectors_to_read = std::min<std::uint64_t>(info->block_count, PROBE_SECTORS);
    if (sectors_to_read >= 1) {
      const auto raw_bytes =
          ulib::maths::checked_mul<std::size_t>(sectors_to_read, info->block_size);
      const auto vmo_bytes =
          raw_bytes ? ulib::maths::align_up_checked(*raw_bytes, rt::blk::PAGE_SIZE) : std::nullopt;
      if (vmo_bytes) {
        if (const auto vmo = sys::cap::create_vmo(*vmo_bytes)) {
          const std::size_t pages = *vmo_bytes / rt::blk::PAGE_SIZE;
          if (const auto mapped =
                  sys::mem::map_object(*vmo, sys::AccessFlags::ReadWrite, 0, pages)) {
            if (const auto buf_id = client.register_buffer(*vmo, *vmo_bytes, true)) {
              if (auto session = rt::blk::QueueSession::open(drv_ep, local_id)) {
                const rt::blk::SqEntry sqe{
                    .user_data = 1,
                    .lba = 0,
                    .count = sectors_to_read,
                    .buf_id = *buf_id,
                    .buf_offset = 0,
                    .op = rt::blk::IoOp::Read,
                };
                const auto cqe = session->submit_sync(sqe);
                if (cqe && cqe->status == sys::Error::Success) {
                  parts = parse_partitions(
                      std::span{static_cast<const std::byte*>(*mapped), *raw_bytes},
                      info->block_size, info->block_count);
                }
              }

              (void)client.unregister_buffer(*buf_id);
            }

            (void)sys::mem::unmap(*mapped);
          }

          (void)sys::cap::remove(sys::NULL_CAP, *vmo);
        }
      }
    }

    // Commit whole disk if the driver and device are still active.
    {
      rt::LockGuard guard{m_lock};
      DeviceEntry* const dev = find_device(global_id);
      if (dev == nullptr || find_driver(driver_id) == nullptr) {
        continue;
      }

      dev->info = published_info;
      dev->needs_probe = false;
    }

    for (const PartitionDesc& part : parts) {
      rt::blk::CreateSliceReq sreq{
          .parent_id = local_id,
          .flags = 0,
          .start_lba = part.start_lba,
          .block_count = part.block_count,
      };

      const auto base_name = published_info.name_view();
      char slice_name[rt::blk::MAX_NAME_LEN]{};
      ulib::StringBuffer sb{slice_name, sizeof(slice_name)};
      ulib::format_to(sb, "{}p{}", base_name, part.index);
      const std::string_view sv = sb.view();
      ulib::memcpy(sreq.name, sv.data(), sv.size());

      const auto slice_local_id = client.create_slice(sreq);
      if (!slice_local_id) {
        continue;
      }

      rt::LockGuard guard{m_lock};
      if (find_driver(driver_id) == nullptr || find_device(global_id) == nullptr) {
        break;
      }

      auto* const dev = new (std::nothrow_t{}) DeviceEntry{};
      if (dev == nullptr) [[unlikely]] {
        break;
      }

      std::uint32_t slice_global_id = 0;
      do {
        slice_global_id = m_next_global_id++;
      } while (slice_global_id == 0 || find_device(slice_global_id) != nullptr);

      rt::blk::DeviceInfo slice_info = published_info;
      slice_info.device_id = slice_global_id;
      slice_info.parent_id = global_id;
      slice_info.block_count = part.block_count;
      slice_info.flags = slice_info.flags | rt::blk::DeviceFlags::Slice;
      ulib::memcpy(slice_info.name, sreq.name, rt::blk::MAX_NAME_LEN);

      dev->global_id = slice_global_id;
      dev->driver_id = driver_id;
      dev->local_id = *slice_local_id;
      dev->info = slice_info;
      dev->needs_probe = false;
      m_devices.insert(*dev);
      m_devices_by_driver.insert(*dev);
    }
  }
}
}  // namespace user::blk_mgr
