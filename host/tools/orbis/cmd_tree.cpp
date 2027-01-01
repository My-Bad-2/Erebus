module;

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>

module erebus.orbis_cli.commands;

import std;
import erebus.cli;
import erebus.host.file_disk;
import erebus.orbis;
import erebus.orbis_cli.session;

namespace orbis_cli {
namespace {
using erebus::cli::FlagKind;
using erebus::cli::FlagSpec;

constexpr std::size_t kIoChunkBytes = 64 * 1024;

[[nodiscard]] bool is_safe_entry_name(std::string_view name) noexcept {
  if (name.empty() || name == "." || name == "..") {
    return false;
  }

  for (char c : name) {
    if (c == '/' || c == '\0') {
      return false;
    }
  }

  return true;
}

// Reject absolute symlink targets and relative targets whose normalized depth escapes <host-dir>.
[[nodiscard]] bool is_safe_symlink_target(std::string_view target,
                                          std::size_t parent_depth) noexcept {
  if (target.empty() || target.starts_with('/')) {
    return false;
  }

  if (target.find('\0') != std::string_view::npos) {
    return false;
  }

  std::int64_t depth = static_cast<std::int64_t>(parent_depth);
  std::size_t pos = 0;
  while (pos < target.size()) {
    while (pos < target.size() && target[pos] == '/') {
      ++pos;
    }

    if (pos >= target.size()) {
      break;
    }

    const std::size_t end = target.find('/', pos);
    const std::string_view seg =
        end == std::string_view::npos ? target.substr(pos) : target.substr(pos, end - pos);
    pos = end == std::string_view::npos ? target.size() : end + 1;

    if (seg == ".") {
      continue;
    }

    if (seg == "..") {
      --depth;
      if (depth < 0) {
        return false;
      }

      continue;
    }

    ++depth;
  }

  return true;
}

[[nodiscard]] bool write_all_raw(int fd, const std::byte* data, std::size_t len) noexcept {
  std::size_t done = 0;
  while (done < len) {
    const ssize_t n = ::write(fd, data + done, len - done);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }

      return false;
    }

    if (n == 0) {
      return false;
    }

    done += static_cast<std::size_t>(n);
  }

  return true;
}

[[nodiscard]] bool ensure_host_dir(std::string_view path) noexcept {
  if (path.empty()) {
    return false;
  }

  std::string cur{};
  cur.reserve(path.size());
  std::size_t pos = 0;
  if (path.starts_with('/')) {
    cur.push_back('/');
    pos = 1;
  }
  while (pos < path.size()) {
    const std::size_t end = path.find('/', pos);
    const std::string_view part =
        end == std::string_view::npos ? path.substr(pos) : path.substr(pos, end - pos);
    pos = end == std::string_view::npos ? path.size() : end + 1;
    if (part.empty() || part == ".") {
      continue;
    }

    if (!cur.empty() && cur.back() != '/') {
      cur.push_back('/');
    }

    cur.append(part);
    if (::mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) {
      return false;
    }
  }

  return true;
}

[[nodiscard]] ExitCode extract_single_file(CliVolume& vol, std::uint64_t ino,
                                           std::uint64_t file_size, std::uint32_t perms,
                                           int parent_fd, const std::string& name,
                                           std::uint32_t snap_id) noexcept {
  int fd = ::openat(parent_fd, name.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC,
                    static_cast<mode_t>(perms & 07777u));
  if (fd < 0) {
    print_err("orbis: extract openat failed: ");
    print_err(name);
    print_err(": ");
    print_err(std::strerror(errno));
    print_err("\n");
    return ExitCode::Error;
  }

  std::vector<std::byte> buf(kIoChunkBytes);
  std::uint64_t off = 0;
  ExitCode rc = ExitCode::Ok;
  while (off < file_size) {
    const std::size_t want =
        static_cast<std::size_t>(std::min<std::uint64_t>(file_size - off, buf.size()));
    auto n = snap_id == 0 ? vol.read(ino, off, std::span{buf}.first(want))
                          : vol.read_in_snapshot(snap_id, ino, off, std::span{buf}.first(want));
    if (!n) {
      print_fs_error("extract read failed", n.error());
      rc = exit_code_for(n.error());
      break;
    }

    if (*n == 0) {
      break;
    }

    if (!write_all_raw(fd, buf.data(), *n)) {
      print_err("orbis: extract write failed\n");
      rc = ExitCode::Error;
      break;
    }

    off += *n;
  }

  (void)::fchmod(fd, static_cast<mode_t>(perms & 07777u));
  ::close(fd);
  return rc;
}

[[nodiscard]] ExitCode import_single_file(CliVolume& vol, int host_fd, std::uint64_t dst_dir,
                                          std::string_view name, std::uint32_t perms) noexcept {
  auto existing = vol.lookup(dst_dir, name);
  std::uint64_t ino = 0;
  if (existing) {
    ino = *existing;
    if (auto tr = vol.truncate(ino, 0); !tr) {
      print_fs_error("import truncate failed", tr.error());
      return exit_code_for(tr.error());
    }
  } else {
    auto cr = vol.create_file(dst_dir, name, perms & 07777u);
    if (!cr) {
      print_fs_error("import create_file failed", cr.error());
      return exit_code_for(cr.error());
    }

    ino = *cr;
  }

  std::vector<std::byte> buf(kIoChunkBytes);
  std::uint64_t off = 0;
  while (true) {
    const ssize_t n = ::read(host_fd, buf.data(), buf.size());
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }

      print_err("orbis: import read failed: ");
      print_err(std::strerror(errno));
      print_err("\n");
      return ExitCode::Error;
    }

    if (n == 0) {
      break;
    }

    std::size_t written = 0;
    while (written < static_cast<std::size_t>(n)) {
      auto wr = vol.write(
          ino, off + written,
          std::span<const std::byte>{buf.data() + written, static_cast<std::size_t>(n) - written});
      if (!wr) {
        print_fs_error("import write failed", wr.error());
        return exit_code_for(wr.error());
      }

      if (*wr == 0) {
        return ExitCode::NoSpace;
      }

      written += *wr;
    }

    off += static_cast<std::uint64_t>(n);
  }

  if (auto ch = vol.chmod(ino, perms & 07777u); !ch) {
    print_fs_error("import chmod failed", ch.error());
    return exit_code_for(ch.error());
  }

  return ExitCode::Ok;
}

[[nodiscard]] std::string_view basename_sv(std::string_view p) noexcept {
  while (p.size() > 1 && p.back() == '/') p.remove_suffix(1);
  const std::size_t s = p.rfind('/');
  return s == std::string_view::npos ? p : p.substr(s + 1);
}

struct TreeOpts {
  std::vector<host::FileDeviceSpec> devs{};
  std::string_view path{"/"};
  std::vector<std::string_view> rest{};
  std::optional<std::string_view> key_file{};
  std::optional<int> key_fd{};
  bool json{false};
};

// Parse either `img:/path` or `img [/path]` plus --dev, --offset, --size, --key-file, --key-fd.
[[nodiscard]] std::expected<TreeOpts, ExitCode> resolve_img_and_path(
    const std::vector<std::string_view>& pos, const std::vector<std::string_view>& extra_devs,
    std::optional<std::string_view> off_s, std::optional<std::string_view> sz_s,
    std::optional<std::string_view> kf, std::optional<std::string_view> kfd_s, bool ro, bool json,
    bool path_required) noexcept {
  if (pos.empty()) {
    print_err("orbis: missing image path\n");
    return std::unexpected(ExitCode::Error);
  }

  std::uint64_t off = 0, sz = 0;
  if (off_s) {
    auto v = parse_size_or_fail(*off_s);
    if (!v) {
      return std::unexpected(v.error());
    }

    off = *v;
  }

  if (sz_s) {
    auto v = parse_size_or_fail(*sz_s);
    if (!v) {
      return std::unexpected(v.error());
    }

    sz = *v;
  }

  auto kfd = parse_fd_opt(kfd_s);
  if (!kfd) {
    return std::unexpected(kfd.error());
  }

  TreeOpts out{};
  out.key_file = kf;
  out.key_fd = *kfd;
  out.json = json;

  const ImgPath ip = split_img_path(pos[0]);
  out.devs.push_back({ip.image, ro, off, sz});
  for (std::string_view d : extra_devs) {
    out.devs.push_back({d, ro, 0, 0});
  }

  if (ip.has_path) {
    out.path = ip.path.empty() ? "/" : ip.path;
    for (std::size_t i = 1; i < pos.size(); ++i) out.rest.push_back(pos[i]);
  } else if (pos.size() >= 2) {
    out.path = pos[1];
    for (std::size_t i = 2; i < pos.size(); ++i) out.rest.push_back(pos[i]);
  } else if (path_required) {
    print_err("orbis: missing path inside image\n");
    return std::unexpected(ExitCode::Error);
  } else {
    out.path = "/";
  }

  return out;
}

[[nodiscard]] ExitCode copy_file_data(CliVolume& vol, std::uint64_t src_ino, std::uint64_t dst_ino,
                                      std::uint64_t size) noexcept {
  if (auto tr = vol.truncate(dst_ino, 0); !tr) {
    return exit_code_for(tr.error());
  }

  std::vector<std::byte> buf(kIoChunkBytes);
  std::uint64_t off = 0;
  while (off < size) {
    const std::size_t want =
        static_cast<std::size_t>(std::min<std::uint64_t>(size - off, buf.size()));
    auto rd = vol.read(src_ino, off, std::span{buf}.first(want));
    if (!rd) {
      print_fs_error("copy read failed", rd.error());
      return exit_code_for(rd.error());
    }

    if (*rd == 0) {
      break;
    }

    std::size_t written = 0;
    while (written < *rd) {
      auto wr = vol.write(dst_ino, off + written,
                          std::span<const std::byte>{buf.data() + written, *rd - written});
      if (!wr) {
        print_fs_error("copy write failed", wr.error());
        return exit_code_for(wr.error());
      }

      written += *wr;
    }

    off += *rd;
  }

  return ExitCode::Ok;
}
}  // namespace

ExitCode import_host_tree(CliVolume& vol, std::string_view host_path, std::uint64_t dst_dir_ino,
                          std::string_view dst_name_override) noexcept {
  std::string root_path{host_path};
  struct stat root_st{};
  if (::lstat(root_path.c_str(), &root_st) != 0) {
    print_err("orbis: lstat failed: ");
    print_err(host_path);
    print_err(": ");
    print_err(std::strerror(errno));
    print_err("\n");
    return ExitCode::Error;
  }

  struct WorkItem {
    std::string host_path{};
    std::uint64_t orbis_dir{0};
  };
  std::vector<WorkItem> stack{};

  if (S_ISREG(root_st.st_mode)) {
    std::string_view name = dst_name_override.empty() ? basename_sv(host_path) : dst_name_override;
    int fd = ::open(root_path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
      print_err("orbis: open failed: ");
      print_err(host_path);
      print_err("\n");
      return ExitCode::Error;
    }

    ExitCode ec =
        import_single_file(vol, fd, dst_dir_ino, name, static_cast<std::uint32_t>(root_st.st_mode));
    ::close(fd);
    return ec;
  }

  if (S_ISLNK(root_st.st_mode)) {
    std::string_view name = dst_name_override.empty() ? basename_sv(host_path) : dst_name_override;
    std::vector<char> target(
        std::max<std::size_t>(4096, static_cast<std::size_t>(root_st.st_size) + 1));
    const ssize_t n = ::readlink(root_path.c_str(), target.data(), target.size());
    if (n < 0) {
      print_err("orbis: readlink failed\n");
      return ExitCode::Error;
    }

    auto sl = vol.symlink(dst_dir_ino, name,
                          std::string_view{target.data(), static_cast<std::size_t>(n)});
    if (!sl) {
      print_fs_error("symlink failed", sl.error());
      return exit_code_for(sl.error());
    }

    return ExitCode::Ok;
  }

  if (!S_ISDIR(root_st.st_mode)) {
    print_err("orbis: unsupported host file type: ");
    print_err(host_path);
    print_err("\n");
    return ExitCode::Error;
  }

  std::uint64_t target_root_dir = dst_dir_ino;
  if (dst_name_override != ".") {
    std::string_view name = dst_name_override.empty() ? basename_sv(host_path) : dst_name_override;
    auto existing = vol.lookup(dst_dir_ino, name);
    if (existing) {
      target_root_dir = *existing;
    } else {
      auto mk = vol.mkdir(dst_dir_ino, name, static_cast<std::uint32_t>(root_st.st_mode) & 07777u);
      if (!mk) {
        print_fs_error("mkdir failed", mk.error());
        return exit_code_for(mk.error());
      }

      target_root_dir = *mk;
    }
  }

  stack.push_back({std::move(root_path), target_root_dir});
  while (!stack.empty()) {
    WorkItem cur = std::move(stack.back());
    stack.pop_back();

    DIR* dir = ::opendir(cur.host_path.c_str());
    if (dir == nullptr) {
      print_err("orbis: opendir failed: ");
      print_err(cur.host_path);
      print_err("\n");
      return ExitCode::Error;
    }

    while (const struct dirent* ent = ::readdir(dir)) {
      const std::string_view name{ent->d_name};
      if (name == "." || name == "..") {
        continue;
      }

      std::string child_host = cur.host_path;
      if (!child_host.empty() && child_host.back() != '/') {
        child_host.push_back('/');
      }

      child_host.append(name);

      struct stat st{};
      if (::lstat(child_host.c_str(), &st) != 0) {
        ::closedir(dir);
        print_err("orbis: lstat failed: ");
        print_err(child_host);
        print_err("\n");
        return ExitCode::Error;
      }

      if (S_ISDIR(st.st_mode)) {
        auto ex = vol.lookup(cur.orbis_dir, name);
        std::uint64_t child_ino = 0;
        if (ex) {
          child_ino = *ex;
        } else {
          auto mk = vol.mkdir(cur.orbis_dir, name, static_cast<std::uint32_t>(st.st_mode) & 07777u);
          if (!mk) {
            ::closedir(dir);
            print_fs_error("import mkdir failed", mk.error());
            return exit_code_for(mk.error());
          }

          child_ino = *mk;
        }

        stack.push_back({std::move(child_host), child_ino});
      } else if (S_ISREG(st.st_mode)) {
        int fd = ::open(child_host.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) {
          ::closedir(dir);
          print_err("orbis: open failed: ");
          print_err(child_host);
          print_err("\n");
          return ExitCode::Error;
        }

        ExitCode ec = import_single_file(vol, fd, cur.orbis_dir, name,
                                         static_cast<std::uint32_t>(st.st_mode));
        ::close(fd);
        if (ec != ExitCode::Ok) {
          ::closedir(dir);
          return ec;
        }
      } else if (S_ISLNK(st.st_mode)) {
        std::vector<char> target(
            std::max<std::size_t>(4096, static_cast<std::size_t>(st.st_size) + 1));
        const ssize_t n = ::readlink(child_host.c_str(), target.data(), target.size());
        if (n < 0) {
          ::closedir(dir);
          print_err("orbis: readlink failed\n");
          return ExitCode::Error;
        }

        (void)vol.unlink(cur.orbis_dir, name);
        auto sl = vol.symlink(cur.orbis_dir, name,
                              std::string_view{target.data(), static_cast<std::size_t>(n)});
        if (!sl) {
          ::closedir(dir);
          print_fs_error("import symlink failed", sl.error());
          return exit_code_for(sl.error());
        }
      }
    }

    ::closedir(dir);
  }

  return ExitCode::Ok;
}

ExitCode extract_orbis_tree(CliVolume& vol, std::uint64_t src_ino, std::string_view host_dir,
                            std::uint32_t snap_id) noexcept {
  auto root_st = snap_id == 0 ? vol.stat(src_ino) : vol.stat_in_snapshot(snap_id, src_ino);
  if (!root_st) {
    print_fs_error("stat failed", root_st.error());
    return exit_code_for(root_st.error());
  }

  if (!ensure_host_dir(host_dir)) {
    print_err("orbis: failed to create destination directory: ");
    print_err(host_dir);
    print_err("\n");
    return ExitCode::Error;
  }

  std::string hd{host_dir};
  int root_fd = ::open(hd.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (root_fd < 0) {
    print_err("orbis: failed to open destination directory\n");
    return ExitCode::Error;
  }

  struct FdGuard {
    int fd;
    ~FdGuard() noexcept {
      if (fd >= 0) {
        ::close(fd);
      }
    }
  } root_guard{root_fd};

  if (root_st->is_reg()) {
    return extract_single_file(vol, src_ino, root_st->size, root_st->mode, root_fd, "file",
                               snap_id);
  }

  if (!root_st->is_dir()) {
    print_err("orbis: extract source must be a file or directory\n");
    return ExitCode::Error;
  }

  struct Frame {
    std::uint64_t ino{0};
    int dir_fd{-1};
    std::size_t depth{0};
  };
  std::vector<Frame> stack{};
  stack.push_back({src_ino, root_fd, 0});

  ExitCode rc = ExitCode::Ok;
  while (!stack.empty() && rc == ExitCode::Ok) {
    Frame cur = stack.back();
    stack.pop_back();

    struct Entry {
      std::uint64_t ino{0};
      orbis::FileType type{orbis::FileType::Unknown};
      std::string name{};
    };
    std::vector<Entry> entries{};
    auto rd = snap_id == 0
                  ? vol.readdir(cur.ino, 0,
                                [&](const orbis::DirEntryView& e) noexcept {
                                  entries.push_back({e.ino, e.file_type, std::string{e.name}});
                                  return true;
                                })
                  : vol.readdir_in_snapshot(
                        snap_id, cur.ino, 0, [&](const orbis::DirEntryView& e) noexcept {
                          entries.push_back({e.ino, e.file_type, std::string{e.name}});
                          return true;
                        });
    if (!rd) {
      print_fs_error("readdir failed", rd.error());
      rc = exit_code_for(rd.error());
    }

    for (const auto& e : entries) {
      if (rc != ExitCode::Ok) {
        break;
      }

      if (!is_safe_entry_name(e.name)) {
        print_err("orbis: unsafe entry name rejected during extract: ");
        print_err(e.name);
        print_err("\n");
        rc = ExitCode::Corrupt;
        break;
      }

      auto st = snap_id == 0 ? vol.stat(e.ino) : vol.stat_in_snapshot(snap_id, e.ino);
      if (!st) {
        print_fs_error("stat failed", st.error());
        rc = exit_code_for(st.error());
        break;
      }

      if (st->is_dir()) {
        if (::mkdirat(cur.dir_fd, e.name.c_str(), static_cast<mode_t>(st->mode & 07777u)) != 0 &&
            errno != EEXIST) {
          print_err("orbis: mkdirat failed: ");
          print_err(e.name);
          print_err("\n");
          rc = ExitCode::Error;
          break;
        }

        int child_fd =
            ::openat(cur.dir_fd, e.name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (child_fd < 0) {
          print_err("orbis: openat directory failed (possible symlink race): ");
          print_err(e.name);
          print_err("\n");
          rc = ExitCode::Error;
          break;
        }

        stack.push_back({e.ino, child_fd, cur.depth + 1});
      } else if (st->is_reg()) {
        rc = extract_single_file(vol, e.ino, st->size, st->mode, cur.dir_fd, e.name, snap_id);
      } else if (st->is_symlink()) {
        std::vector<char> target(
            std::max<std::size_t>(4096, static_cast<std::size_t>(st->size) + 1));
        auto n = snap_id == 0 ? vol.readlink(e.ino, target)
                              : vol.readlink_in_snapshot(snap_id, e.ino, target);
        if (!n) {
          print_fs_error("readlink failed", n.error());
          rc = exit_code_for(n.error());
          break;
        }

        std::string_view tview{target.data(), *n};
        if (!is_safe_symlink_target(tview, cur.depth)) {
          print_err("orbis: unsafe symlink target rejected: ");
          print_err(tview);
          print_err("\n");
          rc = ExitCode::Error;
          break;
        }

        std::string tstr{tview};
        (void)::unlinkat(cur.dir_fd, e.name.c_str(), 0);
        if (::symlinkat(tstr.c_str(), cur.dir_fd, e.name.c_str()) != 0) {
          print_err("orbis: symlinkat failed: ");
          print_err(e.name);
          print_err("\n");
          rc = ExitCode::Error;
          break;
        }
      }
    }

    if (cur.dir_fd != root_fd) {
      ::close(cur.dir_fd);
    }
  }

  // Drain any remaining child fds on error.
  for (const auto& f : stack) {
    if (f.dir_fd != root_fd && f.dir_fd >= 0) {
      ::close(f.dir_fd);
    }
  }

  return rc;
}

ExitCode cmd_ls(CmdArgs args) noexcept {
  static constexpr FlagSpec kFlags[] = {
      {"dev", 'd', FlagKind::RepeatValue, "PATH", "Additional pool device"},
      {"long", 'l', FlagKind::Bool, "", "Long format"},
      {"recursive", 'r', FlagKind::Bool, "", "Recurse into subdirectories"},
      {"offset", 'o', FlagKind::Value, "BYTES", "Partition byte offset"},
      {"size", 's', FlagKind::Value, "BYTES", "Partition byte length"},
      {"key-file", '\0', FlagKind::Value, "PATH", "KEK file"},
      {"key-fd", '\0', FlagKind::Value, "FD", "KEK fd"},
      {"json", '\0', FlagKind::Bool, "", "Emit JSON output"},
  };

  std::vector<std::string_view> pos{}, extra_devs{};
  std::optional<std::string_view> off_s{}, sz_s{}, kf{}, kfd_s{};
  bool long_fmt = false, recursive = false, json = false;

  auto parsed = erebus::cli::parse_args(
      args, kFlags,
      [&](const FlagSpec& spec, std::string_view val) noexcept {
        if (spec.long_name == "dev") {
          extra_devs.push_back(val);
        } else if (spec.long_name == "long") {
          long_fmt = true;
        } else if (spec.long_name == "recursive") {
          recursive = true;
        } else if (spec.long_name == "offset") {
          off_s = val;
        } else if (spec.long_name == "size") {
          sz_s = val;
        } else if (spec.long_name == "key-file") {
          kf = val;
        } else if (spec.long_name == "key-fd") {
          kfd_s = val;
        } else if (spec.long_name == "json") {
          json = true;
        }
      },
      [&](std::string_view p) noexcept { pos.push_back(p); });

  if (!parsed) {
    if (parsed.error().kind == erebus::cli::CliErrorKind::Help) {
      print_help("orbis ls [-l] [-r] <img[:/path]> [options]", "List directory entries.", kFlags);
      return ExitCode::Ok;
    }

    print_cli_error(parsed.error());
    return ExitCode::Error;
  }

  auto opts = resolve_img_and_path(pos, extra_devs, off_s, sz_s, kf, kfd_s, true, json, false);
  if (!opts) {
    return opts.error();
  }

  auto sess = Session::open({opts->devs, true, opts->key_file, opts->key_fd, json, false, true});
  if (!sess) {
    return sess.error();
  }

  auto root_ino = resolve_orbis_path(sess->vol(), opts->path);
  if (!root_ino) {
    print_fs_error("ls lookup failed", root_ino.error());
    return exit_code_for(root_ino.error());
  }

  auto root_st = sess->vol().stat(*root_ino);
  if (!root_st) {
    print_fs_error("ls stat failed", root_st.error());
    return exit_code_for(root_st.error());
  }

  struct Item {
    std::uint64_t ino{0};
    std::string path{};
  };
  std::vector<Item> stack{};
  stack.push_back({*root_ino, std::string{opts->path}});

  JsonWriter jw{};
  if (json) {
    jw.begin_array();
  }

  while (!stack.empty()) {
    Item cur = std::move(stack.back());
    stack.pop_back();

    struct Rec {
      std::uint64_t ino{0};
      orbis::FileType ft{orbis::FileType::Unknown};
      std::string name{};
    };
    std::vector<Rec> recs{};
    auto st = sess->vol().stat(cur.ino);
    if (!st) {
      print_fs_error("ls stat failed", st.error());
      return exit_code_for(st.error());
    }

    if (st->is_dir()) {
      auto rd = sess->vol().readdir(cur.ino, 0, [&](const orbis::DirEntryView& e) noexcept {
        recs.push_back({e.ino, e.file_type, std::string{e.name}});
        return true;
      });
      if (!rd) {
        print_fs_error("readdir failed", rd.error());
        return exit_code_for(rd.error());
      }
    } else {
      recs.push_back({cur.ino,
                      st->is_symlink() ? orbis::FileType::Symlink : orbis::FileType::Regular,
                      cur.path});
    }

    std::vector<Item> subdirs{};
    for (const auto& r : recs) {
      auto est = sess->vol().stat(r.ino);
      if (!est) {
        print_fs_error("stat failed", est.error());
        return exit_code_for(est.error());
      }

      std::string full = cur.path;
      if (st->is_dir()) {
        if (full.empty() || full.back() != '/') {
          full.push_back('/');
        }

        full.append(r.name);
      }

      if (json) {
        jw.begin_object();
        jw.field_u64("ino", r.ino);
        jw.field_str("name", r.name);
        jw.field_str("path", full);
        jw.field_str("type", file_type_name(r.ft));
        jw.field_u64("mode", est->mode);
        jw.field_u64("size", est->size);
        jw.field_u64("nlink", est->nlink);
        jw.field_u64("uid", est->uid);
        jw.field_u64("gid", est->gid);
        jw.end_object();
      } else if (long_fmt) {
        char line[256]{};
        std::snprintf(
            line, sizeof(line), "%s %3u %5u %5u %10llu %6llu %s\n", format_mode(est->mode).c_str(),
            est->nlink, est->uid, est->gid, static_cast<unsigned long long>(est->size),
            static_cast<unsigned long long>(r.ino), recursive ? full.c_str() : r.name.c_str());
        print_out(line);
      } else {
        print_out(recursive ? full : r.name);
        print_out("\n");
      }

      if (recursive && est->is_dir()) {
        subdirs.push_back({r.ino, std::move(full)});
      }
    }

    for (auto it = subdirs.rbegin(); it != subdirs.rend(); ++it) {
      stack.push_back(std::move(*it));
    }
  }

  if (json) {
    jw.end_array();
    jw.print();
  }

  return ExitCode::Ok;
}

ExitCode cmd_stat(CmdArgs args) noexcept {
  static constexpr FlagSpec kFlags[] = {
      {"dev", 'd', FlagKind::RepeatValue, "PATH", "Additional pool device"},
      {"offset", 'o', FlagKind::Value, "BYTES", "Partition byte offset"},
      {"size", 's', FlagKind::Value, "BYTES", "Partition byte length"},
      {"key-file", '\0', FlagKind::Value, "PATH", "KEK file"},
      {"key-fd", '\0', FlagKind::Value, "FD", "KEK fd"},
      {"json", '\0', FlagKind::Bool, "", "Emit JSON output"},
  };

  std::vector<std::string_view> pos{}, extra_devs{};
  std::optional<std::string_view> off_s{}, sz_s{}, kf{}, kfd_s{};
  bool json = false;
  auto parsed = erebus::cli::parse_args(
      args, kFlags,
      [&](const FlagSpec& spec, std::string_view val) noexcept {
        if (spec.long_name == "dev") {
          extra_devs.push_back(val);
        } else if (spec.long_name == "offset") {
          off_s = val;
        } else if (spec.long_name == "size") {
          sz_s = val;
        } else if (spec.long_name == "key-file") {
          kf = val;
        } else if (spec.long_name == "key-fd") {
          kfd_s = val;
        } else if (spec.long_name == "json") {
          json = true;
        }
      },
      [&](std::string_view p) noexcept { pos.push_back(p); });
  if (!parsed) {
    if (parsed.error().kind == erebus::cli::CliErrorKind::Help) {
      print_help("orbis stat <img:/path> [options]", "Show inode metadata.", kFlags);
      return ExitCode::Ok;
    }

    print_cli_error(parsed.error());
    return ExitCode::Error;
  }

  auto opts = resolve_img_and_path(pos, extra_devs, off_s, sz_s, kf, kfd_s, true, json, false);
  if (!opts) {
    return opts.error();
  }

  auto sess = Session::open({opts->devs, true, opts->key_file, opts->key_fd, json, false, true});
  if (!sess) {
    return sess.error();
  }

  auto ino = resolve_orbis_path(sess->vol(), opts->path);
  if (!ino) {
    print_fs_error("stat lookup failed", ino.error());
    return exit_code_for(ino.error());
  }

  auto st = sess->vol().stat(*ino);
  if (!st) {
    print_fs_error("stat failed", st.error());
    return exit_code_for(st.error());
  }

  const auto ec = sess->vol().extent_count(*ino);
  const std::string_view kind =
      st->is_dir() ? "dir" : (st->is_symlink() ? "symlink" : (st->is_reg() ? "file" : "unknown"));

  if (json) {
    JsonWriter jw{};
    jw.begin_object();
    jw.field_u64("ino", *ino);
    jw.field_str("type", kind);
    jw.field_u64("mode", st->mode);
    jw.field_str("mode_str", format_mode(st->mode));
    jw.field_u64("nlink", st->nlink);
    jw.field_u64("uid", st->uid);
    jw.field_u64("gid", st->gid);
    jw.field_u64("size", st->size);
    jw.field_u64("blocks", st->blocks);
    jw.field_u64("flags", std::to_underlying(st->flags));
    jw.field_bool("immutable", st->is_immutable());
    jw.field_bool("fsverity", erebus::has_flag(st->flags, orbis::InodeFlags::FsVerity));
    jw.field_u64("extents", ec ? *ec : 0);
    jw.field_u64("atime_ns", st->atime_ns);
    jw.field_u64("mtime_ns", st->mtime_ns);
    jw.field_u64("ctime_ns", st->ctime_ns);
    jw.field_u64("crtime_ns", st->crtime_ns);
    jw.end_object();
    jw.print();
  } else {
    char buf[512]{};
    std::snprintf(buf, sizeof(buf),
                  "Inode:   %llu (%.*s)\n"
                  "Mode:    %s (0%o)\n"
                  "Links:   %u\n"
                  "Owner:   %u:%u\n"
                  "Size:    %llu bytes (%llu blocks, %zu extents)\n"
                  "Flags:   %s%s%s\n",
                  static_cast<unsigned long long>(*ino), static_cast<int>(kind.size()), kind.data(),
                  format_mode(st->mode).c_str(), st->mode & 07777u, st->nlink, st->uid, st->gid,
                  static_cast<unsigned long long>(st->size),
                  static_cast<unsigned long long>(st->blocks), ec ? *ec : 0,
                  format_flags_hex(std::to_underlying(st->flags)).c_str(),
                  st->is_immutable() ? " immutable" : "",
                  erebus::has_flag(st->flags, orbis::InodeFlags::FsVerity) ? " fsverity" : "");
    print_out(buf);
  }

  return ExitCode::Ok;
}

ExitCode cmd_cat(CmdArgs args) noexcept {
  static constexpr FlagSpec kFlags[] = {
      {"dev", 'd', FlagKind::RepeatValue, "PATH", "Additional pool device"},
      {"offset", 'o', FlagKind::Value, "BYTES", "Partition byte offset"},
      {"size", 's', FlagKind::Value, "BYTES", "Partition byte length"},
      {"key-file", '\0', FlagKind::Value, "PATH", "KEK file"},
      {"key-fd", '\0', FlagKind::Value, "FD", "KEK fd"},
  };

  std::vector<std::string_view> pos{}, extra_devs{};
  std::optional<std::string_view> off_s{}, sz_s{}, kf{}, kfd_s{};
  auto parsed = erebus::cli::parse_args(
      args, kFlags,
      [&](const FlagSpec& spec, std::string_view val) noexcept {
        if (spec.long_name == "dev") {
          extra_devs.push_back(val);
        } else if (spec.long_name == "offset") {
          off_s = val;
        } else if (spec.long_name == "size") {
          sz_s = val;
        } else if (spec.long_name == "key-file") {
          kf = val;
        } else if (spec.long_name == "key-fd") {
          kfd_s = val;
        }
      },
      [&](std::string_view p) noexcept { pos.push_back(p); });
  if (!parsed) {
    if (parsed.error().kind == erebus::cli::CliErrorKind::Help) {
      print_help("orbis cat <img:/path> [options]", "Stream file contents to stdout.", kFlags);
      return ExitCode::Ok;
    }

    print_cli_error(parsed.error());
    return ExitCode::Error;
  }

  auto opts = resolve_img_and_path(pos, extra_devs, off_s, sz_s, kf, kfd_s, true, false, true);
  if (!opts) {
    return opts.error();
  }

  auto sess = Session::open({opts->devs, true, opts->key_file, opts->key_fd, false, false, true});
  if (!sess) {
    return sess.error();
  }

  auto ino = resolve_orbis_path(sess->vol(), opts->path);
  if (!ino) {
    print_fs_error("cat lookup failed", ino.error());
    return exit_code_for(ino.error());
  }

  auto st = sess->vol().stat(*ino);
  if (!st) {
    print_fs_error("cat stat failed", st.error());
    return exit_code_for(st.error());
  }

  if (!st->is_reg()) {
    print_err("orbis: cat target is not a regular file\n");
    return ExitCode::Error;
  }

  std::vector<std::byte> buf(kIoChunkBytes);
  std::uint64_t off = 0;
  while (off < st->size) {
    const std::size_t want =
        static_cast<std::size_t>(std::min<std::uint64_t>(st->size - off, buf.size()));
    auto n = sess->vol().read(*ino, off, std::span{buf}.first(want));
    if (!n) {
      print_fs_error("cat read failed", n.error());
      return exit_code_for(n.error());
    }

    if (*n == 0) {
      break;
    }

    if (!write_all_raw(STDOUT_FILENO, buf.data(), *n)) {
      return ExitCode::Error;
    }

    off += *n;
  }

  return ExitCode::Ok;
}

ExitCode cmd_readlink(CmdArgs args) noexcept {
  static constexpr FlagSpec kFlags[] = {
      {"dev", 'd', FlagKind::RepeatValue, "PATH", "Additional pool device"},
      {"offset", 'o', FlagKind::Value, "BYTES", "Partition byte offset"},
      {"size", 's', FlagKind::Value, "BYTES", "Partition byte length"},
      {"key-file", '\0', FlagKind::Value, "PATH", "KEK file"},
      {"key-fd", '\0', FlagKind::Value, "FD", "KEK fd"},
  };

  std::vector<std::string_view> pos{}, extra_devs{};
  std::optional<std::string_view> off_s{}, sz_s{}, kf{}, kfd_s{};
  auto parsed = erebus::cli::parse_args(
      args, kFlags,
      [&](const FlagSpec& spec, std::string_view val) noexcept {
        if (spec.long_name == "dev") {
          extra_devs.push_back(val);
        } else if (spec.long_name == "offset") {
          off_s = val;
        } else if (spec.long_name == "size") {
          sz_s = val;
        } else if (spec.long_name == "key-file") {
          kf = val;
        } else if (spec.long_name == "key-fd") {
          kfd_s = val;
        }
      },
      [&](std::string_view p) noexcept { pos.push_back(p); });
  if (!parsed) {
    if (parsed.error().kind == erebus::cli::CliErrorKind::Help) {
      print_help("orbis readlink <img:/path> [options]", "Print symlink target.", kFlags);
      return ExitCode::Ok;
    }

    print_cli_error(parsed.error());
    return ExitCode::Error;
  }

  auto opts = resolve_img_and_path(pos, extra_devs, off_s, sz_s, kf, kfd_s, true, false, true);
  if (!opts) {
    return opts.error();
  }

  auto sess = Session::open({opts->devs, true, opts->key_file, opts->key_fd, false, false, true});
  if (!sess) {
    return sess.error();
  }

  auto ino = resolve_orbis_path(sess->vol(), opts->path);
  if (!ino) {
    print_fs_error("readlink lookup failed", ino.error());
    return exit_code_for(ino.error());
  }

  std::vector<char> buf(4096);
  auto n = sess->vol().readlink(*ino, buf);
  if (!n) {
    print_fs_error("readlink failed", n.error());
    return exit_code_for(n.error());
  }

  print_out(std::string_view{buf.data(), *n});
  print_out("\n");
  return ExitCode::Ok;
}

ExitCode cmd_extract(CmdArgs args) noexcept {
  static constexpr FlagSpec kFlags[] = {
      {"dev", 'd', FlagKind::RepeatValue, "PATH", "Additional pool device"},
      {"offset", 'o', FlagKind::Value, "BYTES", "Partition byte offset"},
      {"size", 's', FlagKind::Value, "BYTES", "Partition byte length"},
      {"key-file", '\0', FlagKind::Value, "PATH", "KEK file"},
      {"key-fd", '\0', FlagKind::Value, "FD", "KEK fd"},
  };

  std::vector<std::string_view> pos{}, extra_devs{};
  std::optional<std::string_view> off_s{}, sz_s{}, kf{}, kfd_s{};
  auto parsed = erebus::cli::parse_args(
      args, kFlags,
      [&](const FlagSpec& spec, std::string_view val) noexcept {
        if (spec.long_name == "dev") {
          extra_devs.push_back(val);
        } else if (spec.long_name == "offset") {
          off_s = val;
        } else if (spec.long_name == "size") {
          sz_s = val;
        } else if (spec.long_name == "key-file") {
          kf = val;
        } else if (spec.long_name == "key-fd") {
          kfd_s = val;
        }
      },
      [&](std::string_view p) noexcept { pos.push_back(p); });
  if (!parsed) {
    if (parsed.error().kind == erebus::cli::CliErrorKind::Help) {
      print_help("orbis extract <img[:/path]> <host-dir> [options]",
                 "Safely extract files/directories from an Orbis image.", kFlags);
      return ExitCode::Ok;
    }

    print_cli_error(parsed.error());
    return ExitCode::Error;
  }

  if (pos.size() < 2) {
    print_err("orbis: extract requires <img[:/path]> <host-dir>\n");
    return ExitCode::Error;
  }

  const std::string_view host_dir = pos.back();
  pos.pop_back();

  auto opts = resolve_img_and_path(pos, extra_devs, off_s, sz_s, kf, kfd_s, true, false, false);
  if (!opts) {
    return opts.error();
  }

  auto sess = Session::open({opts->devs, true, opts->key_file, opts->key_fd, false, false, true});
  if (!sess) {
    return sess.error();
  }

  auto ino = resolve_orbis_path(sess->vol(), opts->path);
  if (!ino) {
    print_fs_error("extract lookup failed", ino.error());
    return exit_code_for(ino.error());
  }

  return extract_orbis_tree(sess->vol(), *ino, host_dir, 0);
}

ExitCode cmd_mkdir(CmdArgs args) noexcept {
  static constexpr FlagSpec kFlags[] = {
      {"dev", 'd', FlagKind::RepeatValue, "PATH", "Additional pool device"},
      {"parents", 'p', FlagKind::Bool, "", "Create parent directories as needed"},
      {"offset", 'o', FlagKind::Value, "BYTES", "Partition byte offset"},
      {"size", 's', FlagKind::Value, "BYTES", "Partition byte length"},
      {"key-file", '\0', FlagKind::Value, "PATH", "KEK file"},
      {"key-fd", '\0', FlagKind::Value, "FD", "KEK fd"},
  };

  std::vector<std::string_view> pos{}, extra_devs{};
  std::optional<std::string_view> off_s{}, sz_s{}, kf{}, kfd_s{};
  bool parents = false;
  auto parsed = erebus::cli::parse_args(
      args, kFlags,
      [&](const FlagSpec& spec, std::string_view val) noexcept {
        if (spec.long_name == "dev") {
          extra_devs.push_back(val);
        } else if (spec.long_name == "parents") {
          parents = true;
        } else if (spec.long_name == "offset") {
          off_s = val;
        } else if (spec.long_name == "size") {
          sz_s = val;
        } else if (spec.long_name == "key-file") {
          kf = val;
        } else if (spec.long_name == "key-fd") {
          kfd_s = val;
        }
      },
      [&](std::string_view p) noexcept { pos.push_back(p); });
  if (!parsed) {
    if (parsed.error().kind == erebus::cli::CliErrorKind::Help) {
      print_help("orbis mkdir [-p] <img:/path> [options]", "Create a directory.", kFlags);
      return ExitCode::Ok;
    }

    print_cli_error(parsed.error());
    return ExitCode::Error;
  }

  auto opts = resolve_img_and_path(pos, extra_devs, off_s, sz_s, kf, kfd_s, false, false, true);
  if (!opts) {
    return opts.error();
  }

  auto sess = Session::open({opts->devs, false, opts->key_file, opts->key_fd, false, false, true});
  if (!sess) {
    return sess.error();
  }

  if (parents) {
    std::uint64_t cur = orbis::ROOT_INODE_ID;
    std::size_t p = 0;
    while (p < opts->path.size()) {
      while (p < opts->path.size() && opts->path[p] == '/') ++p;
      if (p >= opts->path.size()) {
        break;
      }

      const std::size_t end = opts->path.find('/', p);
      const std::string_view seg =
          end == std::string_view::npos ? opts->path.substr(p) : opts->path.substr(p, end - p);
      p = end == std::string_view::npos ? opts->path.size() : end + 1;
      if (seg == ".") {
        continue;
      }

      if (seg == "..") {
        print_err("orbis: '..' not allowed in mkdir path\n");
        return ExitCode::Error;
      }

      auto ex = sess->vol().lookup(cur, seg);
      if (ex) {
        cur = *ex;
      } else {
        auto mk = sess->vol().mkdir(cur, seg);
        if (!mk) {
          print_fs_error("mkdir failed", mk.error());
          return exit_code_for(mk.error());
        }

        cur = *mk;
      }
    }
  } else {
    auto pn = resolve_parent_and_name(sess->vol(), opts->path);
    if (!pn) {
      print_fs_error("mkdir failed", pn.error());
      return exit_code_for(pn.error());
    }

    auto mk = sess->vol().mkdir(pn->parent_ino, pn->name);
    if (!mk) {
      print_fs_error("mkdir failed", mk.error());
      return exit_code_for(mk.error());
    }
  }

  return sess->finish();
}

ExitCode cmd_rm(CmdArgs args) noexcept {
  static constexpr FlagSpec kFlags[] = {
      {"dev", 'd', FlagKind::RepeatValue, "PATH", "Additional pool device"},
      {"recursive", 'r', FlagKind::Bool, "", "Remove directories recursively"},
      {"force", 'f', FlagKind::Bool, "", "Ignore missing target"},
      {"offset", 'o', FlagKind::Value, "BYTES", "Partition byte offset"},
      {"size", 's', FlagKind::Value, "BYTES", "Partition byte length"},
      {"key-file", '\0', FlagKind::Value, "PATH", "KEK file"},
      {"key-fd", '\0', FlagKind::Value, "FD", "KEK fd"},
  };

  std::vector<std::string_view> pos{}, extra_devs{};
  std::optional<std::string_view> off_s{}, sz_s{}, kf{}, kfd_s{};
  bool recursive = false, force = false;
  auto parsed = erebus::cli::parse_args(
      args, kFlags,
      [&](const FlagSpec& spec, std::string_view val) noexcept {
        if (spec.long_name == "dev") {
          extra_devs.push_back(val);
        } else if (spec.long_name == "recursive") {
          recursive = true;
        } else if (spec.long_name == "force") {
          force = true;
        } else if (spec.long_name == "offset") {
          off_s = val;
        } else if (spec.long_name == "size") {
          sz_s = val;
        } else if (spec.long_name == "key-file") {
          kf = val;
        } else if (spec.long_name == "key-fd") {
          kfd_s = val;
        }
      },
      [&](std::string_view p) noexcept { pos.push_back(p); });
  if (!parsed) {
    if (parsed.error().kind == erebus::cli::CliErrorKind::Help) {
      print_help("orbis rm [-r] [-f] <img:/path> [options]", "Remove files or directories.",
                 kFlags);
      return ExitCode::Ok;
    }

    print_cli_error(parsed.error());
    return ExitCode::Error;
  }

  auto opts = resolve_img_and_path(pos, extra_devs, off_s, sz_s, kf, kfd_s, false, false, true);
  if (!opts) {
    return opts.error();
  }

  auto sess = Session::open({opts->devs, false, opts->key_file, opts->key_fd, false, false, true});
  if (!sess) {
    return sess.error();
  }

  auto pn = resolve_parent_and_name(sess->vol(), opts->path);
  if (!pn) {
    if (force && pn.error() == orbis::FsError::NotFound) {
      return ExitCode::Ok;
    }

    print_fs_error("rm failed", pn.error());
    return exit_code_for(pn.error());
  }

  auto target = sess->vol().lookup(pn->parent_ino, pn->name);
  if (!target) {
    if (force && target.error() == orbis::FsError::NotFound) {
      return ExitCode::Ok;
    }

    print_fs_error("rm failed", target.error());
    return exit_code_for(target.error());
  }

  auto st = sess->vol().stat(*target);
  if (!st) {
    print_fs_error("rm stat failed", st.error());
    return exit_code_for(st.error());
  }

  if (!st->is_dir()) {
    if (auto u = sess->vol().unlink(pn->parent_ino, pn->name); !u) {
      print_fs_error("unlink failed", u.error());
      return exit_code_for(u.error());
    }

    return sess->finish();
  }

  if (!recursive) {
    if (auto r = sess->vol().rmdir(pn->parent_ino, pn->name); !r) {
      print_fs_error("rmdir failed", r.error());
      return exit_code_for(r.error());
    }

    return sess->finish();
  }

  struct Frame {
    std::uint64_t parent{0};
    std::uint64_t ino{0};
    std::string name{};
    bool expanded{false};
  };
  std::vector<Frame> stack{};
  stack.push_back({pn->parent_ino, *target, std::string{pn->name}, false});
  while (!stack.empty()) {
    Frame cur = std::move(stack.back());
    stack.pop_back();
    if (!cur.expanded) {
      struct Child {
        std::uint64_t ino{0};
        std::string name{};
      };
      std::vector<Child> children{};
      auto rd = sess->vol().readdir(cur.ino, 0, [&](const orbis::DirEntryView& e) noexcept {
        children.push_back({e.ino, std::string{e.name}});
        return true;
      });
      if (!rd) {
        print_fs_error("rm readdir failed", rd.error());
        return exit_code_for(rd.error());
      }

      const std::uint64_t dir_ino = cur.ino;
      cur.expanded = true;
      stack.push_back(std::move(cur));
      for (auto& ch : children) {
        auto cst = sess->vol().stat(ch.ino);
        if (!cst) {
          print_fs_error("rm stat failed", cst.error());
          return exit_code_for(cst.error());
        }

        if (cst->is_dir()) {
          stack.push_back({dir_ino, ch.ino, std::move(ch.name), false});
        } else {
          if (auto u = sess->vol().unlink(dir_ino, ch.name); !u) {
            print_fs_error("rm unlink failed", u.error());
            return exit_code_for(u.error());
          }
        }
      }
    } else {
      if (auto r = sess->vol().rmdir(cur.parent, cur.name); !r) {
        print_fs_error("rm rmdir failed", r.error());
        return exit_code_for(r.error());
      }
    }
  }

  return sess->finish();
}

ExitCode cmd_mv(CmdArgs args) noexcept {
  static constexpr FlagSpec kFlags[] = {
      {"dev", 'd', FlagKind::RepeatValue, "PATH", "Additional pool device"},
      {"offset", 'o', FlagKind::Value, "BYTES", "Partition byte offset"},
      {"size", 's', FlagKind::Value, "BYTES", "Partition byte length"},
      {"key-file", '\0', FlagKind::Value, "PATH", "KEK file"},
      {"key-fd", '\0', FlagKind::Value, "FD", "KEK fd"},
  };

  std::vector<std::string_view> pos{}, extra_devs{};
  std::optional<std::string_view> off_s{}, sz_s{}, kf{}, kfd_s{};
  auto parsed = erebus::cli::parse_args(
      args, kFlags,
      [&](const FlagSpec& spec, std::string_view val) noexcept {
        if (spec.long_name == "dev") {
          extra_devs.push_back(val);
        } else if (spec.long_name == "offset") {
          off_s = val;
        } else if (spec.long_name == "size") {
          sz_s = val;
        } else if (spec.long_name == "key-file") {
          kf = val;
        } else if (spec.long_name == "key-fd") {
          kfd_s = val;
        }
      },
      [&](std::string_view p) noexcept { pos.push_back(p); });
  if (!parsed) {
    if (parsed.error().kind == erebus::cli::CliErrorKind::Help) {
      print_help("orbis mv <img:/src> <dst-path> [options]", "Rename or move an entry.", kFlags);
      return ExitCode::Ok;
    }

    print_cli_error(parsed.error());
    return ExitCode::Error;
  }

  auto opts = resolve_img_and_path(pos, extra_devs, off_s, sz_s, kf, kfd_s, false, false, true);
  if (!opts || opts->rest.empty()) {
    if (opts) {
      print_err("orbis: mv requires source and destination paths\n");
    }

    return opts ? ExitCode::Error : opts.error();
  }

  auto sess = Session::open({opts->devs, false, opts->key_file, opts->key_fd, false, false, true});
  if (!sess) {
    return sess.error();
  }

  auto src = resolve_parent_and_name(sess->vol(), opts->path);
  auto dst = resolve_parent_and_name(sess->vol(), opts->rest[0]);
  if (!src || !dst) {
    print_fs_error("mv failed", src ? dst.error() : src.error());
    return exit_code_for(src ? dst.error() : src.error());
  }

  if (auto r = sess->vol().rename(src->parent_ino, src->name, dst->parent_ino, dst->name); !r) {
    print_fs_error("mv failed", r.error());
    return exit_code_for(r.error());
  }

  return sess->finish();
}

ExitCode cmd_ln(CmdArgs args) noexcept {
  static constexpr FlagSpec kFlags[] = {
      {"dev", 'd', FlagKind::RepeatValue, "PATH", "Additional pool device"},
      {"symbolic", 's', FlagKind::Bool, "", "Create a symbolic link"},
      {"offset", 'o', FlagKind::Value, "BYTES", "Partition byte offset"},
      {"size", '\0', FlagKind::Value, "BYTES", "Partition byte length"},
      {"key-file", '\0', FlagKind::Value, "PATH", "KEK file"},
      {"key-fd", '\0', FlagKind::Value, "FD", "KEK fd"},
  };

  std::vector<std::string_view> pos{}, extra_devs{};
  std::optional<std::string_view> off_s{}, sz_s{}, kf{}, kfd_s{};
  bool symbolic = false;
  auto parsed = erebus::cli::parse_args(
      args, kFlags,
      [&](const FlagSpec& spec, std::string_view val) noexcept {
        if (spec.long_name == "dev") {
          extra_devs.push_back(val);
        } else if (spec.long_name == "symbolic") {
          symbolic = true;
        } else if (spec.long_name == "offset") {
          off_s = val;
        } else if (spec.long_name == "size") {
          sz_s = val;
        } else if (spec.long_name == "key-file") {
          kf = val;
        } else if (spec.long_name == "key-fd") {
          kfd_s = val;
        }
      },
      [&](std::string_view p) noexcept { pos.push_back(p); });
  if (!parsed) {
    if (parsed.error().kind == erebus::cli::CliErrorKind::Help) {
      print_help("orbis ln [-s] <img> <target> <link-path> [options]", "Create a link.", kFlags);
      return ExitCode::Ok;
    }

    print_cli_error(parsed.error());
    return ExitCode::Error;
  }

  auto opts = resolve_img_and_path(pos, extra_devs, off_s, sz_s, kf, kfd_s, false, false, true);
  if (!opts || opts->rest.empty()) {
    if (opts) {
      print_err("orbis: ln requires <img> <target> <link-path>\n");
    }

    return opts ? ExitCode::Error : opts.error();
  }

  auto sess = Session::open({opts->devs, false, opts->key_file, opts->key_fd, false, false, true});
  if (!sess) {
    return sess.error();
  }

  auto dst = resolve_parent_and_name(sess->vol(), opts->rest[0]);
  if (!dst) {
    print_fs_error("ln failed", dst.error());
    return exit_code_for(dst.error());
  }

  if (symbolic) {
    auto sl = sess->vol().symlink(dst->parent_ino, dst->name, opts->path);
    if (!sl) {
      print_fs_error("symlink failed", sl.error());
      return exit_code_for(sl.error());
    }
  } else {
    auto target = resolve_orbis_path(sess->vol(), opts->path);
    if (!target) {
      print_fs_error("ln target lookup failed", target.error());
      return exit_code_for(target.error());
    }

    if (auto lk = sess->vol().link(dst->parent_ino, dst->name, *target); !lk) {
      print_fs_error("link failed", lk.error());
      return exit_code_for(lk.error());
    }
  }

  return sess->finish();
}

ExitCode cmd_cp(CmdArgs args) noexcept {
  static constexpr FlagSpec kFlags[] = {
      {"dev", 'd', FlagKind::RepeatValue, "PATH", "Additional pool device"},
      {"reflink", '\0', FlagKind::Bool, "", "Clone extents with CoW reflink"},
      {"offset", 'o', FlagKind::Value, "BYTES", "Partition byte offset"},
      {"size", 's', FlagKind::Value, "BYTES", "Partition byte length"},
      {"key-file", '\0', FlagKind::Value, "PATH", "KEK file"},
      {"key-fd", '\0', FlagKind::Value, "FD", "KEK fd"},
  };

  std::vector<std::string_view> pos{}, extra_devs{};
  std::optional<std::string_view> off_s{}, sz_s{}, kf{}, kfd_s{};
  bool reflink = false;
  auto parsed = erebus::cli::parse_args(
      args, kFlags,
      [&](const FlagSpec& spec, std::string_view val) noexcept {
        if (spec.long_name == "dev") {
          extra_devs.push_back(val);
        } else if (spec.long_name == "reflink") {
          reflink = true;
        } else if (spec.long_name == "offset") {
          off_s = val;
        } else if (spec.long_name == "size") {
          sz_s = val;
        } else if (spec.long_name == "key-file") {
          kf = val;
        } else if (spec.long_name == "key-fd") {
          kfd_s = val;
        }
      },
      [&](std::string_view p) noexcept { pos.push_back(p); });
  if (!parsed) {
    if (parsed.error().kind == erebus::cli::CliErrorKind::Help) {
      print_help("orbis cp [--reflink] <img:/src> <dst> [options]", "Copy or reflink a file.",
                 kFlags);
      return ExitCode::Ok;
    }

    print_cli_error(parsed.error());
    return ExitCode::Error;
  }

  auto opts = resolve_img_and_path(pos, extra_devs, off_s, sz_s, kf, kfd_s, false, false, true);
  if (!opts || opts->rest.empty()) {
    if (opts) {
      print_err("orbis: cp requires source and destination paths\n");
    }

    return opts ? ExitCode::Error : opts.error();
  }

  auto sess = Session::open({opts->devs, false, opts->key_file, opts->key_fd, false, false, true});
  if (!sess) {
    return sess.error();
  }

  auto src_ino = resolve_orbis_path(sess->vol(), opts->path);
  if (!src_ino) {
    print_fs_error("cp lookup failed", src_ino.error());
    return exit_code_for(src_ino.error());
  }

  auto src_st = sess->vol().stat(*src_ino);
  if (!src_st || !src_st->is_reg()) {
    print_err("orbis: cp source must be a regular file\n");
    return ExitCode::Error;
  }

  auto dst_pn = resolve_parent_and_name(sess->vol(), opts->rest[0]);
  if (!dst_pn) {
    print_fs_error("cp destination failed", dst_pn.error());
    return exit_code_for(dst_pn.error());
  }

  auto ex = sess->vol().lookup(dst_pn->parent_ino, dst_pn->name);
  std::uint64_t dst_ino = 0;
  if (ex) {
    dst_ino = *ex;
  } else {
    auto cr = sess->vol().create_file(dst_pn->parent_ino, dst_pn->name, src_st->mode & 07777u);
    if (!cr) {
      print_fs_error("cp create failed", cr.error());
      return exit_code_for(cr.error());
    }

    dst_ino = *cr;
  }

  if (reflink) {
    if (auto rl = sess->vol().reflink(*src_ino, dst_ino); !rl) {
      print_fs_error("reflink failed", rl.error());
      return exit_code_for(rl.error());
    }
  } else {
    ExitCode ec = copy_file_data(sess->vol(), *src_ino, dst_ino, src_st->size);
    if (ec != ExitCode::Ok) {
      return ec;
    }
  }

  return sess->finish();
}

ExitCode cmd_import(CmdArgs args) noexcept {
  static constexpr FlagSpec kFlags[] = {
      {"dev", 'd', FlagKind::RepeatValue, "PATH", "Additional pool device"},
      {"offset", 'o', FlagKind::Value, "BYTES", "Partition byte offset"},
      {"size", 's', FlagKind::Value, "BYTES", "Partition byte length"},
      {"key-file", '\0', FlagKind::Value, "PATH", "KEK file"},
      {"key-fd", '\0', FlagKind::Value, "FD", "KEK fd"},
  };

  std::vector<std::string_view> pos{}, extra_devs{};
  std::optional<std::string_view> off_s{}, sz_s{}, kf{}, kfd_s{};
  auto parsed = erebus::cli::parse_args(
      args, kFlags,
      [&](const FlagSpec& spec, std::string_view val) noexcept {
        if (spec.long_name == "dev") {
          extra_devs.push_back(val);
        } else if (spec.long_name == "offset") {
          off_s = val;
        } else if (spec.long_name == "size") {
          sz_s = val;
        } else if (spec.long_name == "key-file") {
          kf = val;
        } else if (spec.long_name == "key-fd") {
          kfd_s = val;
        }
      },
      [&](std::string_view p) noexcept { pos.push_back(p); });
  if (!parsed) {
    if (parsed.error().kind == erebus::cli::CliErrorKind::Help) {
      print_help("orbis import <host-path> <img[:/path]> [options]",
                 "Import a host file or directory tree into an Orbis image.", kFlags);
      return ExitCode::Ok;
    }

    print_cli_error(parsed.error());
    return ExitCode::Error;
  }

  if (pos.size() < 2) {
    print_err("orbis: import requires <host-path> <img[:/path]>\n");
    return ExitCode::Error;
  }

  const std::string_view host_path = pos[0];
  std::vector<std::string_view> img_pos(pos.begin() + 1, pos.end());

  auto opts =
      resolve_img_and_path(img_pos, extra_devs, off_s, sz_s, kf, kfd_s, false, false, false);
  if (!opts) {
    return opts.error();
  }

  auto sess = Session::open({opts->devs, false, opts->key_file, opts->key_fd, false, false, true});
  if (!sess) {
    return sess.error();
  }

  std::uint64_t dst_dir = orbis::ROOT_INODE_ID;
  std::string_view override_name{};
  if (opts->path == "/") {
    override_name = ".";
  } else {
    auto ex = resolve_orbis_path(sess->vol(), opts->path);
    if (ex) {
      auto st = sess->vol().stat(*ex);
      if (st && st->is_dir()) {
        dst_dir = *ex;
      } else {
        auto pn = resolve_parent_and_name(sess->vol(), opts->path);
        if (!pn) {
          return exit_code_for(pn.error());
        }

        dst_dir = pn->parent_ino;
        override_name = pn->name;
      }
    } else {
      auto pn = resolve_parent_and_name(sess->vol(), opts->path);
      if (!pn) {
        print_fs_error("import destination failed", pn.error());
        return exit_code_for(pn.error());
      }

      dst_dir = pn->parent_ino;
      override_name = pn->name;
    }
  }

  ExitCode ec = import_host_tree(sess->vol(), host_path, dst_dir, override_name);
  if (ec != ExitCode::Ok) {
    return ec;
  }

  return sess->finish();
}
}  // namespace orbis_cli
