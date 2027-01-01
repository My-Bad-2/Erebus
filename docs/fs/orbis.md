# Orbis Filesystem Specification (v1)

64-bit, general-purpose copy-on-write (CoW) filesystem with a causal write-ahead log (WAL).

## 1. Architectural Invariants

No filesystem minimizes all three axes of the RUM conjecture (Read, Update, Memory/Space overhead) simultaneously. Orbis shifts irreducible costs onto NVMe multi-queue parallelism, multi-core CPUs, and shrinker-bounded RAM via six invariants:

1. **Dual-Mode Core (`liborbis`)**: Strictly freestanding C++26 (`-fno-exceptions`, `-fno-rtti`) parameterized over three static concepts (`BlockTransport`, `PageCacheBackend`, `PlatformRuntime`). Compiles identically as a Ring 3 microkernel service (`IoRing` + `SharedVmObject` external pager) or a hybrid-kernel module (direct VMM cache + kernel NVMe queues) with zero vtables or `#ifdef` forks.
2. **Causal WAL + CoW Epochs**: Per-CPU Write-Ahead Intent Logs stamped with a global monotonic `global_lsn` provide 1-write `fsync()` durability; coalesced CoW B-tree epochs provide atomic commits, zero torn trees, and O(1) snapshots.
3. **End-to-End Decoupled Integrity & AEAD**: Parent-stored checksums (xxHash3-128 / BLAKE3) or AEAD authentication tags (AES-256-GCM-SIV / XChaCha20-Poly1305) with bound Associated Data (AAD) detect bit rot, torn writes, misdirected writes, phantom writes, and block-swap attacks.
4. **Hardware-Aligned Multi-Temperature Allocation**: Hot/Warm/Cold Allocation Groups map onto NVMe 2.0+ Flexible Data Placement (FDP) Reclaim Unit Handles (RUHs), NVMe ZNS hardware zones, and multi-device tiers, backed by per-segment Reverse Maps (RMAP) for O(live extents) GC, shrink, and drive evacuation.
5. **Policy-Polymorphic Storage & Cross-OS Metadata**: Inheritable per-subvolume and per-directory workload profiles (`DEFAULT_BALANCED`, `LOW_LATENCY_OLTP`, `SEQUENTIAL_BULK`, `ARCHIVE_IMMUTABLE`) coexist with a cross-OS metadata superset (4 timestamps including `btime`, NFSv4/NTFS ACLs, arbitrary xattrs/ADS, per-subvolume Unicode case policy).
6. **Zero-Migration Evolution & Bounded RAM**: Tri-state feature flags (`compat`, `ro_compat`, `incompat`) plus per-record `record_version` tags avoid offline format migrations. A two-tier memory contract separates a pinned floor (~13-65 MiB) from an S3-FIFO shrinker-governed cache.

## 2. Physical Hardware & Failure Model

Orbis assumes adversarial storage hardware behavior on every I/O:

- **Arbitrary Command Reordering**: NVMe controllers freely reorder in-flight commands between `Flush` / `FUA` barriers.
- **Volatile Write Caches**: Acknowledged writes without `FUA` / `Flush` may vanish on power loss.
- **Torn Multi-Sector Writes**: Only a single physical sector (4 KiB native, or guaranteed NVMe AWUPF) is atomic; multi-sector writes may tear arbitrarily.
- **Silent Corruption Taxonomy**:
  - _Bit rot_: Media decay flips bits in place.
  - _Misdirected write_: Valid data and valid internal checksum written to the wrong LBA.
  - _Phantom (lost) write_: Acknowledged write never reaches non-volatile media, leaving stale data with a stale valid internal checksum.
  - **Invariant**: Checksums and expected `generation` counters are always stored in the parent pointer, never solely inside the block itself, catching all three failure modes.
- **NAND Flash & Write Amplification (WAF)**: NAND programs at page granularity (4-16 KiB) but erases at multi-MiB erase-block granularity. Separating Hot/Warm/Cold streams prevents hot random writes from forcing the SSD FTL to repeatedly copy cold data during GC.

## 3. On-Disk Binary Format & Zero-Migration Upgradability

All on-disk integers are strictly little-endian, explicitly padded, 4 KiB-sector aligned, and verified with compile-time `static_assert` checks.

### 3.1 Volume Layout Map

| Region / Offset                      | Size                                 | Purpose                                                               |
| ------------------------------------ | ------------------------------------ | --------------------------------------------------------------------- |
| `0x0000` - `0xFFFF`                  | 64 KiB                               | Reserved boot / GPT / platform firmware padding (untouched)           |
| `0x10000` (64 KiB, LBA 16)           | 4 KiB                                | Superblock Slot 0 (Primary)                                           |
| LBA 17 .. `17 + wal_ring_blocks - 1` | `wal_ring_blocks` x 4 KiB            | Causal WAL ring buffer                                                |
| Volume Midpoint (4 KiB aligned)      | 4 KiB                                | Superblock Slot 1 (Secondary)                                         |
| Volume End minus 64 KiB              | 4 KiB                                | Superblock Slot 2 (Tertiary)                                          |
| Remaining aligned capacity           | 4 KiB blocks (grouped into segments) | Metadata CoW B-tree nodes, inline/data extents, and allocation groups |

### 3.2 Superblock Structure (4096 bytes)

```cpp
struct TreePtr {            // 56 bytes
  uint16_t device_id;       // Target device index in DeviceTable
  uint8_t  level;           // Tree height (0 = leaf)
  uint8_t  flags;           // Redundancy flags (bit 0 = DUP_META, bit 1 = CROSS_DEV_DUP)
  uint32_t byte_len;        // Node size in bytes (4096 in v1)
  uint64_t lba;             // Starting 4 KiB LBA
  uint64_t generation;      // Expected creation epoch
  uint8_t  checksum[16];    // Truncated 128-bit BLAKE3 over full node block
  uint16_t mirror_device_id;// Secondary fault-domain device ID when CROSS_DEV_DUP is set
  uint16_t mirror_reserved0;
  uint32_t mirror_reserved1;
  uint64_t mirror_lba;      // Mirror 4 KiB LBA on mirror_device_id
};

struct SuperBlock {         // 4096 bytes (v1)
  uint64_t magic;                 // "ORBISFS\0" (LE)
  uint32_t version;               // 1 (evolved via tri-state flags + record_version)
  uint32_t sector_size;           // 4096
  uint32_t segment_size_mib;      // 4..64 (default 16)
  uint32_t node_size_bytes;       // 4096
  uint8_t  uuid[16];              // Volume UUID (also seeds SipHash + AAD)
  uint64_t hash_seed[2];          // Secret per-volume SipHash-2-4 directory seed
  uint64_t generation;            // Strictly monotonic CoW epoch counter
  uint64_t last_global_lsn;       // Highest checkpointed WAL global_lsn
  uint64_t compat_flags;          // Older driver may mount R/W safely
  uint64_t ro_compat_flags;       // Older driver may mount R/O only
  uint64_t incompat_flags;        // Older driver MUST refuse mount
  uint64_t total_sectors;         // Total 4 KiB blocks in volume
  uint64_t segment_sectors;       // Segment length in 4 KiB blocks
  uint64_t total_segments;        // Total segments across all devices
  uint64_t reserved_meta_segs;    // Hidden ENOSPC reserve (3-5% of pool)
  uint64_t next_object_id;        // Next unallocated inode ID (>= 256)
  uint64_t next_alloc_lba;        // Bump allocator cursor (4 KiB LBA)
  uint64_t free_block_count;      // Free blocks recorded at last checkpoint
  uint64_t next_extent_gen;       // Monotonic extent generation for shadow slicing
  TreePtr  main_root;             // Unified metadata KV B-tree root
  TreePtr  alloc_root;            // Persisted free-extent B-tree root
  TreePtr  snap_root;             // Snapshot DAG root pointer
  TreePtr  device_table_ptr;      // Multi-device, FDP/ZNS, and Cloud Tier table
  uint64_t wal_head_lsn;          // Oldest uncheckpointed WAL global_lsn
  uint64_t wal_ring_start_lba;    // WAL ring starting 4 KiB LBA (LBA 17)
  uint32_t wal_ring_blocks;       // Number of 4 KiB blocks in WAL ring
  uint16_t default_csum_algo;     // 1=CRC32C, 2=xxHash3-128, 3=BLAKE3
  uint16_t default_enc_algo;      // 0=None, 1=AES-256-GCM-SIV, 2=XChaCha20-Poly1305
  char     label[64];             // UTF-8 volume label (NUL-padded)
  TreePtr  rmap_root;             // Persisted reverse-map B-tree root
  uint8_t  reserved[3440];        // Zeroed for future compat extensions
  uint8_t  sb_checksum[32];       // BLAKE3-256 over bytes [0..4063]
};
```

### 3.3 Unified Typed Key/Value Schema

All metadata resides in a single lexicographically sorted B-tree (`object_id`, `record_type`, `offset_or_hash`, `disambiguator`, `snapshot_id`; `key_flags` is excluded from ordering so lookups match regardless of metadata flags).

Reserved system object IDs (`0..255`):

- `ROOT_INODE_ID = 1`: Root directory inode.
- `ALLOC_FREE_OBJECT_ID = 2`: `FreeExtent` records stored in `alloc_root`.
- `ORPHAN_OBJECT_ID = 3`: `OrphanVal` records tracking unlinked-while-open inodes.
- `SNAP_OBJECT_ID = 4`: `SnapshotVal` records stored in `snap_root`.
- `REFCOUNT_OBJECT_ID = 5`: `RefcountVal` records tracking shared data extents (`refcount > 1`).
- `FIRST_USER_INODE_ID = 256`: First user-allocated inode ID.

```cpp
struct Key {                // 24 bytes (zero implicit padding)
  uint64_t object_id;       // Subvolume/Inode ID (0..255 reserved for system)
  uint64_t offset_or_hash;  // Logical byte offset (Extent) | 64-bit SipHash-2-4 (DirEnt/Xattr)
                            // | orphaned inode ID (Orphan) | chunk index (FreeExtent)
                            // | physical LBA (Refcount) | snapshot ID (Snapshot)
  uint32_t snapshot_id;     // 0 = live head; >0 = immutable snapshot ID
  uint16_t disambiguator;   // Hash-collision disambiguator (DirEnt/Xattr) / extent shadow slot
  uint8_t  record_type;     // 1=Inode, 2=DirEnt, 3=Extent, 4=InlineData,
                            // 5=Xattr/ADS, 6=ACL, 7=Orphan, 8=Quota,
                            // 9=Policy, 10=Refcount, 11=DirSeq, 12=DedupHint,
                            // 13=FreeExtent
  uint8_t  key_flags;       // Bit 0: CaseFolded, Bit 1: Whiteout, Bit 2: OpaqueDir
};

struct ValHeader {          // 8 bytes preceding payload[]
  uint8_t  record_version;  // Per-record schema version (lazy online upgrades)
  uint8_t  val_flags;       // Bit 0: Tombstone, Bit 1: Compressed, Bit 2: Encrypted,
                            // Bit 3: Unwritten (fallocate), Bit 4: Offline (Cloud Tier)
  uint16_t reserved;
  uint32_t payload_len;     // Byte length of payload[]
};

struct OrphanVal {          // 8 bytes (keyed by ORPHAN_OBJECT_ID, ino, RecordType::Orphan)
  uint64_t inode_id;        // Unlinked inode retained while open handles exist
};

struct FreeExtent {         // 16 bytes (packed in alloc_root under ALLOC_FREE_OBJECT_ID)
  uint64_t lba;             // Starting 4 KiB LBA
  uint64_t count;           // Contiguous free 4 KiB block count
};

struct XattrValHeader {     // 16 bytes (followed by name[name_len] + value[value_len])
  uint16_t name_len;        // 1..255 bytes
  uint16_t value_len;       // 0..1536 bytes
  uint32_t flags;
  uint64_t reserved;
};

struct AclEntry {           // 16 bytes (up to MAX_ACL_ENTRIES = 64 per inode)
  uint8_t  tag;             // 1=Owner, 2=Group, 3=Everyone, 4=User, 5=GroupId
  uint8_t  type;            // 0=Allow, 1=Deny
  uint16_t flags;
  uint32_t perms;           // AclPerm bitmask (Read..WriteAcl)
  uint32_t principal_id;
  uint32_t reserved;
};

struct AclValHeader {       // 8 bytes (followed by AclEntry[entry_count])
  uint16_t entry_count;
  uint16_t version;         // 1
  uint32_t reserved;
};

struct RefcountVal {        // 16 bytes (keyed by REFCOUNT_OBJECT_ID, physical_lba, Refcount)
  uint64_t physical_lba;    // Starting 4 KiB LBA of shared extent
  uint32_t block_count;     // Contiguous 4 KiB block count
  uint32_t refcount;        // Explicit count stored only when > 1 (implicit 1 otherwise)
};

struct SnapshotVal {        // 144 bytes (stored in snap_root under SNAP_OBJECT_ID)
  uint32_t snap_id;         // Non-zero unique snapshot ID
  uint32_t parent_snap_id;  // 0 or existing parent snapshot ID
  uint64_t created_gen;     // Superblock generation sealing this snapshot
  uint64_t created_extent_gen; // next_extent_gen at capture; extents < this are snapshot-pinned
  uint64_t created_ns;      // Capture timestamp
  uint32_t flags;
  uint32_t name_len;        // 1..64 bytes
  TreePtr  main_root;       // Captured immutable main_root B-tree pointer
  char     name[64];        // UTF-8 name (no '/' or '\0')
};
```

**Collision-Safe Directories & Deterministic `readdir()`**:

- Directory entries hash filenames with keyed SipHash-2-4 (`fs_uuid` + `hash_seed`) to defeat hash-flooding DoS.
- Collisions are separated by `disambiguator`.
- A secondary `DirSeq` key (monotonic `dirent_seq`) lets `readdir()` resume deterministically across concurrent directory mutations without skipping or duplicating untouched entries.

### 3.4 Flat 4 KiB CoW B-Tree Nodes

Each B-tree node occupies a single 4 KiB block with a slotted layout: slots grow upward from `sizeof(NodeHeader)` (`free_offset`) and leaf payloads grow downward from `BLOCK_SIZE` (`data_offset`).

```cpp
struct NodeHeader {         // 64 bytes
  uint32_t magic;           // "ORBN" (LE)
  uint16_t level;           // 0 = leaf, >0 = internal
  uint16_t item_count;      // Number of active slots
  uint64_t generation;      // CoW creation epoch
  uint64_t self_lba;        // Expected physical 4 KiB LBA (anti-misdirect check)
  uint16_t free_offset;     // End of slot array (sizeof(NodeHeader) + item_count * slot_size)
  uint16_t data_offset;     // Start of packed leaf payload bytes (4096 for internal nodes)
  uint32_t flags;
  uint8_t  reserved[32];
};

struct LeafSlot {           // 32 bytes
  Key      key;             // 24 bytes
  uint16_t val_offset;      // Offset into node block (>= data_offset)
  uint16_t val_len;         // Byte length of value payload
  uint32_t reserved;
};

struct InternalSlot {       // 80 bytes
  Key     min_key;          // 24 bytes
  TreePtr child;            // 56 bytes
};
```

- **Integrity & Validation**: Every node read verifies the parent `TreePtr.checksum` (128-bit BLAKE3) before parsing `NodeHeader`, then validates `magic`, `self_lba`, `generation`, `level`, `free_offset`/`data_offset` bounds, slot payload bounds, and strictly ascending key order.
- **Splits & Collapse**: Every mutation writes a new 4 KiB CoW node (never mutating live nodes in place). Leaf splits emit up to 3 nodes so a max-size value fits cleanly between halves. Deleting the last entries collapses single-child internal roots to keep tree height minimal.
- **Bulk-Loaded `alloc_root`**: Free-space checkpoints pack sorted `FreeExtent` records directly into flat leaf and internal nodes bottom-up, avoiding intermediate CoW churn.
- **Deferred Block Reclamation**: Replaced epoch-`G` nodes and data extents stay quarantined until Superblock `G + 1` is durably written with `FUA`.
- **Orphan & Metadata Reclamation**: Unlinking or overwriting an open file or directory removes its directory entry, sets `nlink = 0`, and inserts an `OrphanVal` record under `ORPHAN_OBJECT_ID`. On last close (or synchronously on mount recovery after WAL replay), Orbis reclaims the inode's inline data or extents, all `RecordType::Xattr` and `RecordType::Acl` records belonging to `object_id`, the inode record, and the orphan record. All erases are CoW and preserve active snapshot trees.
- **`fsck` Coverage**: Verifies `main_root`, `alloc_root`, `snap_root`, every `SnapshotVal` record (and its captured `sv.main_root`), the root directory inode, and all `OrphanVal` records with `bypass_cache = true`.

### 3.5 Extent Pointer & Shadow Extent Slicing (48 bytes)

```cpp
struct ExtentPtr {          // 48 bytes
  uint16_t device_id;         // Target device (or Cloud Tier ID)
  uint8_t  tier_and_profile;  // High nibble: Device Tier; Low nibble: Redundancy
  uint8_t  codec_and_crypto;  // High nibble: Compression (64 KiB chunks); Low nibble: AEAD
  uint32_t physical_len;      // On-disk byte length (sector-aligned)
  uint64_t physical_lba;      // Physical starting 4 KiB LBA (or Cloud Blob ID)
  uint64_t logical_len;       // Uncompressed logical extent length
  uint64_t generation;        // Creation epoch (resolves shadows + AEAD nonce salt)
  uint8_t  checksum[16];      // 128-bit xxHash3 / truncated BLAKE3 / AEAD auth tag
};
```

- **Shadow Extent Slicing**: Overwriting 4 KiB inside a 1 MiB compressed/encrypted extent writes a new 4 KiB extent with a higher `generation` that logically shadows that slice, avoiding a rewrite of the untouched 1020 KiB. Reads resolve overlapping extents by highest `generation`. Background compaction merges an extent once more than 25% of its logical range is shadowed.

## 4. Causal WAL, Atomic Multi-File Transactions & Crash Recovery

### 4.1 Global Causal LSN & WAL Frame Format

Per-CPU WAL shards eliminate lock contention, but independent per-shard sequence numbers risk dangling cross-core dependencies (for example, Core 0 creates a file, then Core 1 renames and calls `fsync()`).

- Every WAL delta acquires a globally unique 64-bit `global_lsn` via `atomic::fetch_add(1)`.
- Each in-memory inode/directory tracks `(last_dirty_shard, last_dirty_lsn)`.
- When `fsync()` executes on a shard with a causal dependency on an unflushed foreign shard, Orbis either flushes that foreign shard first or piggybacks the dependency delta into its own frame (idempotent by `global_lsn`).

```cpp
struct WalFrameHeader {       // 64 bytes
  uint8_t  magic[4];            // "ORWL"
  uint32_t payload_bytes;       // Packed KV delta bytes
  uint64_t global_lsn;          // Global monotonic causal sequence number
  uint64_t epoch_gen;           // Base Superblock generation
  uint32_t shard_id;            // CPU / AG WAL shard ID
  uint32_t tx_flags_and_count;  // High 8 bits: TX_COMMIT/ABORT; Low 24 bits: record_count
  uint8_t  prev_frame_hash[16]; // Hash chain link to previous frame in shard
  uint8_t  frame_checksum[16];  // Checksum over header + payload
};
```

### 4.2 Atomic Multi-File Transactions (`TX_BEGIN` / `TX_COMMIT`)

Applications (package managers, databases, config writers) can group multiple file writes, renames, and unlinks inside a session-scoped transaction (`tx_begin` / `tx_stage_*` / `tx_commit`). Active session transactions are stored in an unbounded `ulib::BPlusTree` with dynamically growing stage buffers backed by `PageCacheBackend` (no fixed transaction-count or 16 KiB staging cap). On `tx_commit`, staged operations apply atomically inside an outer `TxGuard` (rolling back all prior ops on any error) and flush via `fsync()`. If the client crashes or disconnects before `tx_commit`, `FsBackend::release_owner()` invokes `tx_rollback_owner()` to discard uncommitted session transactions with zero disk impact.

### 4.3 Strict Write-Ordering & Mount Recovery

1. **`fsync()` Fast Path**:
   - Flush target inode data extents.
   - Issue `Flush` barrier (or write data with `FUA`).
   - Ensure all causal dependency LSNs are durable.
   - Append checksummed WAL frame with `FUA`.
2. **CoW Epoch Checkpoint**:
   - Freeze dirty deltas for `G + 1`.
   - Write CoW B-tree nodes bottom-up and flush remaining data extents.
   - Issue global device `Flush`.
   - Write Superblock Ring slot `(G + 1) % 3` with `FUA`.
   - Release freed epoch `G` segments for reuse / `TRIM`.
- **Deterministic Mount Recovery**:
   - Select the highest valid Superblock generation `G` across primary/backup slots (including backup slots derived from primary slot 0 when mounting a shrunk volume whose `total_sectors` is smaller than the backing device).
   - Verify `incompat_flags` and `ro_compat_flags`.
   - Verify root pointers.
   - Scan all WAL shards from `wal_head_lsn`, stopping cleanly at any torn tail.
   - Merge and sort valid frames strictly by `global_lsn`.
   - Replay idempotently.
   - Run one clean epoch checkpoint.
   - Reclaim `Orphan` inodes asynchronously.

## 5. Allocator, Segment RMAP, NVMe FDP/ZNS & Tiering

### 5.1 Multi-Temperature Segments, FDP & ZNS

- **Hot / Warm / Cold Streams**: Each AG maintains append-only write-head segments per temperature.
- **Small-File Slab Coalescing**:
  - Files `<= 2 KiB` live inline in B-tree leaves.
  - Files `2-16 KiB` coalesce into directory-grouped 64 KiB read-ahead slabs so build trees and `git status` read dozens of small files per NVMe command.
- **NVMe 2.0+ FDP & ZNS Native**: Hot/Warm/Cold streams map directly onto NVMe FDP Reclaim Unit Handles (RUHs) on conventional SSDs (~1.05x WAF) and 1:1 onto hardware zones via `Zone Append` / `Zone Reset` on ZNS NVMe drives.
- **Hard ENOSPC Reserve**: 3-5% of segments (`reserved_meta_segs`) are permanently hidden from user-visible `statvfs` capacity and reserved exclusively for `unlink`, `truncate`, `rmdir`, and snapshot deletion, preventing full-disk CoW deadlocks.

### 5.2 Segment Reverse Map (RMAP) & Unified Evacuation Engine

Each segment stores a compact trailing Reverse Map listing `(extent_lba -> object_id, logical_offset, snapshot_id)`.

- Moving a segment for GC, online defrag, online volume shrink, tier migration, or failing-drive evacuation runs in O(live extents in that segment) and never scans the full volume even with thousands of snapshots.
- Background evacuation, scrub, and rebalance work execute under a strict token-bucket I/O QoS budget to keep foreground p99 latency flat.

### 5.3 Multi-Device Tiers, CoW-Atomic Redundancy & Cloud Tiering

- **Device Tiers**:
  - `TIER_NVME_FAST`: WAL, hot metadata, OLTP.
  - `TIER_ZNS_ZONE`: hardware-zoned NVMe storage.
  - `TIER_CAPACITY_HDD`: bulk cold capacity.
  - `TIER_OBJECT_S3` (async): immutable AEAD-encrypted, compressed, BLAKE3-verified cold segments uploaded to S3/GCS/MinIO; evicted extents retain `OFFLINE` stub flags.
- **Zero RAID-5/6 Write Hole**: `DUP_META`, `MIRROR_2`, `MIRROR_3`, and Reed-Solomon `EC_RS` operate per extent on fresh CoW segments before flipping parent pointers atomically.
- **Cross-Device `DUP_META`**: When `DUP_META` is enabled and an online secondary pool device exists, B-tree nodes allocate 1 block on device 0 and 1 mirror block on a distinct online secondary device (encoded with `TREE_PTR_FLAG_CROSS_DEV_DUP` in the 56-byte `TreePtr`), falling back to 2 contiguous blocks on device 0 only when no secondary device has free space. Committed superblocks are also replicated to LBA 0 of every online secondary device (secondary allocators reserve LBA 0). Registering or bringing a secondary device online schedules an upgrade of live trees (`main_root`, `snap_root`, and rebuilt auxiliary trees) on the next checkpoint. If device 0 fails completely, live reads heal from the cross-device mirrors and cold `mount()` recovers the superblock from secondary LBA 0 in degraded read-only mode with device 0 marked `Offline`, skipping WAL replay and orphan reclaim. `evacuate_device()` migrates both data extents and cross-device metadata mirrors (including active snapshots) off the draining device before `remove_device()` allows removal.

## 6. Encryption, Compression & Core Transformation Pipeline

Strict per-extent transformation ordering:

- **Write**: `Plaintext -> (Optional 64 KiB Chunk Compress) -> 4 KiB Sector Pad -> AEAD Encrypt (with AAD) -> Store Tag in Parent ExtentPtr -> Zero-Copy NVMe DMA`
- **Read**: `NVMe DMA -> Verify AEAD Tag / Parent Checksum FIRST -> Decrypt -> Decompress -> Deliver to SharedVmObject`

Verifying integrity before decompression eliminates untrusted-input parser exploits.

### 6.1 AEAD Encryption & Key Hierarchy

- **Ciphers**: `AES-256-GCM-SIV` (RFC 8452, 96-bit nonce, nonce-misuse resistant, runtime-dispatched VAES+VPCLMULQDQ / AES-NI+PCLMULQDQ with a constant-time 64-bit bitsliced scalar fallback) or `XChaCha20-Poly1305` (SIMD, 192-bit nonce).
- **Auth-Failure Zeroization**: `aes256_gcm_siv::open_in_place` decrypts and verifies in one pass, then wipes the output buffer to zero on mismatch so unauthenticated plaintext is never exposed. `EcRs` recovery re-reads raw ciphertext before parity reconstruction.
- **Anti-Swap AAD & Zero Double-Hashing**: The 128-bit AEAD tag serves directly as `ExtentPtr.checksum[16]`. AAD binds `(fs_uuid, subvol_id, object_id, logical_offset, generation)` to block cross-file and cross-offset ciphertext swaps.
- **3-Tier Keys & Crypto-Shred**: External Wrapping Key (KEK: TPM2 / Argon2id / keystore cap) -> Wrapped Subvolume Master Key (SMK, AEAD-wrapped using `default_enc_algo` with `VolumeCryptoHeader::version == 1`) -> Per-Inode Derived Key (`HKDF-BLAKE3(SMK, object_id || key_epoch)`). Deleting a subvolume wipes its SMK, crypto-shredding its data immediately.
- **Zero-Knowledge Maintenance**: Locked subvolumes still support online scrub, GC, ZNS migration, and raw encrypted `send`/`receive` without decryption keys in RAM.

### 6.2 Chunked Compression & Side-Channel Control

- **64 KiB Sub-Extent Chunks**: Large extents compress in independent 64 KiB chunks (LZ4 or Zstd) with a compact chunk-offset table so random 4 KiB reads decode only 64 KiB and worker threads compress in parallel.
- **Sub-2 us Incompressibility Gate**: Sample the first 4 KiB; if savings are under one full 4 KiB sector (`< 12.5%`), skip compression immediately.
- **CRIME / Length-Oracle Mitigation**: 4 KiB sector padding masks minor length leaks by default. High-security multi-tenant subvolumes can set `POLICY_STRICT_CONFIDENTIAL` to disable compression while keeping AEAD active.

### 6.3 Modern Primitives & Operations

- **O(1) Snapshots & Delayed Refcounts**:
  - `create_snapshot(name, parent_snap_id)` flushes dirty refcount deltas into `main_root` (`stage_wal = false`), records `SnapshotVal` with `created_gen = next_gen`, `created_extent_gen = m_sb.next_extent_gen`, and the captured `main_root` in `snap_root`, and seals the epoch atomically via `checkpoint_epoch_locked(next_gen)`. `snap_root` and `alloc_root` nodes are non-snapshot-shared (`snapshot_aware = false`) so CoW-replaced auxiliary nodes recycle after superblock FUA.
  - While snapshots are active, `main_root` B-tree nodes with `gen <= m_max_snap_gen` and data extents with `ext.generation < m_max_snap_extent_gen` are retained rather than freed into `m_deferred_frees`. This separation avoids confusing superblock epochs with per-extent generation counters.
  - `delete_snapshot(snap_id)` erases the snapshot record from `snap_root` (using `AllocClass::Reclaim` so deletion works under user ENOSPC), builds `live_blocks` from `m_sb.main_root` and all surviving snapshots using `CowBTree::walk_tree` with subtree pruning, walks the deleted snapshot's `main_root` to collect exclusive nodes and non-`Unwritten` extents, subtracts `live_blocks`, merges the remainder into `m_deferred_frees`, recomputes snapshot watermarks, and checkpoints atomically. All scan/walk errors propagate and roll back via `TxGuard`.
  - Read-only snapshot queries (`read_in_snapshot`, `stat_in_snapshot`, `lookup_in_snapshot`, `readdir_in_snapshot`, `readlink_in_snapshot`, `getxattr_in_snapshot`, `listxattr_in_snapshot`, `get_acl_in_snapshot`) use `ScopedRootGuard`, which temporarily swaps `m_sb.main_root` and forces `m_read_only = true`.
  - Delayed extent refcounts track modified keys in `m_dirty_refcounts` and flush only dirty `REFCOUNT_OBJECT_ID` keys into `main_root` once per CoW epoch (`stage_wal = false`). All extent-freeing paths (`erase_all_extents`, `erase_extents_in_range`, `write`, `truncate`) route through `free_extent_blocks()`.
- **Immutability Enforcement (`check_mutable`)**: Every mutating path verifies `check_mutable()` before opening a `TxGuard` or modifying state: `write`, `truncate`, `fallocate`, `compact_file`, `unlink` (parent and target), `rmdir` (parent and target), `rename` (old parent, new parent, source, and destination), `create_file`, `mkdir`, `symlink`, `link` (parent and target), `chmod`, `chown`, `utimens`, `setxattr`, `removexattr`, `set_acl`, `remove_acl`, and `reflink` (destination). `set_flags` remains allowed so `Immutable` can be set and cleared.
- **Native `fs-verity` Binary Attestation**: Sealing an immutable file records a BLAKE3 Merkle root hash in the inode for executable/container verification on every page fault.
- **Zero-Pinned-RAM Background Deduplication (Opt-In)**: Indexes BLAKE3 hashes into a pageable, shrinker-bounded `DedupHint` B-tree scanned only during idle compaction (0 MiB pinned RAM).
- **`fallocate` & `reflink`**: Preallocation sets `UNWRITTEN` (zero-I/O zero reads); hole punching trims extents and queues batched `TRIM`; `reflink` clones `ExtentPtr`s in O(1), falling back to async worker re-encryption when cloning across differently keyed AEAD subvolumes.

## 7. Runtime Architecture

### 7.1 Dual-Mode Concept Abstraction (`liborbis`)

`liborbis` is organized as a freestanding C++26 module (`erebus.orbis`) under `user/libs/liborbis/interface/`:

- `format.cppm`, `concepts.cppm`, `block_cache.cppm`, `bplus_tree.cppm`: on-disk structures, concept contracts, bounded LRU block cache, and 4 KiB CoW B-tree (including subtree-pruning `walk_tree()`).
- `extent_map.cppm`, `volume_types.cppm`, `volume_decl.cppm`, `volume.cppm`: coalescing `ExtentMap`, WAL/session-tx types, `Volume` class declaration (`TxGuard`, `ScopedRootGuard`), and module aggregator.
- `volume_wal.cppm`, `volume_extents.cppm`, `volume_meta.cppm`, `volume_snapshots.cppm`: lifecycle/WAL/checkpoint/fsck, extent and file I/O, namespace/xattr/ACL/reclamation, and snapshot/reflink/session-tx implementations.

`liborbis` depends solely on three static C++26 concepts:

1. `BlockTransport`: Async `submit()` / `poll()` over a shared-memory `IoRing` to a userspace `blk`/`nvme` server, or direct kernel NVMe/`blk-mq` queues.
2. `PageCacheBackend`: Userspace external-pager `SharedVmObject` with kernel `vmo_unmap_range()` PTE shootdown, or hybrid-kernel unified VMM page cache.
3. `PlatformRuntime`: Async memory-pressure notifications, off-reactor SIMD crypto/compression worker pools, and capability/badge verification.

### 7.2 Userspace Server (`user/orbis/`)

The Ring 3 Orbis service (`orbis.elf`, module `erebus.svc.orbis`) is split into acyclic C++26 module partitions:

- `transport` (`interface/transport.cppm`, `src/transport.cpp`, `src/runtime.cpp`):
  - `BlkTransport`: satisfies `BlockTransport`, `MultiDeviceTransport`, `FdpBlockTransport`, and `ZnsBlockTransport`. Device 0 uses a direct pointer fast path; secondary devices live in an intrusive `ulib::AvlTree` keyed by `device_id` (`1..65535`, no fixed device cap). Each device channel opens a primary `General` `QueueSession` and a dedicated `Pager` `QueueSession` (`BlkTransport::ScopedLane`) so fault reads run in parallel without contending with bulk GC, scrub, tier migration, or writeback traffic. `user/orbis/src/main.cpp` mounts device 0 first and uses `bind_secondary_pool_devices()` / `reconcile_secondary_pool_devices()` to match secondary partitions by persisted `DeviceDescriptor::dev_uuid` (marking missing devices `Offline` and assigning unused IDs only to new UUIDs), fed live by `blk_mgr` `WatchDevices` / `RemoveDriverDevices` hotplug notifications. FDP placement handles flow end-to-end via `rt::blk::DeviceFlags::SupportsFdp`, `rt::blk::IoFlags::PlacementHint`, `SqEntry::placement_handle`, and NVMe `DTYPE=2`/`DSPEC` (emitted only when the controller advertises both `CTRATT.FDP` and `OACS.Directives`). ZNS resets support both primary (`zone_reset`) and secondary devices (`zone_reset_device`). Pipelined DMA scales up to 16 in-flight slots, flushes partial waves on mid-wave errors, and rejects unmatched CQE tags immediately.
  - `PageCache`: 4 KiB page pool stored as an intrusive singly-linked free-page stack inside free pages (no fixed pool cap, bounded by `m_max_bytes`). `purge_pool_secure()` zeroes pooled pages before unmapping.
  - `Runtime`: spinlock-protected ChaCha CSPRNG seeded from time, TSC, PID/TID, and optional out-of-line `rdrand` gated by CPUID (safe on `x86-64-v2`).
- `backend` (`interface/backend.cppm`, `src/backend.cpp`, `src/backend_ext.cpp`):
  - `Backend`: implements `vfs_server::FsBackend` over `orbis::Volume`. Tracks backing VMOs in an AVL tree, enforces `FsVerity` verification before serving `GetBackingVmo`, derives tight `[0, slice_pages)` slices, and keeps mapped clients coherent via `sys::mem::unmap_object_range` (`MemUnmapObjectRange`): `write` and `fallocate` refresh affected pages and shoot down PTEs, `truncate` zeroes the partial new EOF page and frees tail pages with `VmoUnmapFlags::DiscardPages`, `reflink` and `tx_commit` refresh and shoot down live mappings, and `lock_volume_and_scrub_caches()` zeroes plaintext VMOs and discards their pages. Shootdown counts are exposed in `DispatcherStats::backing_vmo_shootdowns`. Follows symlinks on `open()` and `lookup_node()`, uses `lookup_link_node()` for `unlink`/`rename` ShareMode checks, enforces `XattrFlags::Create`/`Replace`, and uses stack buffers for ACLs up to `MAX_ACL_ENTRIES`. Tracks open snapshot references in an AVL tree and blocks `delete_snapshot()` while referenced.
  - `SnapshotBackend`: strictly read-only `FsBackend` pinned to a single `snap_id` for mounting snapshots on the VFS.
- `admin_protocol` (`interface/admin_protocol.cppm`): defines `orbis_admin` (`erebus.orbis.admin.v1`), `orbis_pager` (`erebus.orbis.pager.v1`), `AdminOp` (1..49, including `EvacuateDevice`, `RemoveDevice`, `MigrateTiers`, `GrowVolume`, and `RotateKek`), typed `rpc::Payload` messages, `MaintenanceConfig`, and `AdminClient`. `AdminClient::unlock_volume()` and `AdminClient::rotate_kek()` wipe KEK bytes from both local buffers and `IpcBuffer::overflow_words` after RPC completion.
- `dispatcher` (`interface/dispatcher.cppm`, `src/dispatcher.cpp`, `src/admin.cpp`):
  - `PriorityGate`: starvation-free two-priority gate where high-priority Pager/Fault requests preempt general and maintenance workers. Exposes a lock-free `has_high_waiters()` hint on its own cache line.
  - `OrbisDispatcher`: coordinates 2 general VFS workers (with preemptible `IoRing` doorbell draining), 1 isolated Pager/Fault lane (`orbis_pager`, using `BlkTransport::ScopedLane{IoLane::Pager}`, rejecting mutating ops, and checking `badge == 0` on `ReleaseOwner`), 1 admin worker (`orbis_admin`), and 1 maintenance loop (hotplug wakeup via `blk_mgr` notification, memory pressure polling with optional `sys::mem::info()` auto-pressure, idle epoch checkpoint, incremental GC, opt-in dedup, online scrub, and hot/cold tier migration). Background GC, dedup, scrub, and tier migration skip ticks when `has_high_waiters()` is true. Read-only snapshot mounts (`OpenSnapshotMount` / `CloseSnapshotMount`) are tracked in an AVL tree without holding `m_snap_mounts_lock` across `m_gate` or thread joins.
- Multi-device `liborbis` internals: `m_refcounts` and `m_rmap` are keyed by `(device_id, physical_lba)` (persisted via `Key::disambiguator` and `RmapDiskEntry::device_id`), enabling O(1) `reflink()`, opt-in deduplication, and segment GC across all pool devices. `Mirror2`, `Mirror3`, and `EcRs` place mirror/parity stripes on distinct online pool devices when available (encoded as `StripeReplica` records trailing `ExtentPtr`) for whole-device failure tolerance, with `evacuate_device()` / `remove_device()` for live pool draining and `grow_volume()` for online dev0 expansion. `rotate_kek()` bumps `VolumeCryptoHeader::kek_epoch` only and overwrites all 3 superblock slots so existing encrypted extents remain readable without re-encryption.

### 7.3 Split Control Plane vs. Zero-Copy Data Plane

- **Control Plane (Badge-Authenticated RPC, `<= 504 B`)**: Handles `OpenAt`, `Create`, `Rename`, `Unlink`, `Stat`, `Snapshot`, `Fsync`, `TxCommit`, and `SetupIoRing`. Unforgeable kernel-stamped badges scope each client to its directory/subvolume capability, eliminating `..` escapes.
- **Data Plane (Shared-Memory `IoRing` + `SharedVmObject`)**:
  - Batched compound ops (`openat + fstat + read + close`, `readdir_plus`, `TX_BEGIN..TX_COMMIT`) fire on a single doorbell.
  - Zero-copy block pass-through translates `(object_id, offset) -> (device_id, physical_lba)` and passes pinned `SharedVmObject` slice descriptors straight to `blk`/`nvme` for direct NVMe DMA with zero `memcpy` in the FS server.

### 7.4 Edge Cases

| Edge Case                               | Root Cause                                                                                               | Orbis v1 Solution                                                                                                                                                                        |
| --------------------------------------- | -------------------------------------------------------------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Re-entrant pager deadlock               | FS server faults on its own memory or touches an unpinned client `SharedVmObject` inside a pager handler | Pin FS code, stacks, and mandatory RAM floor (`mlock` / non-pageable VMO); validate and pre-pin all DMA `SharedVmObject` slots before dispatch                                           |
| `mmap` + `O_DIRECT` + `truncate()` race | Mapped client reads/writes freed pages after `truncate()` or concurrent `O_DIRECT`                       | **Versioned Pager Leases**: Flush dirty pages and invoke synchronous kernel `vmo_unmap_range()` PTE shootdown before freeing extents; delay segment reuse until the RCU/TLB epoch closes |
| Priority inversion & ring starvation    | Bulk client `IoRing` flood starves high-priority executable demand-paging faults                         | **Isolated Priority Lanes**: Dedicated high-priority Pager/Fault Lane with reserved worker threads and `blk` queue slots, plus priority inheritance on byte-range locks                  |
| Bootstrap chicken-and-egg               | Root FS binary lives on the Orbis volume it needs to mount                                               | Early boot via `initrd` (minimal `blk` + `orbis`) or the `< 800 LOC` bootloader read-only subset, followed by direct root-capability handoff                                             |
| Client crash mid-transaction / lock     | Client dies (`SIGKILL`) after `TX_BEGIN` or while holding byte-range locks                               | Bind transactions, handles, and leases to endpoint lifetime; kernel peer-closed notification triggers instant zero-disk rollback and lock release                                        |

### 7.5 Two-Tier Bounded Memory & S3-FIFO Cache

- **Hard Pinned Floor**: Segment Descriptor Table (24 B/seg) + Per-CPU WAL (1 MiB/core) + 8 MiB dirty epoch floor + 0.5 MiB Snapshot DAG:
  - ~12.9 MiB on a 0.25 TiB, 4-core VM
  - ~18.0 MiB on a 1 TiB, 8-core workstation
  - ~64.5 MiB on a 16 TiB, 32-core server
- **Shrinker-Governed S3-FIFO Cache**: Replaces scan-vulnerable LRU with S3-FIFO (Small / Main / Ghost queues) plus a Stride-Aware Async Prefetcher for sequential and AI-dataloader reads.
- **Async Memory Pressure Bell & Backpressure**: Kernel/supervisor signals `LOW` / `MEDIUM` / `CRITICAL`. `MEDIUM` evicts clean B-tree/cache pages; `CRITICAL` forces an immediate epoch flush and releases clean `SharedVmObject` pages to the kernel PMM. A token-bucket throttler slows buffered writes at 60%-85% dirty-epoch watermark.
- **Live Server Restartability (Pure Microkernel)**: If the Orbis server faults or hot-upgrades, the supervisor respawns it, reattaches to `blk`, replays the WAL in milliseconds, and signals session reset (`EAGAIN`) without rebooting the OS.

## 8. Cross-Filesystem, Cross-OS & Network Interoperability

### 8.1 Lossless Metadata Superset

- 4 timestamps (`atime`, `mtime`, `ctime`, `btime`).
- NFSv4/NTFS structured ACLs (losslessly degrading to POSIX `rwx`).
- Arbitrary-sized xattrs/ADS (macOS resource forks, Windows ADS, SELinux).
- Per-subvolume Unicode case-folding.
- DOS/BSD/Linux/Cloud flags (`HIDDEN`, `SYSTEM`, `ARCHIVE`, `IMMUTABLE`, `OFFLINE`).

### 8.2 Cross-OS Portability & Bootloader Support

- `liborbis` wraps into thin (~500 LOC) adapters: Native Microkernel/Hybrid Service, Linux FUSE3 (`io_uring` / passthrough), macOS FSKit, Windows WinFsp, and static recovery CLIs (`orbis-fsck`, `orbis-extract`).
- A dedicated GPT Partition Type GUID (`8B88EDE5-601E-5085-B29E-428CB6B5917F`, mixed-endian on disk) and `< 800 LOC` read-only subset support direct UEFI, Limine, and GRUB booting.

### 8.3 Microkernel VFS Coexistence, Network & Virtualization

- **Uniform VFS Protocol**: `orbis`, `fatfs`, `exfatfs`, `ext4fs`, `smbfs`, and `virtiofs` share the same Control RPC + `SharedVmObject` / `IoRing` protocol, supporting zero-copy cross-FS `copy_file_range` and Union/Overlay upper-layer mounting over foreign read-only filesystems via `KEY_FLAG_WHITEOUT` / `DIR_FLAG_OPAQUE`.
- **NFSv4.2 & SMB3.1.1**: Stable 128-bit export handles `(fs_uuid, subvol_id, object_id, inode_gen)`, exact `change_attr` (`generation`), O(1) reflink server-side copy (`COPY_OFFLOAD`), and pager-backed oplocks/delegations.
- **Virtualization & Containers**: `virtio-fs` + DAX backed by `SharedVmObject` (zero host/guest double caching) and O(1) ephemeral container overlays (`subvol_clone` + `fs-verity` BLAKE3 layer verification).

## 9. Verification & Correctness Invariants

Every release gate requires passing five automated verification pillars:

1. **Deterministic Crash-Monkey Matrix (M1/M3)**: Intercept all block writes/barriers, materialize 1,000+ reordered, dropped, and torn-sector crash images across multi-core workloads (testing cross-shard `global_lsn` causality and `TX_COMMIT` atomicity), and assert clean mount, zero `fsck` errors, and 100% survival of `fsync`-acknowledged state.
2. **Microkernel/Hybrid Fault & Security Isolation (M1/M4/M7)**: Verify zero-copy `SharedVmObject` pass-through, hostile `FsIoSqe` fuzzing, `vmo_unmap_range` coherency under `truncate()`/`O_DIRECT`, `CRITICAL` memory-pressure survival under hard quotas, pager-lane starvation resistance, and mid-workload `SIGKILL` live server restart.
3. **End-to-End Integrity & Bit-Rot Injection (M5/M6)**: Inject random sector bit-flips and block swaps; assert 100% detection before decompression, transparent self-healing on `DUP_META`/`MIRROR_2`/`EC_RS`, and strict AEAD nonce uniqueness across CoW/snapshots.
4. **24/7 Untrusted On-Disk Fuzzing (M7)**: libFuzzer/AFL++ under ASan/UBSan across superblock, WAL, B-tree node, RMAP, and decompressor parsers with zero panics or OOB accesses.
5. **Golden Cross-Version & Cross-OS Conformance (M7)**: Frozen format images in CI proving backward compatibility, `ro_compat` degradation, `incompat` rejection, `pjdfstest`/`xfstests`, and workload benchmarks.

## 10. Host `orbis` CLI Toolchain

The host-side `orbis` tool (`host/tools/orbis/`, built by default under `build/host/tools/orbis/orbis` with `mkfs.orbis` and `fsck.orbis` symlink aliases) links directly against unmodified `liborbis` over a POSIX `FileDisk` transport (`host/shims/host_file_disk.cppm`) and the freestanding zero-allocation CLI parser in `common/cli/`.

### 10.1 Subcommands

- **Volume**: `mkfs`, `info`, `fsck`, `scrub`, `grow`, `shrink`, `rotate-kek`
- **Tree**: `ls [-l] [-r]`, `stat`, `cat`, `readlink`, `extract`, `mkdir [-p]`, `rm [-r] [-f]`, `mv`, `ln [-s]`, `cp [--reflink]`, `import`
- **Snapshots**: `snap list | create | stat | delete | extract`
- **Pool & GC**: `dev list | add | evacuate | remove | state`, `gc`, `dedup`, `migrate-tiers`
- **Metadata & Security**: `policy get | set`, `quota get | set`, `verity seal | verify | measure`, `xattr ls | get | set | rm`, `acl get | set | rm`

Passing `--populate <host-dir>` to `orbis mkfs` imports a directory tree offline for pre-seeded `/data` images. Passing `--cipher <none|xchacha20-poly1305|aes-256-gcm-siv>` selects the volume encryption cipher (alias `aes-gcm-siv` for `aes-256-gcm-siv`, `xchacha20` for `xchacha20-poly1305`); `-e` / `--encrypt` alone keeps `xchacha20-poly1305` as the default. Passing a full GPT disk image works automatically by probing the `ORBIS_GPT_TYPE_GUID` partition, or explicitly with `--offset` and `--size`.

### 10.2 Keys, Output & Exit Codes

Keys are read only from `--key-file`, `--key-fd`, or an interactive no-echo prompt (32 raw bytes or 64 hex digits) and are wiped with `secure_zero` on exit or error. Keys are never accepted in `argv`.

Structured output is available on inspection and maintenance commands via `--json`.

| Exit Code | Meaning                                                          |
| --------- | ---------------------------------------------------------------- |
| `0`       | Success                                                          |
| `1`       | Usage, argument, or generic I/O error                            |
| `2`       | Corrupt metadata, checksum mismatch, or incompatible feature flag |
| `3`       | Volume locked or key authentication failed                       |
| `4`       | Out of space (`ENOSPC`) or quota exceeded                        |

### 10.3 Golden Format Images

`host/tools/orbis/golden/` stores frozen compressed v1 images verified by `test_cli.sh` (CTest `orbis_cli_tests`):

- `v1_compat_basic.img.gz`: clean v1 volume with files, nested dirs, relative symlink, xattr, ACL, and snapshot.
- `v1_ro_compat_unknown.img.gz`: unknown `ro_compat_flags` bit (`1 << 63`); must mount read-only and reject writes.
- `v1_incompat_unknown.img.gz`: unknown `incompat_flags` bit (`1 << 63`); must refuse mount with exit code `2`.
- `v1_pre_rmap_root.img.gz`: zeroed `rmap_root`; must fall back to in-memory RMAP rebuild (`rmap_loaded_from_disk: false`).
