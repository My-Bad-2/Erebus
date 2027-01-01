module;

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>

#if defined(__linux__)
#include <linux/fs.h>
#endif

export module erebus.host.file_disk;

import std;
export import erebus.orbis;

export namespace host {
constexpr std::uint32_t FILE_DEFAULT_SECTOR_SIZE = 512;

struct FileDeviceSpec {
  std::string_view path{};
  bool read_only{false};
  std::uint64_t offset_bytes{0};
  std::uint64_t size_bytes{0};  // 0 = auto-detect from file/block device size - offset
};

struct FileDiskError {
  orbis::FsError fs_err{orbis::FsError::IoError};
  int sys_errno{0};
  std::string detail{};
};

// POSIX file/block-device backed multi-device BlockTransport for host CLI tools.
class FileDisk {
 public:
  struct Device {
    int fd{-1};
    std::string path{};
    std::uint64_t base_offset{0};
    std::uint64_t total_bytes{0};
    std::uint64_t total_secs{0};
    std::uint32_t sec_sz{FILE_DEFAULT_SECTOR_SIZE};
    bool read_only{false};
    bool is_block_dev{false};
    bool online{false};

    Device() noexcept = default;
    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;

    Device(Device&& other) noexcept
        : fd{other.fd},
          path{std::move(other.path)},
          base_offset{other.base_offset},
          total_bytes{other.total_bytes},
          total_secs{other.total_secs},
          sec_sz{other.sec_sz},
          read_only{other.read_only},
          is_block_dev{other.is_block_dev},
          online{other.online} {
      other.fd = -1;
      other.online = false;
    }

    Device& operator=(Device&& other) noexcept {
      if (this != &other) {
        close_fd();
        fd = other.fd;
        path = std::move(other.path);
        base_offset = other.base_offset;
        total_bytes = other.total_bytes;
        total_secs = other.total_secs;
        sec_sz = other.sec_sz;
        read_only = other.read_only;
        is_block_dev = other.is_block_dev;
        online = other.online;
        other.fd = -1;
        other.online = false;
      }

      return *this;
    }

    ~Device() noexcept { close_fd(); }

    void close_fd() noexcept {
      if (fd >= 0) {
        ::close(fd);
        fd = -1;
      }

      online = false;
    }
  };

 private:
  std::vector<Device> m_devs{};

  static constexpr std::uint64_t kMaxOffT =
      static_cast<std::uint64_t>(std::numeric_limits<off_t>::max());

  [[nodiscard]] Device* dev_ptr(std::uint16_t id) noexcept {
    return id < m_devs.size() ? &m_devs[id] : nullptr;
  }

  [[nodiscard]] const Device* dev_ptr(std::uint16_t id) const noexcept {
    return id < m_devs.size() ? &m_devs[id] : nullptr;
  }

  [[nodiscard]] static bool validate_range(const Device& d, std::uint64_t lba, std::uint32_t count,
                                           std::size_t buf_size, std::uint64_t& byte_off,
                                           std::size_t& byte_len) noexcept {
    if (!d.online || d.fd < 0 || d.sec_sz == 0) {
      return false;
    }

    const std::uint64_t sec_sz = d.sec_sz;
    if (count > std::numeric_limits<std::uint64_t>::max() / sec_sz) {
      return false;
    }

    const std::uint64_t len64 = static_cast<std::uint64_t>(count) * sec_sz;
    if (lba > d.total_secs || count > d.total_secs - lba) {
      return false;
    }

    if (buf_size < len64) {
      return false;
    }

    const std::uint64_t rel_off = lba * sec_sz;
    if (rel_off > kMaxOffT - d.base_offset) {
      return false;
    }

    const std::uint64_t abs_off = d.base_offset + rel_off;
    if (len64 > kMaxOffT - abs_off) {
      return false;
    }

    byte_off = abs_off;
    byte_len = static_cast<std::size_t>(len64);
    return true;
  }

  [[nodiscard]] static orbis::Result<void> pread_all(int fd, std::byte* dst, std::size_t len,
                                                     std::uint64_t off) noexcept {
    std::size_t done = 0;
    while (done < len) {
      const ssize_t n = ::pread(fd, dst + done, len - done, static_cast<off_t>(off + done));
      if (n < 0) {
        if (errno == EINTR) {
          continue;
        }

        return std::unexpected(orbis::FsError::IoError);
      }

      if (n == 0) {
        return std::unexpected(orbis::FsError::IoError);
      }

      done += static_cast<std::size_t>(n);
    }

    return {};
  }

  [[nodiscard]] static orbis::Result<void> pwrite_all(int fd, const std::byte* src, std::size_t len,
                                                      std::uint64_t off) noexcept {
    std::size_t done = 0;
    while (done < len) {
      const ssize_t n = ::pwrite(fd, src + done, len - done, static_cast<off_t>(off + done));
      if (n < 0) {
        if (errno == EINTR) {
          continue;
        }

        if (errno == ENOSPC) {
          return std::unexpected(orbis::FsError::NoSpace);
        }

        return std::unexpected(orbis::FsError::IoError);
      }

      if (n == 0) {
        return std::unexpected(orbis::FsError::IoError);
      }

      done += static_cast<std::size_t>(n);
    }

    return {};
  }

  [[nodiscard]] static std::uint32_t crc32_ieee(std::span<const std::byte> data) noexcept {
    std::uint32_t crc = 0xFFFF'FFFF;
    for (std::byte raw : data) {
      crc ^= static_cast<std::uint8_t>(raw);
      for (int b = 0; b < 8; ++b) {
        crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB8'8320) : (crc >> 1);
      }
    }

    return crc ^ 0xFFFF'FFFF;
  }

  [[nodiscard]] static std::uint32_t load_le32(std::span<const std::byte> buf,
                                               std::size_t off) noexcept {
    std::uint32_t v = 0;
    std::memcpy(&v, buf.data() + off, sizeof(v));
    return v;
  }

  [[nodiscard]] static std::uint64_t load_le64(std::span<const std::byte> buf,
                                               std::size_t off) noexcept {
    std::uint64_t v = 0;
    std::memcpy(&v, buf.data() + off, sizeof(v));
    return v;
  }

  [[nodiscard]] static std::expected<void, FileDiskError> probe_geometry(
      Device& d, const FileDeviceSpec& spec) noexcept {
    struct stat st{};
    if (::fstat(d.fd, &st) != 0) {
      return std::unexpected(FileDiskError{orbis::FsError::IoError, errno, "fstat failed"});
    }

    std::uint64_t raw_bytes = 0;
    if (S_ISBLK(st.st_mode)) {
      d.is_block_dev = true;
#if defined(__linux__)
      std::uint64_t bdev_bytes = 0;
      if (::ioctl(d.fd, BLKGETSIZE64, &bdev_bytes) != 0) {
        return std::unexpected(
            FileDiskError{orbis::FsError::IoError, errno, "BLKGETSIZE64 failed"});
      }

      raw_bytes = bdev_bytes;

      int logical_ssz = 0;
      if (::ioctl(d.fd, BLKSSZGET, &logical_ssz) == 0 && logical_ssz >= 512 &&
          (logical_ssz & (logical_ssz - 1)) == 0) {
        d.sec_sz = static_cast<std::uint32_t>(logical_ssz);
      }
#else
      {
        return std::unexpected(
            FileDiskError{orbis::FsError::Unsupported, ENOTSUP, "block device probe unsupported"});
      }
#endif
    } else if (S_ISREG(st.st_mode)) {
      d.is_block_dev = false;
      if (st.st_size < 0) {
        return std::unexpected(FileDiskError{orbis::FsError::IoError, EINVAL, "negative size"});
      }

      raw_bytes = static_cast<std::uint64_t>(st.st_size);
    } else {
      return std::unexpected(FileDiskError{orbis::FsError::InvalidArgument, EINVAL,
                                           "not a regular file or block dev"});
    }

    if (spec.offset_bytes % d.sec_sz != 0) {
      return std::unexpected(
          FileDiskError{orbis::FsError::InvalidArgument, EINVAL, "offset not sector-aligned"});
    }

    if (spec.size_bytes % d.sec_sz != 0) {
      return std::unexpected(
          FileDiskError{orbis::FsError::InvalidArgument, EINVAL, "size not sector-aligned"});
    }

    if (spec.offset_bytes >= raw_bytes) {
      return std::unexpected(
          FileDiskError{orbis::FsError::OutOfBounds, EINVAL, "offset beyond end of device"});
    }

    const std::uint64_t avail = raw_bytes - spec.offset_bytes;
    if (spec.size_bytes == 0) {
      d.total_bytes = avail;
    } else if (spec.size_bytes <= avail) {
      d.total_bytes = spec.size_bytes;
    } else {
      return std::unexpected(
          FileDiskError{orbis::FsError::OutOfBounds, EINVAL, "requested size exceeds device"});
    }

    if (spec.offset_bytes > kMaxOffT || d.total_bytes > kMaxOffT - spec.offset_bytes) {
      return std::unexpected(
          FileDiskError{orbis::FsError::OutOfBounds, EOVERFLOW, "partition range overflows off_t"});
    }

    d.base_offset = spec.offset_bytes;
    d.total_secs = d.total_bytes / d.sec_sz;
    if (d.total_secs == 0) {
      return std::unexpected(
          FileDiskError{orbis::FsError::InvalidArgument, EINVAL, "device has 0 sectors"});
    }

    return {};
  }

  [[nodiscard]] static std::expected<Device, FileDiskError> open_device_obj(
      const FileDeviceSpec& spec) noexcept {
    if (spec.path.empty()) {
      return std::unexpected(
          FileDiskError{orbis::FsError::InvalidArgument, EINVAL, "empty device path"});
    }

    Device d{};
    d.path.assign(spec.path);
    d.read_only = spec.read_only;

    int flags = (spec.read_only ? O_RDONLY : O_RDWR) | O_CLOEXEC;
    d.fd = ::open(d.path.c_str(), flags);
    if (d.fd < 0) {
      return std::unexpected(FileDiskError{orbis::FsError::IoError, errno, "open failed"});
    }

    if (auto res = probe_geometry(d, spec); !res) {
      return std::unexpected(res.error());
    }

    d.online = true;
    return d;
  }

 public:
  FileDisk() noexcept = default;

  [[nodiscard]] std::size_t device_count() const noexcept { return m_devs.size(); }
  [[nodiscard]] const Device* device_info(std::uint16_t id) const noexcept { return dev_ptr(id); }

  void set_online(std::uint16_t id, bool online) noexcept {
    if (auto* d = dev_ptr(id); d != nullptr && d->fd >= 0) {
      d->online = online;
    }
  }

  [[nodiscard]] std::expected<std::uint16_t, FileDiskError> add_device(
      const FileDeviceSpec& spec) noexcept {
    if (m_devs.size() >= std::numeric_limits<std::uint16_t>::max()) {
      return std::unexpected(
          FileDiskError{orbis::FsError::InvalidArgument, EOVERFLOW, "too many devices"});
    }

    auto dev = open_device_obj(spec);
    if (!dev) {
      return std::unexpected(dev.error());
    }

    auto id = static_cast<std::uint16_t>(m_devs.size());
    m_devs.push_back(std::move(*dev));
    return id;
  }

  // Register a device at an explicit pool device_id (for sparse multi-device pools).
  [[nodiscard]] std::expected<void, FileDiskError> add_device_at(
      std::uint16_t id, const FileDeviceSpec& spec) noexcept {
    if (id == std::numeric_limits<std::uint16_t>::max()) {
      return std::unexpected(
          FileDiskError{orbis::FsError::InvalidArgument, EOVERFLOW, "invalid device id"});
    }

    auto dev = open_device_obj(spec);
    if (!dev) {
      return std::unexpected(dev.error());
    }

    if (id >= m_devs.size()) {
      m_devs.resize(static_cast<std::size_t>(id) + 1);
    }

    m_devs[id] = std::move(*dev);
    return {};
  }

  // Extend or shrink a regular image file backing an attached device.
  [[nodiscard]] std::expected<void, FileDiskError> resize_file(
      std::uint16_t id, std::uint64_t new_size_bytes) noexcept {
    auto* d = dev_ptr(id);
    if (d == nullptr || !d->online || d->fd < 0) {
      return std::unexpected(
          FileDiskError{orbis::FsError::InvalidArgument, EINVAL, "device not open"});
    }

    if (d->is_block_dev) {
      return std::unexpected(
          FileDiskError{orbis::FsError::Unsupported, ENOTSUP, "cannot resize block device"});
    }

    if (d->read_only) {
      return std::unexpected(
          FileDiskError{orbis::FsError::ReadOnlyVolume, EROFS, "device is read-only"});
    }

    if (new_size_bytes == 0 || new_size_bytes % d->sec_sz != 0 || d->base_offset > kMaxOffT ||
        new_size_bytes > kMaxOffT - d->base_offset) {
      return std::unexpected(
          FileDiskError{orbis::FsError::InvalidArgument, EINVAL, "invalid resize byte length"});
    }

    const std::uint64_t file_size = d->base_offset + new_size_bytes;
    while (::ftruncate(d->fd, static_cast<off_t>(file_size)) != 0) {
      if (errno == EINTR) {
        continue;
      }

      return std::unexpected(FileDiskError{orbis::FsError::IoError, errno, "ftruncate failed"});
    }

    d->total_bytes = new_size_bytes;
    d->total_secs = new_size_bytes / d->sec_sz;
    return {};
  }

  // Create or truncate a raw backing image file for mkfs.
  [[nodiscard]] static std::expected<void, FileDiskError> create_image_file(
      std::string_view path, std::uint64_t size_bytes, bool sparse = true) noexcept {
    if (size_bytes > kMaxOffT) {
      return std::unexpected(
          FileDiskError{orbis::FsError::InvalidArgument, EOVERFLOW, "image size overflows off_t"});
    }

    std::string p{path};
    int fd = ::open(p.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) {
      return std::unexpected(FileDiskError{orbis::FsError::IoError, errno, "create failed"});
    }

    while (::ftruncate(fd, static_cast<off_t>(size_bytes)) != 0) {
      if (errno == EINTR) {
        continue;
      }

      int rc = errno;
      ::close(fd);
      return std::unexpected(FileDiskError{orbis::FsError::IoError, rc, "ftruncate failed"});
    }

#if defined(__linux__)
    if (!sparse && size_bytes > 0) {
      while (::fallocate(fd, 0, 0, static_cast<off_t>(size_bytes)) != 0) {
        if (errno == EINTR) {
          continue;
        }

        int rc = errno;
        ::close(fd);
        return std::unexpected(FileDiskError{orbis::FsError::IoError, rc, "fallocate failed"});
      }
    }
#else
    {
      (void)sparse;
    }
#endif

    if (::close(fd) != 0) {
      return std::unexpected(FileDiskError{orbis::FsError::IoError, errno, "close failed"});
    }

    return {};
  }

  // Detect a GPT partition matching orbis::GPT_PARTITION_TYPE_GUID (512 or 4096 B sectors).
  // Returns true if found, leaving out_offset/out_size untouched if the image is raw.
  [[nodiscard]] static bool detect_orbis_gpt_partition(std::string_view path,
                                                       std::uint64_t& out_offset,
                                                       std::uint64_t& out_size) noexcept {
    std::string p{path};
    int fd = ::open(p.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
      return false;
    }

    struct FdGuard {
      int fd;
      ~FdGuard() noexcept { ::close(fd); }
    } guard{fd};

    struct stat st{};
    if (::fstat(fd, &st) != 0) {
      return false;
    }

    std::uint64_t raw_bytes = 0;
    std::uint32_t ssz = FILE_DEFAULT_SECTOR_SIZE;
    if (S_ISBLK(st.st_mode)) {
#if defined(__linux__)
      if (::ioctl(fd, BLKGETSIZE64, &raw_bytes) != 0) {
        return false;
      }

      int lssz = 0;
      if (::ioctl(fd, BLKSSZGET, &lssz) == 0 && (lssz == 512 || lssz == 4096)) {
        ssz = static_cast<std::uint32_t>(lssz);
      }
#else
      {
        return false;
      }
#endif
    } else if (S_ISREG(st.st_mode) && st.st_size >= 0) {
      raw_bytes = static_cast<std::uint64_t>(st.st_size);
    } else {
      return false;
    }

    if (raw_bytes < static_cast<std::uint64_t>(ssz) * 4u) {
      return false;
    }

    std::array<std::byte, 4096> mbr{};
    if (!pread_all(fd, mbr.data(), ssz, 0) || static_cast<std::uint8_t>(mbr[510]) != 0x55 ||
        static_cast<std::uint8_t>(mbr[511]) != 0xAA) {
      return false;
    }

    bool protective = false;
    for (std::size_t i = 0; i < 4; ++i) {
      if (static_cast<std::uint8_t>(mbr[446 + i * 16 + 4]) == 0xEE) {
        protective = true;
        break;
      }
    }

    if (!protective) {
      return false;
    }

    std::array<std::byte, 4096> hdr{};
    if (!pread_all(fd, hdr.data(), ssz, ssz)) {
      return false;
    }

    if (std::memcmp(hdr.data(), "EFI PART", 8) != 0) {
      return false;
    }

    const std::uint32_t hdr_size = load_le32(hdr, 12);
    if (hdr_size < 92 || hdr_size > ssz) {
      return false;
    }

    const std::uint32_t saved_crc = load_le32(hdr, 16);
    std::array<std::byte, 4096> crc_buf = hdr;
    std::memset(crc_buf.data() + 16, 0, 4);
    if (crc32_ieee(std::span{crc_buf}.first(hdr_size)) != saved_crc) {
      return false;
    }

    const std::uint64_t entry_lba = load_le64(hdr, 72);
    const std::uint32_t entry_count = load_le32(hdr, 80);
    const std::uint32_t entry_size = load_le32(hdr, 84);
    const std::uint32_t entries_crc = load_le32(hdr, 88);
    if (entry_count == 0 || entry_count > 4096 || entry_size < 128 || entry_size > 1024) {
      return false;
    }

    const std::uint64_t table_bytes = static_cast<std::uint64_t>(entry_count) * entry_size;
    if (entry_lba > raw_bytes / ssz || table_bytes > raw_bytes - entry_lba * ssz) {
      return false;
    }

    std::vector<std::byte> table(static_cast<std::size_t>(table_bytes));
    if (!pread_all(fd, table.data(), table.size(), entry_lba * ssz)) {
      return false;
    }

    if (crc32_ieee(table) != entries_crc) {
      return false;
    }

    const std::uint64_t total_lbas = raw_bytes / ssz;
    for (std::uint32_t i = 0; i < entry_count; ++i) {
      const std::size_t off = static_cast<std::size_t>(i) * entry_size;
      if (std::memcmp(table.data() + off, orbis::ORBIS_GPT_TYPE_GUID.data(), 16) != 0) {
        continue;
      }

      const std::uint64_t first_lba = load_le64(table, off + 32);
      const std::uint64_t last_lba = load_le64(table, off + 40);
      if (first_lba == 0 || last_lba < first_lba || last_lba >= total_lbas) {
        return false;
      }

      out_offset = first_lba * ssz;
      out_size = (last_lba - first_lba + 1u) * ssz;
      return true;
    }

    return false;
  }

  void close_all() noexcept {
    for (auto& d : m_devs) {
      d.close_fd();
    }

    m_devs.clear();
  }

  // BlockTransport (primary device 0)
  [[nodiscard]] std::uint32_t sector_size() const noexcept { return device_sector_size(0); }
  [[nodiscard]] std::uint64_t total_sectors() const noexcept { return device_total_sectors(0); }

  [[nodiscard]] orbis::Result<void> read_sectors(std::uint64_t lba, std::uint32_t count,
                                                 std::span<std::byte> out) noexcept {
    return read_device_sectors(0, lba, count, out);
  }

  [[nodiscard]] orbis::Result<void> write_sectors(std::uint64_t lba, std::uint32_t count,
                                                  std::span<const std::byte> in,
                                                  bool fua) noexcept {
    return write_device_sectors(0, lba, count, in, fua);
  }

  [[nodiscard]] orbis::Result<void> flush() noexcept { return flush_device(0); }

  [[nodiscard]] orbis::Result<void> discard(std::uint64_t lba, std::uint32_t count) noexcept {
    return discard_device(0, lba, count);
  }

  // MultiDeviceTransport
  [[nodiscard]] std::uint32_t device_sector_size(std::uint16_t device_id) const noexcept {
    const auto* d = dev_ptr(device_id);
    return (d != nullptr && d->online) ? d->sec_sz : 0;
  }

  [[nodiscard]] std::uint64_t device_total_sectors(std::uint16_t device_id) const noexcept {
    const auto* d = dev_ptr(device_id);
    return (d != nullptr && d->online) ? d->total_secs : 0;
  }

  [[nodiscard]] orbis::Result<void> read_device_sectors(std::uint16_t device_id, std::uint64_t lba,
                                                        std::uint32_t count,
                                                        std::span<std::byte> out) noexcept {
    auto* d = dev_ptr(device_id);
    if (d == nullptr) {
      return std::unexpected(orbis::FsError::IoError);
    }

    std::uint64_t byte_off = 0;
    std::size_t byte_len = 0;
    if (!validate_range(*d, lba, count, out.size(), byte_off, byte_len)) {
      return std::unexpected(orbis::FsError::OutOfBounds);
    }

    return pread_all(d->fd, out.data(), byte_len, byte_off);
  }

  [[nodiscard]] orbis::Result<void> write_device_sectors(std::uint16_t device_id, std::uint64_t lba,
                                                         std::uint32_t count,
                                                         std::span<const std::byte> in,
                                                         bool fua) noexcept {
    auto* d = dev_ptr(device_id);
    if (d == nullptr) {
      return std::unexpected(orbis::FsError::IoError);
    }

    if (d->read_only) {
      return std::unexpected(orbis::FsError::ReadOnlyVolume);
    }

    std::uint64_t byte_off = 0;
    std::size_t byte_len = 0;
    if (!validate_range(*d, lba, count, in.size(), byte_off, byte_len)) {
      return std::unexpected(orbis::FsError::OutOfBounds);
    }

    auto res = pwrite_all(d->fd, in.data(), byte_len, byte_off);
    if (!res) {
      return res;
    }

    if (fua) {
      return flush_device(device_id);
    }

    return {};
  }

  [[nodiscard]] orbis::Result<void> flush_device(std::uint16_t device_id) noexcept {
    auto* d = dev_ptr(device_id);
    if (d == nullptr || !d->online || d->fd < 0) {
      return std::unexpected(orbis::FsError::IoError);
    }

    if (d->read_only) {
      return {};
    }

    while (::fsync(d->fd) != 0) {
      if (errno == EINTR) {
        continue;
      }

      return std::unexpected(orbis::FsError::IoError);
    }

    return {};
  }

  [[nodiscard]] orbis::Result<void> discard_device(std::uint16_t device_id, std::uint64_t lba,
                                                   std::uint32_t count) noexcept {
    auto* d = dev_ptr(device_id);
    if (d == nullptr) {
      return std::unexpected(orbis::FsError::IoError);
    }

    if (d->read_only) {
      return std::unexpected(orbis::FsError::ReadOnlyVolume);
    }

    std::uint64_t byte_off = 0;
    std::size_t byte_len = 0;
    if (!validate_range(*d, lba, count, std::numeric_limits<std::size_t>::max(), byte_off,
                        byte_len)) {
      return std::unexpected(orbis::FsError::OutOfBounds);
    }

#if defined(__linux__)
    if (!d->is_block_dev && byte_len > 0) {
      (void)::fallocate(d->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                        static_cast<off_t>(byte_off), static_cast<off_t>(byte_len));
    }
#endif
    return {};
  }
};

static_assert(orbis::BlockTransport<FileDisk>);
static_assert(orbis::MultiDeviceTransport<FileDisk>);
}  // namespace host
