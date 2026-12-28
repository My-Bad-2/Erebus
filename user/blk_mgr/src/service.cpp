module erebus.svc.blk_mgr;

import erebus.base;
import erebus.containers;
import erebus.format;
import erebus.libc;
import erebus.rt;
import erebus.sys;
import std;

namespace user::blk_mgr {

BlockManagerService::BlockManagerService(sys::CapId probe_notif) noexcept
    : m_probe_notif(probe_notif) {}

BlockManagerService::~BlockManagerService() noexcept {
  while (WatchEntry* w = m_watchers.first()) {
    erase_watcher(w);
  }

  while (DeviceEntry* dev = m_devices.first()) {
    erase_device(dev);
  }

  while (DriverEntry* drv = m_drivers.first()) {
    m_drivers.erase(*drv);
    if (!drv->endpoint.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, drv->endpoint);
    }

    delete drv;
  }
}

BlockManagerService::WatchEntry* BlockManagerService::find_watcher(
    std::uint32_t watch_id) noexcept {
  WatchEntry* candidate = m_watchers.lower_bound(
      watch_id,
      [](const WatchEntry& item, std::uint32_t key) noexcept { return item.watch_id < key; });
  return (candidate != nullptr && candidate->watch_id == watch_id) ? candidate : nullptr;
}

void BlockManagerService::erase_watcher(WatchEntry* w) noexcept {
  m_watchers.erase(*w);
  if (!w->notif.is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, w->notif);
  }

  delete w;
}

void BlockManagerService::notify_watchers() noexcept {
  ulib::Vector<sys::CapId> caps{};
  {
    rt::LockGuard guard{m_lock};
    for (const WatchEntry* w = m_watchers.first(); w != nullptr; w = WatchTree::next(*w)) {
      if (!w->notif.is_null()) {
        if (auto dup = sys::cap::copy(sys::NULL_CAP, w->notif, sys::NULL_CAP)) {
          if (!caps.push_back(*dup)) {
            (void)sys::cap::remove(sys::NULL_CAP, *dup);
          }
        }
      }
    }
  }

  for (sys::CapId c : caps) {
    (void)sys::ipc::signal(c);
    (void)sys::cap::remove(sys::NULL_CAP, c);
  }
}

BlockManagerService::DriverEntry* BlockManagerService::find_driver(
    std::uint32_t driver_id) noexcept {
  DriverEntry* candidate = m_drivers.lower_bound(
      driver_id,
      [](const DriverEntry& item, std::uint32_t key) noexcept { return item.driver_id < key; });
  if (candidate != nullptr && candidate->driver_id == driver_id) {
    return candidate;
  }

  return nullptr;
}

BlockManagerService::DeviceEntry* BlockManagerService::find_device(
    std::uint32_t global_id) noexcept {
  DeviceEntry* candidate = m_devices.lower_bound(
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
    DeviceEntry* next = DeviceDriverTree::next(*dev);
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
      auto body = req.read<rt::blk::RegisterDriverReq>();
      sys::CapId drv_ep = req.cap(0);
      if (!body || drv_ep.is_null() || body->count == 0 ||
          body->count > rt::blk::MAX_REGISTER_BATCH) [[unlikely]] {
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
      auto* driver = new DriverEntry{};

      std::uint32_t driver_id = 0;
      do {
        driver_id = m_next_driver_id++;
      } while (driver_id == 0 || find_driver(driver_id) != nullptr);

      driver->driver_id = driver_id;
      driver->owner_badge = req.badge();
      driver->endpoint = drv_ep;
      m_drivers.insert(*driver);

      for (std::uint32_t i = 0; i < body->count; ++i) {
        auto* dev = new DeviceEntry{};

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

    case MgrOp::AddDriverDevices: {
      req.release_caps(0);
      auto body = req.read<rt::blk::AddDriverDevicesReq>();
      if (!body || body->driver_id == 0 || body->count == 0 ||
          body->count > rt::blk::MAX_REGISTER_BATCH) [[unlikely]] {
        return Reply::error(sys::Error::InvalidArgument);
      }

      for (std::uint32_t i = 0; i < body->count; ++i) {
        if (body->local_device_ids[i] == 0) [[unlikely]] {
          return Reply::error(sys::Error::InvalidArgument);
        }

        for (std::uint32_t j = i + 1; j < body->count; ++j) {
          if (body->local_device_ids[i] == body->local_device_ids[j]) [[unlikely]] {
            return Reply::error(sys::Error::InvalidArgument);
          }
        }
      }

      rt::LockGuard guard{m_lock};
      const DriverEntry* driver = find_driver(body->driver_id);
      if (driver == nullptr) {
        return Reply::error(sys::Error::NotFound);
      }

      if (driver->owner_badge != req.badge()) [[unlikely]] {
        return Reply::error(sys::Error::AccessDenied);
      }

      for (const DeviceEntry *existing = m_devices_by_driver.lower_bound(
               body->driver_id, [](const DeviceEntry& item,
                                   std::uint32_t key) noexcept { return item.driver_id < key; });
           existing != nullptr && existing->driver_id == body->driver_id;
           existing = DeviceDriverTree::next(*existing)) {
        for (std::uint32_t i = 0; i < body->count; ++i) {
          if (existing->local_id == body->local_device_ids[i]) [[unlikely]] {
            return Reply::error(sys::Error::InvalidArgument);
          }
        }
      }

      ulib::Vector<DeviceEntry*> added{};
      if (!added.reserve(body->count)) [[unlikely]] {
        return Reply::error(sys::Error::OutOfMemory);
      }

      for (std::uint32_t i = 0; i < body->count; ++i) {
        auto* dev = new DeviceEntry{};

        std::uint32_t global_id = 0;
        do {
          global_id = m_next_global_id++;
        } while (global_id == 0 || find_device(global_id) != nullptr);

        rt::blk::DeviceInfo placeholder{};
        placeholder.device_id = global_id;

        dev->global_id = global_id;
        dev->driver_id = body->driver_id;
        dev->local_id = body->local_device_ids[i];
        dev->info = placeholder;
        dev->needs_probe = true;

        m_devices.insert(*dev);
        m_devices_by_driver.insert(*dev);
        (void)added.push_back(dev);
      }

      if (!m_probe_notif.is_null()) {
        (void)sys::ipc::signal(m_probe_notif);
      }

      return Reply::ok();
    }

    case MgrOp::ListDevices: {
      req.release_caps(0);
      auto body = req.read<rt::blk::ListReq>();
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
      auto body = req.read<rt::blk::GlobalIdReq>();
      if (!body) [[unlikely]] {
        return Reply::error(body.error());
      }

      rt::LockGuard guard{m_lock};
      const DeviceEntry* dev = find_device(body->global_id);
      if (dev == nullptr || dev->needs_probe) {
        return Reply::error(sys::Error::NotFound);
      }

      return Reply::ok(dev->info);
    }

    case MgrOp::OpenDevice: {
      req.release_caps(0);
      auto body = req.read<rt::blk::GlobalIdReq>();
      if (!body) [[unlikely]] {
        return Reply::error(body.error());
      }

      rt::LockGuard guard{m_lock};
      const DeviceEntry* dev = find_device(body->global_id);
      if (dev == nullptr || dev->needs_probe) {
        return Reply::error(sys::Error::NotFound);
      }

      const DriverEntry* drv = find_driver(dev->driver_id);
      if (drv == nullptr || drv->endpoint.is_null()) [[unlikely]] {
        return Reply::error(sys::Error::NotFound);
      }

      // Mint a badged client cap directly to the driver process (1-hop I/O, no Mint right).
      std::uint64_t client_badge = req.badge() != 0 ? req.badge() : 1;
      sys::CapTransfer driver_cap{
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

      auto body = req.read<rt::rpc::OwnerReq>();
      if (!body || body->owner_badge == 0) [[unlikely]] {
        return Reply::error(sys::Error::InvalidArgument);
      }

      ulib::Vector<sys::CapId> active_driver_eps{};
      bool removed_any_devices = false;
      {
        rt::LockGuard guard{m_lock};
        for (WatchEntry* w = m_watchers.first(); w != nullptr;) {
          WatchEntry* next = WatchTree::next(*w);
          if (w->owner_badge == body->owner_badge) {
            erase_watcher(w);
          }

          w = next;
        }

        for (DriverEntry* drv = m_drivers.first(); drv != nullptr;) {
          DriverEntry* next = DriverTree::next(*drv);
          if (drv->owner_badge == body->owner_badge) {
            removed_any_devices = true;
            erase_driver(drv);
          } else if (!drv->endpoint.is_null()) {
            // Duplicate cap under m_lock so a concurrent ReleaseOwner cannot remove it mid-RPC.
            if (auto dup = sys::cap::copy(sys::NULL_CAP, drv->endpoint, sys::NULL_CAP)) {
              if (!active_driver_eps.push_back(*dup)) {
                (void)sys::cap::remove(sys::NULL_CAP, *dup);
              }
            }
          }

          drv = next;
        }
      }

      if (removed_any_devices) {
        notify_watchers();
      }

      // Forward ReleaseOwner outside m_lock so a slow driver cannot stall discovery.
      for (sys::CapId ep : active_driver_eps) {
        (void)rt::blk::DriverClient{ep}.release_owner(body->owner_badge);
        (void)sys::cap::remove(sys::NULL_CAP, ep);
      }

      return Reply::ok();
    }

    case MgrOp::WatchDevices: {
      sys::CapId notif = req.cap(0);
      if (notif.is_null()) [[unlikely]] {
        req.release_caps(0);
        return Reply::error(sys::Error::InvalidArgument);
      }

      req.release_caps(1);
      auto* w = new (std::nothrow_t{}) WatchEntry{};
      if (w == nullptr) [[unlikely]] {
        (void)sys::cap::remove(sys::NULL_CAP, notif);
        return Reply::error(sys::Error::OutOfMemory);
      }

      std::uint32_t id = 0;
      {
        rt::LockGuard guard{m_lock};
        do {
          id = m_next_watch_id++;
        } while (id == 0 || find_watcher(id) != nullptr);

        w->watch_id = id;
        w->owner_badge = req.badge();
        w->notif = notif;
        m_watchers.insert(*w);
      }

      return Reply::ok(rt::blk::WatchReply{.watch_id = id});
    }

    case MgrOp::UnwatchDevices: {
      req.release_caps(0);
      auto body = req.read<rt::blk::WatchIdReq>();
      if (!body || body->watch_id == 0) [[unlikely]] {
        return Reply::error(sys::Error::InvalidArgument);
      }

      rt::LockGuard guard{m_lock};
      WatchEntry* w = find_watcher(body->watch_id);
      if (w == nullptr) {
        return Reply::error(sys::Error::NotFound);
      }

      if (req.badge() != 0 && w->owner_badge != req.badge()) [[unlikely]] {
        return Reply::error(sys::Error::AccessDenied);
      }

      erase_watcher(w);
      return Reply::ok();
    }

    case MgrOp::RemoveDriverDevices: {
      req.release_caps(0);
      auto body = req.read<rt::blk::RemoveDriverDevicesReq>();
      if (!body || body->driver_id == 0 || body->count == 0 ||
          body->count > rt::blk::MAX_REGISTER_BATCH) [[unlikely]] {
        return Reply::error(sys::Error::InvalidArgument);
      }

      bool removed_any = false;
      {
        rt::LockGuard guard{m_lock};
        const DriverEntry* drv = find_driver(body->driver_id);
        if (drv == nullptr) {
          return Reply::error(sys::Error::NotFound);
        }

        if (drv->owner_badge != req.badge()) [[unlikely]] {
          return Reply::error(sys::Error::AccessDenied);
        }

        ulib::Vector<std::uint32_t> removed_globals{};
        for (DeviceEntry *dev = m_devices_by_driver.lower_bound(
                 body->driver_id, [](const DeviceEntry& item,
                                     std::uint32_t key) noexcept { return item.driver_id < key; });
             dev != nullptr && dev->driver_id == body->driver_id;) {
          DeviceEntry* next = DeviceDriverTree::next(*dev);
          bool match = false;
          for (std::uint32_t i = 0; i < body->count; ++i) {
            if (body->local_device_ids[i] != 0 && dev->local_id == body->local_device_ids[i]) {
              match = true;
              break;
            }
          }

          if (match) {
            (void)removed_globals.push_back(dev->global_id);
            erase_device(dev);
            removed_any = true;
          }

          dev = next;
        }

        // Also remove any child partition slices belonging to removed whole disks.
        if (!removed_globals.empty()) {
          for (DeviceEntry* dev = m_devices.first(); dev != nullptr;) {
            DeviceEntry* next = DeviceGlobalTree::next(*dev);
            bool orphan_slice = false;
            for (std::uint32_t pgid : removed_globals) {
              if (dev->info.parent_id == pgid) {
                orphan_slice = true;
                break;
              }
            }

            if (orphan_slice) {
              erase_device(dev);
              removed_any = true;
            }

            dev = next;
          }
        }
      }

      if (removed_any) {
        notify_watchers();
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
        DeviceEntry* next = DeviceGlobalTree::next(*dev);
        if (!dev->needs_probe) {
          dev = next;
          continue;
        }

        const DriverEntry* drv = find_driver(dev->driver_id);
        auto ep_dup = (drv != nullptr && !drv->endpoint.is_null())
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

    rt::UniqueCap ep_guard{drv_ep};

    rt::blk::DriverClient client{drv_ep};
    auto info = client.get_info(local_id);
    if (!info || info->block_size < 512 || !std::has_single_bit(info->block_size)) {
      rt::LockGuard guard{m_lock};
      if (DeviceEntry* dev = find_device(global_id)) {
        erase_device(dev);
      }

      continue;
    }

    rt::blk::DeviceInfo published_info = *info;
    published_info.device_id = global_id;
    published_info.parent_id = 0;

    // Out-of-process partition probe over a temporary IoRing session.
    ulib::Vector<PartitionDesc> parts{};
    std::uint32_t hdr_sectors =
        static_cast<std::uint32_t>(std::min<std::uint64_t>(info->block_count, 2));
    if (hdr_sectors >= 1) {
      auto hdr_raw_bytes = ulib::maths::checked_mul<std::size_t>(hdr_sectors, info->block_size);
      auto hdr_vmo_bytes = hdr_raw_bytes
                               ? ulib::maths::align_up_checked(*hdr_raw_bytes, sys::PAGE_SIZE)
                               : std::nullopt;
      if (hdr_vmo_bytes) {
        if (auto hdr_vmo = sys::cap::create_vmo(*hdr_vmo_bytes)) {
          std::size_t hdr_pages = *hdr_vmo_bytes / sys::PAGE_SIZE;
          if (auto hdr_map =
                  sys::mem::map_object(*hdr_vmo, sys::AccessFlags::ReadWrite, 0, hdr_pages)) {
            if (auto hdr_buf_id = client.register_buffer(*hdr_vmo, *hdr_vmo_bytes, true)) {
              if (auto session = rt::blk::QueueSession::open(drv_ep, local_id)) {
                auto try_read_gpt = [&](std::span<const std::byte> hdr_sector,
                                        std::uint64_t expected_hdr_lba) noexcept -> bool {
                  auto gpt = inspect_gpt_header(hdr_sector, expected_hdr_lba, info->block_size,
                                                info->block_count);
                  if (!gpt || gpt->entry_array_sectors == 0 ||
                      gpt->entry_array_sectors > std::numeric_limits<std::uint32_t>::max()) {
                    return false;
                  }

                  auto entry_read_bytes = ulib::maths::checked_mul<std::size_t>(
                      static_cast<std::size_t>(gpt->entry_array_sectors), info->block_size);
                  auto entry_vmo_bytes = entry_read_bytes ? ulib::maths::align_up_checked(
                                                                *entry_read_bytes, sys::PAGE_SIZE)
                                                          : std::nullopt;
                  if (!entry_vmo_bytes ||
                      gpt->entry_array_bytes > static_cast<std::uint64_t>(*entry_read_bytes)) {
                    return false;
                  }

                  bool ok = false;
                  if (auto entry_vmo = sys::cap::create_vmo(*entry_vmo_bytes)) {
                    std::size_t entry_pages = *entry_vmo_bytes / sys::PAGE_SIZE;
                    if (auto entry_map = sys::mem::map_object(
                            *entry_vmo, sys::AccessFlags::ReadWrite, 0, entry_pages)) {
                      if (auto entry_buf_id =
                              client.register_buffer(*entry_vmo, *entry_vmo_bytes, true)) {
                        rt::blk::SqEntry entry_sqe{
                            .user_data = 3,
                            .lba = gpt->partition_entry_lba,
                            .count = static_cast<std::uint32_t>(gpt->entry_array_sectors),
                            .buf_id = *entry_buf_id,
                            .buf_offset = 0,
                            .op = rt::blk::IoOp::Read,
                        };
                        auto entry_cqe = session->submit_sync(entry_sqe);
                        if (entry_cqe && entry_cqe->status == sys::Error::Success) {
                          std::span entry_span{static_cast<const std::byte*>(*entry_map),
                                               static_cast<std::size_t>(gpt->entry_array_bytes)};
                          ok = parse_gpt_entries(hdr_sector, expected_hdr_lba, entry_span,
                                                 info->block_size, info->block_count, parts);
                        }

                        (void)client.unregister_buffer(*entry_buf_id);
                      }

                      (void)sys::mem::unmap(*entry_map);
                    }

                    (void)sys::cap::remove(sys::NULL_CAP, *entry_vmo);
                  }

                  return ok;
                };

                rt::blk::SqEntry hdr_sqe{
                    .user_data = 1,
                    .lba = 0,
                    .count = hdr_sectors,
                    .buf_id = *hdr_buf_id,
                    .buf_offset = 0,
                    .op = rt::blk::IoOp::Read,
                };
                auto hdr_cqe = session->submit_sync(hdr_sqe);
                if (hdr_cqe && hdr_cqe->status == sys::Error::Success) {
                  const auto* hdr_bytes = static_cast<const std::byte*>(*hdr_map);
                  std::span lba0{hdr_bytes, info->block_size};
                  bool gpt_ok = false;

                  if (hdr_sectors >= 2) {
                    std::span lba1{hdr_bytes + info->block_size, info->block_size};
                    gpt_ok = try_read_gpt(lba1, 1);
                  }

                  bool protective_mbr = has_protective_mbr(lba0, info->block_size);
                  if (!gpt_ok && protective_mbr && info->block_count >= 2) {
                    std::uint64_t backup_lba = info->block_count - 1;
                    rt::blk::SqEntry backup_sqe{
                        .user_data = 2,
                        .lba = backup_lba,
                        .count = 1,
                        .buf_id = *hdr_buf_id,
                        .buf_offset = 0,
                        .op = rt::blk::IoOp::Read,
                    };
                    auto backup_cqe = session->submit_sync(backup_sqe);
                    if (backup_cqe && backup_cqe->status == sys::Error::Success) {
                      gpt_ok = try_read_gpt(lba0, backup_lba);
                    }
                  }

                  if (!gpt_ok && !protective_mbr) {
                    parts = parse_partitions(lba0, info->block_size, info->block_count);
                  }
                }
              }

              (void)client.unregister_buffer(*hdr_buf_id);
            }

            (void)sys::mem::unmap(*hdr_map);
          }

          (void)sys::cap::remove(sys::NULL_CAP, *hdr_vmo);
        }
      }
    }

    // Commit whole disk if the driver and device are still active.
    {
      rt::LockGuard guard{m_lock};
      DeviceEntry* dev = find_device(global_id);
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
          .partition_index = part.index,
          .mbr_type = part.mbr_type,
          .is_gpt = static_cast<std::uint8_t>(part.is_gpt ? 1 : 0),
          .type_guid = part.type_guid,
          .unique_guid = part.unique_guid,
      };

      auto base_name = published_info.name_view();
      char slice_name[rt::blk::MAX_NAME_LEN]{};
      ulib::StringBuffer sb{slice_name, sizeof(slice_name)};
      ulib::format_to(sb, "{}p{}", base_name, part.index);
      std::string_view sv = sb.view();
      std::memcpy(sreq.name, sv.data(), sv.size());

      auto slice_local_id = client.create_slice(sreq);
      if (!slice_local_id) {
        continue;
      }

      rt::LockGuard guard{m_lock};
      if (find_driver(driver_id) == nullptr || find_device(global_id) == nullptr) {
        break;
      }

      auto* dev = new DeviceEntry{};

      std::uint32_t slice_global_id = 0;
      do {
        slice_global_id = m_next_global_id++;
      } while (slice_global_id == 0 || find_device(slice_global_id) != nullptr);

      rt::blk::DeviceInfo slice_info = published_info;
      slice_info.device_id = slice_global_id;
      slice_info.parent_id = global_id;
      slice_info.block_count = part.block_count;
      slice_info.flags = slice_info.flags | rt::blk::DeviceFlags::Slice;
      slice_info.partition_index = part.index;
      slice_info.mbr_type = part.mbr_type;
      slice_info.is_gpt = static_cast<std::uint8_t>(part.is_gpt ? 1 : 0);
      slice_info.type_guid = part.type_guid;
      slice_info.unique_guid = part.unique_guid;
      std::memcpy(slice_info.name, sreq.name, rt::blk::MAX_NAME_LEN);

      dev->global_id = slice_global_id;
      dev->driver_id = driver_id;
      dev->local_id = *slice_local_id;
      dev->info = slice_info;
      dev->needs_probe = false;
      m_devices.insert(*dev);
      m_devices_by_driver.insert(*dev);
    }

    notify_watchers();
  }
}
}  // namespace user::blk_mgr
