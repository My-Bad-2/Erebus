module;

#include <fcntl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <new>

export module erebus.orbis_cli.session;

import std;
export import erebus.cli;
export import erebus.crypto;
export import erebus.host.file_disk;
export import erebus.orbis;

export namespace orbis_cli {
enum class ExitCode : int {
  Ok = 0,
  Error = 1,
  Corrupt = 2,
  Locked = 3,
  NoSpace = 4,
};

[[nodiscard]] constexpr ExitCode exit_code_for(orbis::FsError err) noexcept {
  switch (err) {
    case orbis::FsError::Ok:
      return ExitCode::Ok;
    case orbis::FsError::CorruptSuperblock:
    case orbis::FsError::CorruptNode:
    case orbis::FsError::CorruptWal:
    case orbis::FsError::ChecksumMismatch:
    case orbis::FsError::IncompatibleFeature:
      return ExitCode::Corrupt;
    case orbis::FsError::Locked:
    case orbis::FsError::AuthFailed:
      return ExitCode::Locked;
    case orbis::FsError::NoSpace:
    case orbis::FsError::QuotaExceeded:
      return ExitCode::NoSpace;
    default:
      return ExitCode::Error;
  }
}

[[nodiscard]] constexpr std::string_view fs_error_name(orbis::FsError err) noexcept {
  switch (err) {
    case orbis::FsError::Ok:
      return "ok";
    case orbis::FsError::IoError:
      return "io_error";
    case orbis::FsError::CorruptSuperblock:
      return "corrupt_superblock";
    case orbis::FsError::CorruptNode:
      return "corrupt_node";
    case orbis::FsError::CorruptWal:
      return "corrupt_wal";
    case orbis::FsError::ChecksumMismatch:
      return "checksum_mismatch";
    case orbis::FsError::IncompatibleFeature:
      return "incompatible_feature";
    case orbis::FsError::ReadOnlyVolume:
      return "read_only_volume";
    case orbis::FsError::Immutable:
      return "immutable";
    case orbis::FsError::NotFound:
      return "not_found";
    case orbis::FsError::AlreadyExists:
      return "already_exists";
    case orbis::FsError::NotDirectory:
      return "not_directory";
    case orbis::FsError::IsDirectory:
      return "is_directory";
    case orbis::FsError::DirectoryNotEmpty:
      return "directory_not_empty";
    case orbis::FsError::NoSpace:
      return "no_space";
    case orbis::FsError::OutOfMemory:
      return "out_of_memory";
    case orbis::FsError::InvalidArgument:
      return "invalid_argument";
    case orbis::FsError::NameTooLong:
      return "name_too_long";
    case orbis::FsError::OutOfBounds:
      return "out_of_bounds";
    case orbis::FsError::Unsupported:
      return "unsupported";
    case orbis::FsError::Locked:
      return "locked";
    case orbis::FsError::AuthFailed:
      return "auth_failed";
    case orbis::FsError::QuotaExceeded:
      return "quota_exceeded";
  }

  return "unknown_error";
}

[[nodiscard]] constexpr std::string_view file_type_name(orbis::FileType ft) noexcept {
  switch (ft) {
    case orbis::FileType::Regular:
      return "file";
    case orbis::FileType::Directory:
      return "dir";
    case orbis::FileType::Symlink:
      return "symlink";
    case orbis::FileType::Unknown:
      return "unknown";
  }

  return "unknown";
}

[[nodiscard]] constexpr std::string_view csum_algo_name(orbis::CsumAlgo a) noexcept {
  switch (a) {
    case orbis::CsumAlgo::Crc32c:
      return "crc32c";
    case orbis::CsumAlgo::XxHash3_128:
      return "xxhash3-128";
    case orbis::CsumAlgo::Blake3:
      return "blake3";
  }

  return "unknown";
}

[[nodiscard]] constexpr std::string_view enc_algo_name(orbis::EncAlgo a) noexcept {
  switch (a) {
    case orbis::EncAlgo::None:
      return "none";
    case orbis::EncAlgo::Aes256GcmSiv:
      return "aes-256-gcm-siv";
    case orbis::EncAlgo::XChaCha20Poly1305:
      return "xchacha20-poly1305";
  }

  return "unknown";
}

[[nodiscard]] constexpr std::string_view compression_name(orbis::CompressionCodec c) noexcept {
  switch (c) {
    case orbis::CompressionCodec::None:
      return "none";
    case orbis::CompressionCodec::Lz4:
      return "lz4";
  }

  return "unknown";
}

[[nodiscard]] constexpr std::string_view stream_name(orbis::AllocStream s) noexcept {
  switch (s) {
    case orbis::AllocStream::Hot:
      return "hot";
    case orbis::AllocStream::Warm:
      return "warm";
    case orbis::AllocStream::Cold:
      return "cold";
  }

  return "unknown";
}

[[nodiscard]] constexpr std::string_view tier_name(orbis::DeviceTier t) noexcept {
  switch (t) {
    case orbis::DeviceTier::NvmeFast:
      return "nvme";
    case orbis::DeviceTier::ZnsZone:
      return "zns";
    case orbis::DeviceTier::CapacityHdd:
      return "hdd";
    case orbis::DeviceTier::ObjectS3:
      return "s3";
  }

  return "unknown";
}

[[nodiscard]] constexpr std::string_view device_state_name(orbis::DeviceState s) noexcept {
  switch (s) {
    case orbis::DeviceState::Online:
      return "online";
    case orbis::DeviceState::Degraded:
      return "degraded";
    case orbis::DeviceState::Draining:
      return "draining";
    case orbis::DeviceState::Offline:
      return "offline";
  }

  return "unknown";
}

[[nodiscard]] constexpr std::string_view redundancy_name(orbis::RedundancyProfile r) noexcept {
  switch (r) {
    case orbis::RedundancyProfile::Single:
      return "single";
    case orbis::RedundancyProfile::DupMeta:
      return "dup-meta";
    case orbis::RedundancyProfile::Mirror2:
      return "mirror2";
    case orbis::RedundancyProfile::Mirror3:
      return "mirror3";
    case orbis::RedundancyProfile::EcRs:
      return "ec-rs";
  }

  return "unknown";
}

[[nodiscard]] constexpr std::string_view profile_name(orbis::WorkloadProfile p) noexcept {
  switch (p) {
    case orbis::WorkloadProfile::DefaultBalanced:
      return "balanced";
    case orbis::WorkloadProfile::LowLatencyOltp:
      return "oltp";
    case orbis::WorkloadProfile::SequentialBulk:
      return "bulk";
    case orbis::WorkloadProfile::ArchiveImmutable:
      return "archive";
  }

  return "unknown";
}

[[nodiscard]] constexpr std::string_view acl_tag_name(orbis::AclTag t) noexcept {
  switch (t) {
    case orbis::AclTag::Owner:
      return "owner";
    case orbis::AclTag::Group:
      return "group";
    case orbis::AclTag::Everyone:
      return "everyone";
    case orbis::AclTag::User:
      return "user";
    case orbis::AclTag::GroupId:
      return "group_id";
  }

  return "unknown";
}

[[nodiscard]] constexpr std::string_view acl_type_name(orbis::AclType t) noexcept {
  switch (t) {
    case orbis::AclType::Allow:
      return "allow";
    case orbis::AclType::Deny:
      return "deny";
  }

  return "unknown";
}

class PosixPageCache {
 public:
  bool secure_wipe{false};

  [[nodiscard]] std::byte* alloc_aligned(std::size_t bytes) noexcept {
    if (bytes == 0) {
      return nullptr;
    }

    return new (std::align_val_t{orbis::BLOCK_SIZE}, std::nothrow) std::byte[bytes];
  }

  void free_aligned(std::byte* ptr, std::size_t bytes) noexcept {
    if (ptr == nullptr) {
      return;
    }

    if (secure_wipe && bytes > 0) {
      ulib::crypto::secure_zero(std::span<std::byte>{ptr, bytes});
    }

    operator delete[](ptr, std::align_val_t{orbis::BLOCK_SIZE});
  }
};

class PosixRuntime {
 public:
  [[nodiscard]] std::uint64_t now_ns() noexcept {
    struct timespec ts{};
    if (::clock_gettime(CLOCK_REALTIME, &ts) != 0 || ts.tv_sec < 0) {
      return 0;
    }

    return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ul +
           static_cast<std::uint64_t>(ts.tv_nsec);
  }

  void fill_random(std::span<std::byte> out) noexcept {
    std::size_t done = 0;
#if defined(__linux__)
    while (done < out.size()) {
      const ssize_t n = ::getrandom(out.data() + done, out.size() - done, 0);
      if (n < 0) {
        if (errno == EINTR) {
          continue;
        }

        break;
      }

      done += static_cast<std::size_t>(n);
    }
#endif
    if (done < out.size()) {
      int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
      if (fd >= 0) {
        while (done < out.size()) {
          const ssize_t n = ::read(fd, out.data() + done, out.size() - done);
          if (n <= 0) {
            if (n < 0 && errno == EINTR) {
              continue;
            }

            break;
          }

          done += static_cast<std::size_t>(n);
        }

        ::close(fd);
      }
    }
  }
};

static_assert(orbis::PageCacheBackend<PosixPageCache>);
static_assert(orbis::PlatformRuntime<PosixRuntime>);

using CliVolume = orbis::Volume<host::FileDisk, PosixPageCache, PosixRuntime>;

struct ScopedKey {
  orbis::VolumeKey key{};
  bool valid{false};

  ScopedKey() noexcept = default;
  ScopedKey(const ScopedKey&) = delete;
  ScopedKey& operator=(const ScopedKey&) = delete;

  ScopedKey(ScopedKey&& other) noexcept : key{other.key}, valid{other.valid} {
    ulib::crypto::secure_zero(other.key);
    other.valid = false;
  }

  ScopedKey& operator=(ScopedKey&& other) noexcept {
    if (this != &other) {
      wipe();
      key = other.key;
      valid = other.valid;
      ulib::crypto::secure_zero(other.key);
      other.valid = false;
    }

    return *this;
  }

  ~ScopedKey() noexcept { wipe(); }

  void wipe() noexcept {
    ulib::crypto::secure_zero(key);
    valid = false;
  }
};

inline void write_all_fd(int fd, std::string_view sv) noexcept {
  std::size_t done = 0;
  while (done < sv.size()) {
    const ssize_t n = ::write(fd, sv.data() + done, sv.size() - done);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }

      return;
    }

    if (n == 0) {
      return;
    }

    done += static_cast<std::size_t>(n);
  }
}

inline void print_out(std::string_view sv) noexcept { write_all_fd(STDOUT_FILENO, sv); }
inline void print_err(std::string_view sv) noexcept { write_all_fd(STDERR_FILENO, sv); }

inline void print_help(std::string_view usage, std::string_view summary,
                       std::span<const erebus::cli::FlagSpec> specs) noexcept {
  erebus::cli::format_help(usage, summary, specs,
                           [](std::string_view s) noexcept { print_out(s); });
}

inline void print_cli_error(const erebus::cli::CliError& err) noexcept {
  print_err("orbis: ");
  erebus::cli::format_error(err, [](std::string_view s) noexcept { print_err(s); });
  print_err("\n");
}

inline void print_fs_error(std::string_view context, orbis::FsError err) noexcept {
  print_err("orbis: ");
  print_err(context);
  print_err(": ");
  print_err(fs_error_name(err));
  print_err("\n");
}

inline void print_disk_error(std::string_view path, const host::FileDiskError& err) noexcept {
  print_err("orbis: ");
  print_err(path);
  print_err(": ");
  print_err(err.detail);
  if (err.sys_errno != 0) {
    print_err(" (");
    print_err(std::strerror(err.sys_errno));
    print_err(")");
  }

  print_err("\n");
}

[[nodiscard]] inline int hex_nibble(char c) noexcept {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }

  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }

  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }

  return -1;
}

[[nodiscard]] inline bool decode_key_bytes(std::span<const std::byte> raw,
                                           orbis::VolumeKey& out) noexcept {
  if (raw.size() == out.size()) {
    std::memcpy(out.data(), raw.data(), out.size());
    return true;
  }

  // Strip a single trailing newline (or CRLF) for hex or raw-key files written by text tools.
  std::size_t trimmed = raw.size();
  while (trimmed > 0 &&
         (raw[trimmed - 1] == std::byte{'\n'} || raw[trimmed - 1] == std::byte{'\r'})) {
    --trimmed;
  }

  if (trimmed == out.size()) {
    std::memcpy(out.data(), raw.data(), out.size());
    return true;
  }

  if (trimmed == out.size() * 2) {
    for (std::size_t i = 0; i < out.size(); ++i) {
      const int hi = hex_nibble(static_cast<char>(raw[i * 2]));
      const int lo = hex_nibble(static_cast<char>(raw[i * 2 + 1]));
      if (hi < 0 || lo < 0) {
        ulib::crypto::secure_zero(out);
        return false;
      }

      out[i] = static_cast<std::byte>((hi << 4) | lo);
    }

    return true;
  }

  return false;
}

// Read key material from --key-file, --key-fd, or interactive prompt (never argv).
// Wipes all temporary buffers before returning.
[[nodiscard]] inline std::expected<ScopedKey, ExitCode> load_key(
    std::optional<std::string_view> key_file, std::optional<int> key_fd,
    std::string_view prompt) noexcept {
  if (key_file && key_fd) {
    print_err("orbis: specify only one of key file or key fd\n");
    return std::unexpected(ExitCode::Error);
  }

  std::array<std::byte, 128> buf{};
  struct BufWiper {
    std::span<std::byte> s;
    ~BufWiper() noexcept { ulib::crypto::secure_zero(s); }
  } wiper{buf};

  std::size_t total = 0;
  int fd = -1;
  bool close_fd = false;
  bool restore_tty = false;
  struct termios old_tio{};

  if (key_file) {
    std::string p{*key_file};
    fd = ::open(p.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
      print_err("orbis: failed to open key file: ");
      print_err(std::strerror(errno));
      print_err("\n");
      return std::unexpected(ExitCode::Error);
    }

    close_fd = true;
  } else if (key_fd) {
    if (*key_fd < 0) {
      print_err("orbis: invalid key fd\n");
      return std::unexpected(ExitCode::Error);
    }

    fd = *key_fd;
  } else {
    fd = ::open("/dev/tty", O_RDWR | O_CLOEXEC);
    if (fd >= 0) {
      close_fd = true;
      if (::tcgetattr(fd, &old_tio) == 0) {
        struct termios no_echo = old_tio;
        no_echo.c_lflag &= ~static_cast<tcflag_t>(ECHO);
        if (::tcsetattr(fd, TCSANOW, &no_echo) == 0) {
          restore_tty = true;
        }
      }

      write_all_fd(fd, prompt);
    } else {
      fd = STDIN_FILENO;
      print_err(prompt);
    }
  }

  const bool interactive = !key_file && !key_fd;
  while (total < buf.size()) {
    const ssize_t n = ::read(fd, buf.data() + total, interactive ? 1 : (buf.size() - total));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }

      if (restore_tty) {
        (void)::tcsetattr(fd, TCSANOW, &old_tio);
        write_all_fd(fd, "\n");
      }

      if (close_fd) {
        ::close(fd);
      }

      print_err("orbis: failed to read key\n");
      return std::unexpected(ExitCode::Error);
    }

    if (n == 0) {
      break;
    }

    total += static_cast<std::size_t>(n);
    if (interactive && buf[total - 1] == std::byte{'\n'}) {
      break;
    }
  }

  if (restore_tty) {
    (void)::tcsetattr(fd, TCSANOW, &old_tio);
    write_all_fd(fd, "\n");
  }

  if (close_fd) {
    ::close(fd);
  }

  ScopedKey out{};
  if (!decode_key_bytes(std::span<const std::byte>{buf.data(), total}, out.key)) {
    print_err("orbis: key must be 32 raw bytes or 64 hex characters\n");
    return std::unexpected(ExitCode::Locked);
  }

  out.valid = true;
  return out;
}

[[nodiscard]] inline std::string format_uuid(const orbis::Uuid& uuid) noexcept {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out{};
  out.reserve(36);
  for (std::size_t i = 0; i < uuid.size(); ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) {
      out.push_back('-');
    }

    const auto b = static_cast<std::uint8_t>(uuid[i]);
    out.push_back(kHex[b >> 4]);
    out.push_back(kHex[b & 0x0Fu]);
  }

  return out;
}

[[nodiscard]] inline std::string format_mode(std::uint32_t mode) noexcept {
  std::string s(10, '-');
  const std::uint32_t ft = mode & orbis::MODE_TYPE_MASK;
  if (ft == orbis::MODE_IFDIR) {
    s[0] = 'd';
  } else if (ft == orbis::MODE_IFLNK) {
    s[0] = 'l';
  }

  static constexpr std::string_view kRwx = "rwxrwxrwx";
  for (std::size_t i = 0; i < 9; ++i) {
    if ((mode & (1u << (8u - i))) != 0) {
      s[1 + i] = kRwx[i];
    }
  }

  if ((mode & 04000u) != 0) {
    s[3] = (s[3] == 'x') ? 's' : 'S';
  }

  if ((mode & 02000u) != 0) {
    s[6] = (s[6] == 'x') ? 's' : 'S';
  }

  if ((mode & 01000u) != 0) {
    s[9] = (s[9] == 'x') ? 't' : 'T';
  }

  return s;
}

[[nodiscard]] inline std::string format_bytes_human(std::uint64_t bytes) noexcept {
  static constexpr std::string_view kUnits[] = {"B", "KiB", "MiB", "GiB", "TiB"};
  double v = static_cast<double>(bytes);
  std::size_t u = 0;
  while (v >= 1024.0 && u < 4) {
    v /= 1024.0;
    ++u;
  }

  char buf[64]{};
  if (u == 0) {
    std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
  } else {
    std::snprintf(buf, sizeof(buf), "%.1f %.*s", v, static_cast<int>(kUnits[u].size()),
                  kUnits[u].data());
  }

  return std::string{buf};
}

[[nodiscard]] inline std::string format_flags_hex(std::uint64_t v) noexcept {
  char buf[24]{};
  std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(v));
  return std::string{buf};
}

class JsonWriter {
  std::string m_buf{};
  std::vector<bool> m_need_comma{};

  void before_value() noexcept {
    if (!m_need_comma.empty() && m_need_comma.back()) {
      m_buf.push_back(',');
    }

    if (!m_need_comma.empty()) {
      m_need_comma.back() = true;
    }
  }

  void append_escaped(std::string_view sv) noexcept {
    static constexpr char kHex[] = "0123456789abcdef";
    m_buf.push_back('"');
    for (char raw : sv) {
      const auto c = static_cast<unsigned char>(raw);
      switch (c) {
        case '"':
          m_buf.append("\\\"");
          break;
        case '\\':
          m_buf.append("\\\\");
          break;
        case '\b':
          m_buf.append("\\b");
          break;
        case '\f':
          m_buf.append("\\f");
          break;
        case '\n':
          m_buf.append("\\n");
          break;
        case '\r':
          m_buf.append("\\r");
          break;
        case '\t':
          m_buf.append("\\t");
          break;
        default:
          if (c < 0x20u) {
            m_buf.append("\\u00");
            m_buf.push_back(kHex[c >> 4]);
            m_buf.push_back(kHex[c & 0x0Fu]);
          } else {
            m_buf.push_back(static_cast<char>(c));
          }

          break;
      }
    }

    m_buf.push_back('"');
  }

 public:
  void begin_object() noexcept {
    before_value();
    m_buf.push_back('{');
    m_need_comma.push_back(false);
  }

  void end_object() noexcept {
    m_buf.push_back('}');
    if (!m_need_comma.empty()) {
      m_need_comma.pop_back();
    }
  }

  void begin_array() noexcept {
    before_value();
    m_buf.push_back('[');
    m_need_comma.push_back(false);
  }

  void end_array() noexcept {
    m_buf.push_back(']');
    if (!m_need_comma.empty()) {
      m_need_comma.pop_back();
    }
  }

  void key(std::string_view k) noexcept {
    if (!m_need_comma.empty() && m_need_comma.back()) {
      m_buf.push_back(',');
    }

    append_escaped(k);
    m_buf.push_back(':');
    if (!m_need_comma.empty()) {
      m_need_comma.back() = false;
    }
  }

  void str(std::string_view v) noexcept {
    before_value();
    append_escaped(v);
  }

  void u64(std::uint64_t v) noexcept {
    before_value();
    char tmp[32]{};
    std::snprintf(tmp, sizeof(tmp), "%llu", static_cast<unsigned long long>(v));
    m_buf.append(tmp);
  }

  void boolean(bool v) noexcept {
    before_value();
    m_buf.append(v ? "true" : "false");
  }

  void null() noexcept {
    before_value();
    m_buf.append("null");
  }

  void field_str(std::string_view k, std::string_view v) noexcept {
    key(k);
    str(v);
  }

  void field_u64(std::string_view k, std::uint64_t v) noexcept {
    key(k);
    u64(v);
  }

  void field_bool(std::string_view k, bool v) noexcept {
    key(k);
    boolean(v);
  }

  [[nodiscard]] std::string_view view() const noexcept { return m_buf; }

  void print() const noexcept {
    print_out(m_buf);
    print_out("\n");
  }
};

struct SessionOptions {
  std::vector<host::FileDeviceSpec> devices{};
  bool read_only{false};
  std::optional<std::string_view> key_file{};
  std::optional<int> key_fd{};
  bool json{false};
  bool allow_locked{false};
  bool prompt_if_encrypted{true};
  bool skip_pool_uuid_check{false};
};

struct ImgPath {
  std::string_view image{};
  std::string_view path{};
  bool has_path{false};
};

[[nodiscard]] inline ImgPath split_img_path(std::string_view spec) noexcept {
  const std::size_t colon = spec.find(':');
  if (colon == std::string_view::npos) {
    return ImgPath{spec, "/", false};
  }

  return ImgPath{spec.substr(0, colon), spec.substr(colon + 1), true};
}

class Session {
  // Heap-allocated so moving Session never invalidates CliVolume's references.
  struct State {
    host::FileDisk disk{};
    PosixPageCache cache{};
    PosixRuntime rt{};
    std::unique_ptr<CliVolume> vol{};
  };

  std::unique_ptr<State> m_state{};
  bool m_read_only{false};
  bool m_synced{false};

  [[nodiscard]] static bool read_sb_at_lba0(host::FileDisk& disk, std::uint16_t dev_id,
                                            orbis::SuperBlock& out) noexcept {
    const std::uint32_t ssz = disk.device_sector_size(dev_id);
    if (ssz == 0 || (orbis::BLOCK_SIZE % ssz) != 0) {
      return false;
    }

    const std::uint32_t spb = orbis::BLOCK_SIZE / ssz;
    if (disk.device_total_sectors(dev_id) < spb) {
      return false;
    }

    std::array<std::byte, orbis::BLOCK_SIZE> buf{};
    if (!disk.read_device_sectors(dev_id, 0, spb, buf)) {
      return false;
    }

    std::memcpy(&out, buf.data(), sizeof(out));
    return orbis::verify_superblock_checksum(out);
  }

 public:
  Session() noexcept = default;
  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;
  Session(Session&&) noexcept = default;
  Session& operator=(Session&&) noexcept = default;

  ~Session() noexcept {
    if (m_state) {
      if (m_state->vol) {
        m_state->vol->lock_volume();
        m_state->vol.reset();
      }

      m_state->disk.close_all();
    }
  }

  [[nodiscard]] CliVolume& vol() noexcept { return *m_state->vol; }
  [[nodiscard]] const CliVolume& vol() const noexcept { return *m_state->vol; }
  [[nodiscard]] host::FileDisk& disk() noexcept { return m_state->disk; }
  [[nodiscard]] PosixRuntime& rt() noexcept { return m_state->rt; }
  [[nodiscard]] bool read_only() const noexcept {
    return m_read_only || m_state->vol->is_read_only();
  }

  [[nodiscard]] static std::expected<Session, ExitCode> open(const SessionOptions& opts) noexcept {
    if (opts.devices.empty()) {
      print_err("orbis: missing image path\n");
      return std::unexpected(ExitCode::Error);
    }

    Session s{};
    s.m_state = std::make_unique<State>();
    s.m_read_only = opts.read_only;
    s.m_state->cache.secure_wipe = true;

    for (std::size_t i = 0; i < opts.devices.size(); ++i) {
      host::FileDeviceSpec spec = opts.devices[i];
      spec.read_only = opts.read_only || spec.read_only;
      if (spec.offset_bytes == 0 && spec.size_bytes == 0) {
        std::uint64_t gpt_off = 0;
        std::uint64_t gpt_sz = 0;
        if (host::FileDisk::detect_orbis_gpt_partition(spec.path, gpt_off, gpt_sz)) {
          spec.offset_bytes = gpt_off;
          spec.size_bytes = gpt_sz;
        }
      }

      auto id = s.m_state->disk.add_device(spec);
      if (!id) {
        print_disk_error(spec.path, id.error());
        return std::unexpected(exit_code_for(id.error().fs_err));
      }
    }

    s.m_state->vol = std::make_unique<CliVolume>(s.m_state->disk, s.m_state->cache, s.m_state->rt);
    auto m = s.m_state->vol->mount(opts.read_only);
    if (!m) {
      print_fs_error("mount failed", m.error());
      return std::unexpected(exit_code_for(m.error()));
    }

    if (!opts.skip_pool_uuid_check && s.m_state->disk.device_count() > 1) {
      const orbis::Uuid primary_uuid = s.m_state->vol->superblock().uuid;
      for (std::uint16_t dev_id = 1; dev_id < s.m_state->disk.device_count(); ++dev_id) {
        orbis::SuperBlock sec_sb{};
        if (read_sb_at_lba0(s.m_state->disk, dev_id, sec_sb) && sec_sb.uuid != primary_uuid) {
          print_err("orbis: secondary device UUID mismatch\n");
          return std::unexpected(ExitCode::Corrupt);
        }
      }
    }

    if (s.m_state->vol->is_encrypted()) {
      const bool have_key_source = opts.key_file.has_value() || opts.key_fd.has_value();
      if (have_key_source) {
        auto key = load_key(opts.key_file, opts.key_fd, "Passphrase/key: ");
        if (!key) {
          return std::unexpected(key.error());
        }

        auto u = s.m_state->vol->unlock_volume(key->key);
        if (!u) {
          print_fs_error("unlock failed", u.error());
          return std::unexpected(exit_code_for(u.error()));
        }
      } else if (!opts.allow_locked) {
        if (!opts.prompt_if_encrypted) {
          print_err("orbis: volume is encrypted (pass --key-file or --key-fd)\n");
          return std::unexpected(ExitCode::Locked);
        }

        auto key = load_key(std::nullopt, std::nullopt, "Volume key (hex or 32 bytes): ");
        if (!key) {
          return std::unexpected(key.error());
        }

        auto u = s.m_state->vol->unlock_volume(key->key);
        if (!u) {
          print_fs_error("unlock failed", u.error());
          return std::unexpected(exit_code_for(u.error()));
        }
      }
    }

    return s;
  }

  [[nodiscard]] ExitCode finish() noexcept {
    if (m_synced || !m_state || !m_state->vol || !m_state->vol->is_mounted() || m_read_only ||
        m_state->vol->is_read_only()) {
      return ExitCode::Ok;
    }

    if (auto r = m_state->vol->sync(); !r) {
      print_fs_error("sync failed", r.error());
      return exit_code_for(r.error());
    }

    if (auto r = m_state->disk.flush(); !r) {
      print_fs_error("flush failed", r.error());
      return exit_code_for(r.error());
    }

    m_synced = true;
    return ExitCode::Ok;
  }
};

[[nodiscard]] inline orbis::Result<std::uint64_t> resolve_orbis_path(
    CliVolume& vol, std::string_view raw_path, std::uint32_t snap_id = 0) noexcept {
  if (raw_path.empty() || raw_path == "/") {
    return orbis::ROOT_INODE_ID;
  }

  std::uint64_t cur = orbis::ROOT_INODE_ID;
  std::size_t pos = 0;
  while (pos < raw_path.size()) {
    while (pos < raw_path.size() && raw_path[pos] == '/') {
      ++pos;
    }

    if (pos >= raw_path.size()) {
      break;
    }

    const std::size_t end = raw_path.find('/', pos);
    const std::string_view part =
        end == std::string_view::npos ? raw_path.substr(pos) : raw_path.substr(pos, end - pos);
    pos = end == std::string_view::npos ? raw_path.size() : end + 1;

    if (part == ".") {
      continue;
    }

    if (part == "..") {
      return std::unexpected(orbis::FsError::InvalidArgument);
    }

    auto next = snap_id == 0 ? vol.lookup(cur, part) : vol.lookup_in_snapshot(snap_id, cur, part);
    if (!next) {
      return std::unexpected(next.error());
    }

    cur = *next;
  }

  return cur;
}

struct ParentName {
  std::uint64_t parent_ino{orbis::ROOT_INODE_ID};
  std::string_view name{};
};

[[nodiscard]] inline orbis::Result<ParentName> resolve_parent_and_name(
    CliVolume& vol, std::string_view raw_path) noexcept {
  while (raw_path.size() > 1 && raw_path.back() == '/') {
    raw_path.remove_suffix(1);
  }

  if (raw_path.empty() || raw_path == "/") {
    return std::unexpected(orbis::FsError::InvalidArgument);
  }

  const std::size_t slash = raw_path.rfind('/');
  const std::string_view parent_path =
      slash == std::string_view::npos ? std::string_view{"/"} : raw_path.substr(0, slash);
  const std::string_view name =
      slash == std::string_view::npos ? raw_path : raw_path.substr(slash + 1);
  if (name.empty() || name == "." || name == "..") {
    return std::unexpected(orbis::FsError::InvalidArgument);
  }

  auto parent = resolve_orbis_path(vol, parent_path.empty() ? "/" : parent_path, 0);
  if (!parent) {
    return std::unexpected(parent.error());
  }

  return ParentName{*parent, name};
}

[[nodiscard]] inline orbis::Result<std::uint64_t> resolve_path_or_ino(
    CliVolume& vol, std::string_view target) noexcept {
  if (auto ino = erebus::cli::parse_u64(target); ino) {
    return *ino;
  }

  return resolve_orbis_path(vol, target, 0);
}

[[nodiscard]] inline orbis::Result<std::uint32_t> resolve_snapshot_id(
    CliVolume& vol, std::string_view id_or_name) noexcept {
  if (auto num = erebus::cli::parse_u64(id_or_name);
      num && *num > 0 && *num <= std::numeric_limits<std::uint32_t>::max()) {
    const auto sid = static_cast<std::uint32_t>(*num);
    if (auto st = vol.stat_snapshot(sid); st) {
      return sid;
    }
  }

  std::optional<std::uint32_t> found{};
  auto r = vol.list_snapshots([&](const orbis::SnapshotView& sv) noexcept {
    if (sv.name == id_or_name) {
      found = sv.snap_id;
    }

    return !found.has_value();
  });
  if (!r) {
    return std::unexpected(r.error());
  }

  if (!found) {
    return std::unexpected(orbis::FsError::NotFound);
  }

  return *found;
}

[[nodiscard]] inline std::expected<std::optional<int>, ExitCode> parse_fd_opt(
    std::optional<std::string_view> raw) noexcept {
  if (!raw) {
    return std::optional<int>{};
  }

  auto v = erebus::cli::parse_u64(*raw);
  if (!v || *v > static_cast<std::uint64_t>(std::numeric_limits<int>::max())) {
    print_err("orbis: invalid file descriptor\n");
    return std::unexpected(ExitCode::Error);
  }

  return std::optional<int>{static_cast<int>(*v)};
}

[[nodiscard]] inline std::expected<std::uint64_t, ExitCode> parse_size_or_fail(
    std::string_view s) noexcept {
  auto v = erebus::cli::parse_size_bytes(s);
  if (!v) {
    print_cli_error(v.error());
    return std::unexpected(ExitCode::Error);
  }

  return *v;
}

[[nodiscard]] inline std::expected<std::uint64_t, ExitCode> parse_u64_or_fail(
    std::string_view s) noexcept {
  auto v = erebus::cli::parse_u64(s);
  if (!v) {
    print_cli_error(v.error());
    return std::unexpected(ExitCode::Error);
  }

  return *v;
}
}  // namespace orbis_cli
