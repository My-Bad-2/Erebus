# Virtual filesystem (VFS)

The VFS subsystem provides a two-plane, capability-based namespace and file I/O architecture in user space. A central control-plane service (`vfs.elf`) manages the mount table and `/dev` device nodes, while clients perform direct 1-hop RPC, shared-VMO, and async `IoRing` I/O against filesystem servers hosted on `erebus::vfs_server`.

## Architecture

```text
  client process
    |-- VfsClient ("vfs", erebus.vfs.mgr.v1) --------> VfsService (user/vfs/)
    |     Mount / Unmount / ResolveMount                 |-- "/"   -> TmpFs (FsServer)
    |     PublishDevice / UnpublishDevice                |-- "/dev" -> DevTmpFs (FsServer)
    |
    '-- Namespace / File / FsClient / RingSession
          (1-hop badged ep, erebus.vfs.fs.v1) -------> target FsServer (libvfs-server)
                                                         '-- FsBackend (TmpFs, DevTmpFs, ...)
```

- **Control plane (`erebus.vfs.mgr.v1`)**: `VfsService` resolves mount prefixes with longest-match, validates mounted endpoints, mints per-client badged filesystem capabilities, and routes `/dev` device publication to `DevTmpFs`.
- **Data plane (`erebus.vfs.fs.v1`)**: Clients talk directly to the target `FsServer` without proxying through `vfs.elf`. Mount crossings inside an `FsServer` return `OpenStatus::Reparse` with an endpoint capability and attenuated `MountFlags`; device nodes return `OpenStatus::Service` with the driver's RPC endpoint.
- **Process isolation**: Each `Namespace` holds a dynamically grown `ulib::Vector` of local prefix bindings (no fixed entry cap), canonicalizes paths before IPC, enforces `max_rights` locally, and chases up to `MAX_REPARSE_HOPS` (8) mount crossings.

## Module layout

- `user/libs/librt/interface/vfs_types.cppm`: Protocol IDs (`MGR_PROTOCOL_ID`, `FS_PROTOCOL_ID`), constants, enums/validators (`NodeKind`, `Rights`, `OpenDisposition`, `ShareMode`, `MountFlags`, `IoFlags`, `FsCaps`, `XattrFlags`, `SetAttrMask`, `OpenStatus`, `VfsOp`, `FsOp`, `RingOp`), badge-packing helpers, `FsSqe`/`FsCqe`/`RingLayout`, and `rpc::Payload` wire structs with `checked_*()` path accessors.
- `user/libs/librt/interface/vfs_path.cppm`: Shared `constexpr` canonical path parser (`canonicalize_path()`, `is_canonical_path()`, `split_parent_leaf()`, `has_nested_components()`, `prefix_matches()`, `strip_prefix()`).
- `user/libs/librt/interface/vfs_client.cppm`: Client wrappers `FsClient`, `SharedBuffer`, `RingSession`, `File` (client-local cursor, `read_at`/`write_at`, `read_vmo`/`write_vmo`, `open_at`), `VfsClient`, and `Namespace`.
- `user/libs/libvfs-server/`: Reusable `erebus::vfs_server` static library (`FsBackend` interface in `interface/backend.cppm` and `FsServer` in `interface/server.cppm`, implemented across `src/server.cpp`, `src/ops.cpp`, and `src/ring.cpp`).
- `user/vfs/`: `vfs.elf` (`vfs_objects` + `main.cpp`), implementing `mem_tree`, `TmpFs`, `DevTmpFs`, `VfsService`, and multi-threaded bootstrap (`vfs-tmpfs`, `vfs-devtmpfs`, and two `vfs` manager workers).

## Protocols and I/O modes

### Control plane (`erebus.vfs.mgr.v1`, service `"vfs"`)

| Opcode | Request / Caps | Reply / Caps | Notes |
|---|---|---|---|
| `Mount` | `MountReq` + FS endpoint (`ClientCall\|Grant\|Mint`) | `MountReply` (`mount_id`) | Dual-badge mint-probes FS endpoint; rejects pre-badged caps |
| `Unmount` | `UnmountReq` | empty | Owner badge or supervisor (`0`) only |
| `ResolveMount` | `PathAtReq` | `ResolveMountReply` + badged FS cap | Packs `MountFlags` into high badge bits (`62..63`) |
| `ReleaseOwner` | `OwnerPayload` | empty | Supervisor (`badge == 0`) only; registered via `TrackOwner` |
| `PublishDevice` | `PublishDeviceReq` + device ep | `PublishDeviceReply` (`dev_id`) | Probes copyability; creates intermediate `/dev` dirs atomically |
| `UnpublishDevice` | `UnpublishDeviceReq` | empty | Owner badge or supervisor (`0`) only |

### Data plane (`erebus.vfs.fs.v1`)

- **Namespace & metadata**: `Open`, `Close`, `StatHandle`, `StatPath`, `ReadDir` (up to `MAX_READDIR_BATCH = 6` `DirEntry` items per RPC), `Mkdir`, `Unlink`, `Rename`, `Sync`, `Truncate`, `FsInfo`, `ReleaseOwner`, `SetAttr`, `Link`, `Symlink`, `Readlink`, `Fallocate`, `Reflink`, `SetXattr` (honoring `XattrFlags::Create`/`Replace`), `GetXattr`, `RemoveXattr`, `ListXattr`, `SetAcl`, `GetAcl`, `RemoveAcl`.
- **Snapshots & transactions**: `SnapshotCreate`, `SnapshotDelete`, `SnapshotStat`, `SnapshotList`, `SnapshotStatPath`, `SnapshotRead`, `SnapshotOpen` (returns a read-only handle pinned to `snap_id`; mutations are rejected with `AccessDenied`), `TxBegin`, `TxStageWrite`, `TxStageRename`, `TxStageUnlink`, `TxCommit`, `TxAbort`.
- **Mode 1 (inline RPC)**: `ReadInline` / `WriteInline` transfer up to `MAX_INLINE_IO = 448` bytes inside `IpcBuffer` payload words for small reads/writes and character streams.
- **Mode 2 (registered VMO RPC)**: `RegisterBuffer` / `UnregisterBuffer` map a client `SharedVmObject` (page-aligned) into the server; `ReadVmo` / `WriteVmo` transfer directly into/out of the registered VMO slice without payload copying.
- **Mode 3 (async `IoRing`)**: `OpenRing` / `CloseRing` establish a shared `RingLayout` (`RING_CAPACITY = 64` `FsSqe`/`FsCqe` slots) paired with `client_bell` and badged `server_bell` notifications. `FsServer::drain_ring()` caches the MRU handle/buffer per ring slot, accepts an optional `should_yield` predicate for preemptible draining, and yields via a self-doorbell after `MAX_DRAIN_BATCH` (64) SQEs to prevent starvation.
- **Zero-copy mapping (`GetBackingVmo`)**: Regular files on backends supporting `FsCaps::BackingVmo` return a derived `SharedVmObject` slice covering `align_up(file_size, PAGE_SIZE)` bytes with attenuated `CapRights` (`Read`, `Write`, `Execute`).

## Mount, path, handle, and vnode lifecycle

1. **Path canonicalization**: Every path entering `VfsService` or `Namespace` is normalized by `canonicalize_path()` (collapsing `//`, dropping `.`, clamping `..` at `/`, rejecting NULs, empty paths, relative paths, components `> MAX_NAME` (62), and paths `> MAX_PATH` (240)). `FsServer` enforces `is_canonical_path()` and `checked_path()` length bounds on every path-taking RPC.
2. **Handles & open refs**: `FsServer` tracks handles, registered buffers, and rings (indexed by both `ring_id` and `(owner_badge, ring_id)`) in intrusive `ulib::AvlTree` indices with no fixed per-owner or global caps. All internal allocations use `new (std::nothrow)` and propagate `OutOfMemory` without leaking caps or backend refs.
3. **File & node reclamation**: `TmpFs` and `DevTmpFs` share `mem_tree` order-statistic directory trees (`O(log N)` indexed `readdir` seek, iterative `parent`-walk ancestor checks). Files and unlinked nodes stay alive until `nlink == 0 && open_refs == 0`. `TmpFs` backs regular files with lazily grown `SharedVmObject` mappings (bounded by configurable `m_max_total_pages`), zeroes truncated tails, compacts severely over-allocated VMOs on shrink, and performs zero-allocation atomic `rename()`.

## Capability and security model

- **Kernel-enforced mount restrictions**: `VfsService::ResolveMount` packs `MountFlags::ReadOnly` (bit 62) and `MountFlags::NoExec` (bit 63) into the kernel-protected endpoint badge alongside the 60-bit owner ID. `FsServer` strips `Write | ModifyDir | Admin` on `ReadOnly` badges and `Execute` on `NoExec` badges on every open, directory capability resolution, `Sync(0)`, and `Reparse`.
- **Monotonic handle attenuation**: `dir_handle`-relative `Open`, `StatPath`, `Mkdir`, `Unlink`, and `Rename` require `dir_handle`'s `Rights` to be a superset of the requested rights (plus `Rights::Traverse` for non-root or nested paths, and `Rights::ModifyDir` for mutations). `File::open_at()` duplicates owned endpoints so child handles outlive closed parent directories.
- **Strict enum & flag validation**: `FsServer` validates `OpenDisposition`, `ShareMode`, and `IoFlags` before dispatching to backends.
- **NT `ShareMode` accounting**: `FsServer` tracks active readers, writers, and `deny_read` / `deny_write` / `deny_delete` counts per `node_id`. `ShareMode::Delete` denial blocks both `Unlink` and `Rename` (for both source and overwritten destination).
- **Owner teardown (`ReleaseOwner`)**: `vfs.elf` registers with `ServiceFlags::PerClientBadge | ServiceFlags::TrackOwner`. On process exit, `VfsService` unplugs `/dev` nodes owned by that badge, unmounts dead external FS mounts owned by that badge without issuing RPCs to the dead server, and fans out `FsOp::ReleaseOwner` across duplicated endpoints of surviving mounts outside `m_lock`.

## Things that bite

- **Badge width**: Owner badges passed through `ResolveMount` occupy the lower 60 bits (`BADGE_OWNER_MASK`); bits 62-63 are reserved for `MountFlags`. Supervisor `ReleaseOwner` still requires raw `req.badge() == 0`.
- **VMO shrinking**: Kernel `SharedVmObject::resize()` only grows (`pages <= current` returns `Error::InvalidArgument`). `TmpFs` compacts oversized shrunk files by allocating a smaller VMO rather than resizing down in place.
- **`FsServer` threading**: `FsServer` itself is single-threaded per `FsServer` instance (intended for one `rt::rpc::Server` loop handling both `handle_rpc` and `handle_doorbell`), whereas `DevTmpFs` and `VfsService` use internal `rt::Mutex` locks because control-plane and data-plane threads share them.
- **Teardown order**: When stopping an `FsServer` or `VfsService` test harness, revoke/remove the service endpoints before destroying `VfsService` or backend objects so worker threads unblock from `reply_recv` cleanly.

## Where to find it

| File | What's in it |
|---|---|
| `user/libs/librt/interface/vfs_types.cppm` | Opcodes, flags, badge helpers, `IoRing` SQE/CQE, and `rpc::Payload` structs |
| `user/libs/librt/interface/vfs_path.cppm` | `constexpr` path canonicalization, validation, and prefix helpers |
| `user/libs/librt/interface/vfs_client.cppm` | `FsClient`, `SharedBuffer`, `RingSession`, `File`, `VfsClient`, `Namespace` |
| `user/libs/libvfs-server/interface/` | `FsBackend` interface (`backend.cppm`) and `FsServer` (`server.cppm`) |
| `user/libs/libvfs-server/src/` | `FsServer` core (`server.cpp`), RPC ops (`ops.cpp`), and `IoRing` (`ring.cpp`) |
| `user/vfs/interface/vfs.cppm` | `mem_tree`, `TmpFs`, `DevTmpFs`, `VfsService` declarations |
| `user/vfs/src/` | `tmpfs.cpp`, `devtmpfs.cpp`, `service.cpp`, `main.cpp` |
| `tests/user/vfs.cpp` | Unit & integration tests for path, `TmpFs`, `DevTmpFs`, `FsServer`, `VfsService`, and `Namespace` |
