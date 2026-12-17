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
- **Process isolation**: Each `Namespace` holds up to 16 local prefix bindings (`MAX_NAMESPACE_ENTRIES`), canonicalizes paths before IPC, enforces `max_rights` locally, and chases up to `MAX_REPARSE_HOPS` (8) mount crossings.

## Module layout

- `user/libs/librt/include/rt/vfs/types.hpp`: Protocol IDs (`MGR_PROTOCOL_ID`, `FS_PROTOCOL_ID`), constants, enums/validators (`NodeKind`, `Rights`, `OpenDisposition`, `ShareMode`, `MountFlags`, `IoFlags`, `FsCaps`, `OpenStatus`, `VfsOp`, `FsOp`, `RingOp`), badge-packing helpers, `FsSqe`/`FsCqe`/`RingLayout`, and `rpc::Payload` wire structs with `checked_*()` path accessors.
- `user/libs/librt/include/rt/vfs/path.hpp`: Shared `constexpr` canonical path parser (`canonicalize_path()`, `is_canonical_path()`, `split_parent_leaf()`, `has_nested_components()`, `prefix_matches()`, `strip_prefix()`).
- `user/libs/librt/include/rt/vfs/client.hpp`: Client wrappers `FsClient`, `SharedBuffer`, `RingSession`, `File` (client-local cursor, `read_at`/`write_at`, `read_vmo`/`write_vmo`, `open_at`), `VfsClient`, and `Namespace`.
- `user/libs/librt/include/rt/vfs.hpp`: Umbrella header including `types.hpp`, `path.hpp`, and `client.hpp`.
- `user/libs/libvfs-server/`: Reusable `erebus::vfs_server` static library (`FsBackend` interface and `FsServer` split across `server.cpp`, `ops.cpp`, and `ring.cpp`).
- `user/vfs/`: `vfs.elf` (`vfs_objects` + `main.cpp`), implementing `mem_tree.hpp`, `TmpFs`, `DevTmpFs`, `VfsService`, and multi-threaded bootstrap (`vfs-tmpfs`, `vfs-devtmpfs`, and two `vfs` manager workers).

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

- **Namespace & metadata**: `Open`, `Close`, `StatHandle`, `StatPath`, `ReadDir` (up to `MAX_READDIR_BATCH = 6` `DirEntry` items per RPC), `Mkdir`, `Unlink`, `Rename`, `Sync`, `Truncate`, `FsInfo`, `ReleaseOwner`.
- **Mode 1 (inline RPC)**: `ReadInline` / `WriteInline` transfer up to `MAX_INLINE_IO = 448` bytes inside `IpcBuffer` payload words for small reads/writes and character streams.
- **Mode 2 (registered VMO RPC)**: `RegisterBuffer` / `UnregisterBuffer` map a client `SharedVmObject` (`<= 64 MiB`, page-aligned) into the server; `ReadVmo` / `WriteVmo` transfer directly into/out of the registered VMO slice without payload copying.
- **Mode 3 (async `IoRing`)**: `OpenRing` / `CloseRing` establish a shared `RingLayout` (`RING_CAPACITY = 64` `FsSqe`/`FsCqe` slots) paired with `client_bell` and badged `server_bell` notifications. `FsServer::drain_ring()` caches the MRU handle/buffer per ring slot and yields via a self-doorbell after `MAX_DRAIN_BATCH` (64) SQEs to prevent starvation.
- **Zero-copy mapping (`GetBackingVmo`)**: Regular files on backends supporting `FsCaps::BackingVmo` return a derived `SharedVmObject` slice covering `align_up(file_size, PAGE_SIZE)` bytes with attenuated `CapRights` (`Read`, `Write`, `Execute`).

## Mount, path, handle, and vnode lifecycle

1. **Path canonicalization**: Every path entering `VfsService` or `Namespace` is normalized by `canonicalize_path()` (collapsing `//`, dropping `.`, clamping `..` at `/`, rejecting NULs, empty paths, relative paths, components `> MAX_NAME` (62), and paths `> MAX_PATH` (240)). `FsServer` enforces `is_canonical_path()` and `checked_path()` length bounds on every path-taking RPC.
2. **Handles & open refs**: `FsServer` tracks per-owner handles (`MAX_HANDLES_PER_OWNER = 64`, `MAX_HANDLES_TOTAL = 1024`), registered buffers (`MAX_BUFFERS_PER_OWNER = 32`, `MAX_BUFFERS_TOTAL = 256`), and rings (`MAX_RINGS_PER_OWNER = 8`, `MAX_RINGS = 32`) in intrusive `ulib::AvlTree` indices and pre-allocates handle/node tracking before mutating backend state on `Open`.
3. **File & node reclamation**: `TmpFs` and `DevTmpFs` share `mem_tree.hpp` order-statistic directory trees (`O(log N)` indexed `readdir` seek, iterative `parent`-walk ancestor checks). Files and unlinked nodes stay alive until `nlink == 0 && open_refs == 0`. `TmpFs` backs regular files with lazily grown `SharedVmObject` mappings (capped at `MAX_FILE_BYTES = 64 MiB` and configurable `m_max_total_pages`), zeroes truncated tails, compacts severely over-allocated VMOs on shrink, and performs zero-allocation atomic `rename()`.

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
| `user/libs/librt/include/rt/vfs.hpp` | Umbrella header for VFS client & wire types |
| `user/libs/librt/include/rt/vfs/types.hpp` | Opcodes, flags, badge helpers, `IoRing` SQE/CQE, and `rpc::Payload` structs |
| `user/libs/librt/include/rt/vfs/path.hpp` | `constexpr` path canonicalization, validation, and prefix helpers |
| `user/libs/librt/include/rt/vfs/client.hpp` | `FsClient`, `SharedBuffer`, `RingSession`, `File`, `VfsClient`, `Namespace` |
| `user/libs/libvfs-server/include/vfs_server/` | `FsBackend` interface (`backend.hpp`) and `FsServer` (`server.hpp`) |
| `user/libs/libvfs-server/src/` | `FsServer` core (`server.cpp`), RPC ops (`ops.cpp`), and `IoRing` (`ring.cpp`) |
| `user/vfs/include/vfs/` | `mem_tree.hpp`, `tmpfs.hpp`, `devtmpfs.hpp`, `service.hpp` |
| `user/vfs/src/` | `tmpfs.cpp`, `devtmpfs.cpp`, `service.cpp`, `main.cpp` |
| `tests/user/vfs.cpp` | Unit & integration tests for path, `TmpFs`, `DevTmpFs`, `FsServer`, `VfsService`, and `Namespace` |
