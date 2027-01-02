export module erebus.orbis:volume_session_tx;

import std;
import erebus.libc;
export import :volume_decl;

namespace orbis {
template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
SessionTxSlot<Cache>* Volume<Dev, Cache, Rt>::find_session_tx(std::uint64_t owner_id,
                                                              std::uint64_t tx_id) noexcept {
  SessionTxSlot<Cache>* slot = nullptr;
  if (!m_session_txs.get(tx_id, slot) || slot == nullptr || slot->owner_id != owner_id) {
    return nullptr;
  }

  return slot;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::append_session_op(
    SessionTxSlot<Cache>& slot, const SessionOpHeader& hdr, std::string_view name1,
    std::string_view name2, std::span<const std::byte> payload) noexcept {
  auto n1 = ulib::maths::checked_add(sizeof(hdr), name1.size());
  auto n2 = n1 ? ulib::maths::checked_add(*n1, name2.size()) : std::nullopt;
  auto need = n2 ? ulib::maths::checked_add(*n2, payload.size()) : std::nullopt;
  auto total = need ? ulib::maths::checked_add(slot.used_bytes, *need) : std::nullopt;
  if (!total) [[unlikely]] {
    return std::unexpected(FsError::OutOfBounds);
  }

  if (auto r = slot.ensure_capacity(m_cache, *total); !r) {
    return r;
  }

  std::byte* dst = slot.stage.data() + slot.used_bytes;
  std::memcpy(dst, &hdr, sizeof(hdr));
  dst += sizeof(hdr);
  if (!name1.empty()) {
    std::memcpy(dst, name1.data(), name1.size());
    dst += name1.size();
  }

  if (!name2.empty()) {
    std::memcpy(dst, name2.data(), name2.size());
    dst += name2.size();
  }

  if (!payload.empty()) {
    std::memcpy(dst, payload.data(), payload.size());
  }

  slot.used_bytes = *total;
  ++slot.op_count;
  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<std::uint64_t> Volume<Dev, Cache, Rt>::tx_begin(std::uint64_t owner_id) noexcept {
  if (auto w = check_writable(); !w) {
    return std::unexpected(w.error());
  }

  SessionTxSlot<Cache>* slot = alloc_session_tx_slot();
  if (slot == nullptr) [[unlikely]] {
    return std::unexpected(FsError::OutOfMemory);
  }

  std::uint64_t tx_id = m_next_session_tx_id++;
  if (tx_id == 0) {
    tx_id = m_next_session_tx_id++;
  }

  SessionTxSlot<Cache>* existing = nullptr;
  while (tx_id == 0 || m_session_txs.get(tx_id, existing)) {
    tx_id = m_next_session_tx_id++;
  }

  slot->owner_id = owner_id;
  slot->tx_id = tx_id;
  if (!m_session_txs.insert(tx_id, slot)) [[unlikely]] {
    free_session_tx_slot(slot);
    return std::unexpected(FsError::OutOfMemory);
  }

  return tx_id;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::tx_stage_write(std::uint64_t owner_id, std::uint64_t tx_id,
                                                    std::uint64_t ino, std::uint64_t offset,
                                                    std::span<const std::byte> data) noexcept {
  if (data.size() > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(FsError::InvalidArgument);
  }

  auto* slot = find_session_tx(owner_id, tx_id);
  if (slot == nullptr) {
    return std::unexpected(FsError::NotFound);
  }

  SessionOpHeader hdr{};
  hdr.kind = SessionOpKind::Write;
  hdr.payload_len = static_cast<std::uint32_t>(data.size());
  hdr.arg0 = ino;
  hdr.arg1 = offset;
  return append_session_op(*slot, hdr, {}, {}, data);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::tx_stage_rename(std::uint64_t owner_id, std::uint64_t tx_id,
                                                     std::uint64_t old_dir,
                                                     std::string_view old_name,
                                                     std::uint64_t new_dir,
                                                     std::string_view new_name) noexcept {
  if (old_name.size() > std::numeric_limits<std::uint16_t>::max() ||
      new_name.size() > std::numeric_limits<std::uint16_t>::max()) {
    return std::unexpected(FsError::NameTooLong);
  }

  auto* slot = find_session_tx(owner_id, tx_id);
  if (slot == nullptr) {
    return std::unexpected(FsError::NotFound);
  }

  SessionOpHeader hdr{};
  hdr.kind = SessionOpKind::Rename;
  hdr.name1_len = static_cast<std::uint16_t>(old_name.size());
  hdr.name2_len = static_cast<std::uint16_t>(new_name.size());
  hdr.arg0 = old_dir;
  hdr.arg1 = new_dir;
  return append_session_op(*slot, hdr, old_name, new_name);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::tx_stage_unlink(std::uint64_t owner_id, std::uint64_t tx_id,
                                                     std::uint64_t dir_ino,
                                                     std::string_view name) noexcept {
  if (name.size() > std::numeric_limits<std::uint16_t>::max()) {
    return std::unexpected(FsError::NameTooLong);
  }

  auto* slot = find_session_tx(owner_id, tx_id);
  if (slot == nullptr) {
    return std::unexpected(FsError::NotFound);
  }

  SessionOpHeader hdr{};
  hdr.kind = SessionOpKind::Unlink;
  hdr.name1_len = static_cast<std::uint16_t>(name.size());
  hdr.arg0 = dir_ino;
  return append_session_op(*slot, hdr, name);
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::tx_abort(std::uint64_t owner_id,
                                              std::uint64_t tx_id) noexcept {
  auto* slot = find_session_tx(owner_id, tx_id);
  if (slot == nullptr) {
    return std::unexpected(FsError::NotFound);
  }

  (void)m_session_txs.erase(tx_id);
  free_session_tx_slot(slot);
  return {};
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
std::size_t Volume<Dev, Cache, Rt>::tx_rollback_owner(std::uint64_t owner_id) noexcept {
  std::size_t rolled_back = 0;
  while (true) {
    std::optional<std::pair<std::uint64_t, SessionTxSlot<Cache>*>> victim{};
    m_session_txs.range(0, std::numeric_limits<std::uint64_t>::max(),
                        [&](const std::uint64_t& k, SessionTxSlot<Cache>* slot) noexcept {
                          if (slot != nullptr && slot->owner_id == owner_id) {
                            victim = std::pair{k, slot};
                            return false;
                          }

                          return true;
                        });
    if (!victim) {
      break;
    }

    (void)m_session_txs.erase(victim->first);
    free_session_tx_slot(victim->second);
    ++rolled_back;
  }

  return rolled_back;
}

template <BlockTransport Dev, PageCacheBackend Cache, PlatformRuntime Rt>
Result<void> Volume<Dev, Cache, Rt>::tx_commit(std::uint64_t owner_id,
                                               std::uint64_t tx_id) noexcept {
  if (auto w = check_writable(); !w) {
    return w;
  }

  auto* slot = find_session_tx(owner_id, tx_id);
  if (slot == nullptr) {
    return std::unexpected(FsError::NotFound);
  }

  // Detach from m_session_txs before replay so failure or success always frees the slot once.
  (void)m_session_txs.erase(tx_id);

  TxGuard outer_tx{*this};
  if (auto r = outer_tx.begin(); !r) {
    free_session_tx_slot(slot);
    return r;
  }

  std::size_t off = 0;
  Result<void> apply_res{};
  while (off < slot->used_bytes && apply_res) {
    SessionOpHeader hdr{};
    std::memcpy(&hdr, slot->stage.data() + off, sizeof(hdr));
    off += sizeof(hdr);

    std::string_view name1{reinterpret_cast<const char*>(slot->stage.data() + off), hdr.name1_len};
    off += hdr.name1_len;
    std::string_view name2{reinterpret_cast<const char*>(slot->stage.data() + off), hdr.name2_len};
    off += hdr.name2_len;
    std::span<const std::byte> payload{slot->stage.data() + off, hdr.payload_len};
    off += hdr.payload_len;

    switch (hdr.kind) {
      case SessionOpKind::Write: {
        auto r = write(hdr.arg0, hdr.arg1, payload);
        if (!r) apply_res = std::unexpected(r.error());
        break;
      }
      case SessionOpKind::Truncate:
        apply_res = truncate(hdr.arg0, hdr.arg1);
        break;
      case SessionOpKind::CreateFile: {
        auto r = create_file(hdr.arg0, name1, hdr.mode_or_uid);
        if (!r) apply_res = std::unexpected(r.error());
        break;
      }
      case SessionOpKind::Mkdir: {
        auto r = mkdir(hdr.arg0, name1, hdr.mode_or_uid);
        if (!r) apply_res = std::unexpected(r.error());
        break;
      }
      case SessionOpKind::Unlink:
        apply_res = unlink(hdr.arg0, name1);
        break;
      case SessionOpKind::Rmdir:
        apply_res = rmdir(hdr.arg0, name1);
        break;
      case SessionOpKind::Rename:
        apply_res = rename(hdr.arg0, name1, hdr.arg1, name2);
        break;
      case SessionOpKind::Link:
        apply_res = link(hdr.arg0, name1, hdr.arg1);
        break;
      case SessionOpKind::SetXattr:
        apply_res = setxattr(hdr.arg0, name1, payload);
        break;
      case SessionOpKind::RemoveXattr:
        apply_res = removexattr(hdr.arg0, name1);
        break;
      case SessionOpKind::Chmod:
        apply_res = chmod(hdr.arg0, hdr.mode_or_uid);
        break;
      case SessionOpKind::Chown:
        apply_res = chown(hdr.arg0, hdr.mode_or_uid, hdr.gid);
        break;
      case SessionOpKind::Utimens:
        apply_res = utimens(hdr.arg0, hdr.arg1, hdr.arg2);
        break;
    }
  }

  free_session_tx_slot(slot);
  if (!apply_res) {
    return apply_res;
  }

  if (auto c = outer_tx.commit(); !c) {
    return c;
  }

  return fsync();
}

}  // namespace orbis
