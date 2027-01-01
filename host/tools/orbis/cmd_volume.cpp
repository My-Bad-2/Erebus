module;

#include <sys/stat.h>

#include <cstdint>
#include <cstdio>
#include <cstring>

module erebus.orbis_cli.commands;

import std;
import erebus.cli;
import erebus.crypto;
import erebus.host.file_disk;
import erebus.orbis;
import erebus.orbis_cli.session;

namespace orbis_cli {
namespace {
using erebus::cli::FlagKind;
using erebus::cli::FlagSpec;

[[nodiscard]] bool file_exists(std::string_view path) noexcept {
  std::string p{path};
  struct stat st{};
  return ::stat(p.c_str(), &st) == 0;
}

[[nodiscard]] std::expected<orbis::CompressionCodec, ExitCode> parse_compression(
    std::string_view s) noexcept {
  if (s == "none") {
    return orbis::CompressionCodec::None;
  }

  if (s == "lz4") {
    return orbis::CompressionCodec::Lz4;
  }

  print_err("orbis: unknown compression codec (expected none or lz4): ");
  print_err(s);
  print_err("\n");
  return std::unexpected(ExitCode::Error);
}

[[nodiscard]] std::expected<orbis::EncAlgo, ExitCode> parse_cipher(std::string_view s) noexcept {
  if (s == "none") {
    return orbis::EncAlgo::None;
  }

  if (s == "xchacha20-poly1305" || s == "xchacha20") {
    return orbis::EncAlgo::XChaCha20Poly1305;
  }

  if (s == "aes-256-gcm-siv" || s == "aes-gcm-siv") {
    return orbis::EncAlgo::Aes256GcmSiv;
  }

  print_err("orbis: unknown cipher (expected none, xchacha20-poly1305, or aes-256-gcm-siv): ");
  print_err(s);
  print_err("\n");
  return std::unexpected(ExitCode::Error);
}

void write_sb_info(const CliVolume& vol, std::size_t dev_count, bool json) noexcept {
  const auto& sb = vol.superblock();
  const auto stfs = vol.statfs();
  const auto astats = vol.alloc_stats();
  const std::string uuid_str = format_uuid(sb.uuid);

  if (json) {
    JsonWriter jw{};
    jw.begin_object();
    jw.field_str("label", vol.label());
    jw.field_str("uuid", uuid_str);
    jw.field_u64("version", sb.version);
    jw.field_u64("generation", sb.generation);
    jw.field_u64("last_global_lsn", sb.last_global_lsn);
    jw.field_u64("block_size", sb.node_size_bytes);
    jw.field_u64("segment_size_mib", sb.segment_size_mib);
    jw.field_u64("segment_blocks", sb.segment_sectors);
    jw.field_u64("total_segments", sb.total_segments);
    jw.field_u64("reserved_meta_segs", sb.reserved_meta_segs);
    jw.field_u64("total_blocks", stfs ? stfs->total_blocks : sb.total_sectors);
    jw.field_u64("free_blocks", stfs ? stfs->free_blocks : sb.free_block_count);
    jw.field_u64("user_free_blocks", stfs ? stfs->user_free_blocks : 0);
    jw.field_u64("reserved_blocks", stfs ? stfs->reserved_blocks : 0);
    jw.field_u64("compat_flags", sb.compat_flags);
    jw.field_u64("ro_compat_flags", sb.ro_compat_flags);
    jw.field_u64("incompat_flags", sb.incompat_flags);
    jw.field_str("checksum_algo", csum_algo_name(sb.default_csum_algo));
    jw.field_str("compression", compression_name(vol.default_compression()));
    jw.field_bool("encrypted", vol.is_encrypted());
    jw.field_bool("unlocked", vol.is_unlocked());
    jw.field_str("enc_algo", enc_algo_name(sb.default_enc_algo));
    jw.field_u64("key_epoch", sb.crypto.key_epoch);
    jw.field_u64("kek_epoch", sb.crypto.kek_epoch);
    jw.field_bool("dup_meta", vol.dup_meta_enabled());
    jw.field_bool(
        "strict_confidential",
        erebus::has_flag(vol.policy_flags(), orbis::VolumePolicyFlags::StrictConfidential));
    jw.field_bool("read_only", vol.is_read_only());
    jw.field_bool("rmap_loaded_from_disk", vol.rmap_loaded_from_disk());
    jw.field_u64("rmap_entries", vol.rmap_entry_count());
    jw.field_u64("device_count", vol.device_count());
    jw.field_u64("attached_devices", dev_count);
    jw.field_u64("wal_ring_blocks", sb.wal_ring_blocks);
    jw.field_u64("effective_segment_blocks", astats.effective_segment_blocks);
    jw.end_object();
    jw.print();
    return;
  }

  char buf[1024]{};
  const std::uint64_t total_blks = stfs ? stfs->total_blocks : sb.total_sectors;
  const std::uint64_t free_blks = stfs ? stfs->free_blocks : sb.free_block_count;
  const std::uint64_t user_free = stfs ? stfs->user_free_blocks : 0;
  std::snprintf(
      buf, sizeof(buf),
      "Label:           %.*s\n"
      "UUID:            %s\n"
      "Version:         %u\n"
      "Generation:      %llu\n"
      "Last global LSN: %llu\n"
      "Read-only:       %s\n"
      "Features:        compat=%s ro_compat=%s incompat=%s\n"
      "Geometry:        %llu blocks (%s), %u MiB segments (%llu total, %llu reserved)\n"
      "Space:           free=%llu blocks (%s), user_free=%llu blocks (%s)\n"
      "WAL:             start_lba=%llu ring_blocks=%u\n"
      "RMAP:            loaded_from_disk=%s entries=%zu\n"
      "Devices:         %zu in table (%zu attached)\n"
      "Checksum:        %.*s\n"
      "Compression:     %.*s\n"
      "DupMeta:         %s\n"
      "Encryption:      %.*s (unlocked=%s, key_epoch=%u, kek_epoch=%u, strict=%s)\n",
      static_cast<int>(vol.label().size()), vol.label().data(), uuid_str.c_str(), sb.version,
      static_cast<unsigned long long>(sb.generation),
      static_cast<unsigned long long>(sb.last_global_lsn), vol.is_read_only() ? "yes" : "no",
      format_flags_hex(sb.compat_flags).c_str(), format_flags_hex(sb.ro_compat_flags).c_str(),
      format_flags_hex(sb.incompat_flags).c_str(), static_cast<unsigned long long>(total_blks),
      format_bytes_human(total_blks * orbis::BLOCK_SIZE).c_str(), sb.segment_size_mib,
      static_cast<unsigned long long>(sb.total_segments),
      static_cast<unsigned long long>(sb.reserved_meta_segs),
      static_cast<unsigned long long>(free_blks),
      format_bytes_human(free_blks * orbis::BLOCK_SIZE).c_str(),
      static_cast<unsigned long long>(user_free),
      format_bytes_human(user_free * orbis::BLOCK_SIZE).c_str(),
      static_cast<unsigned long long>(sb.wal_ring_start_lba), sb.wal_ring_blocks,
      vol.rmap_loaded_from_disk() ? "yes" : "no", vol.rmap_entry_count(), vol.device_count(),
      dev_count, static_cast<int>(csum_algo_name(sb.default_csum_algo).size()),
      csum_algo_name(sb.default_csum_algo).data(),
      static_cast<int>(compression_name(vol.default_compression()).size()),
      compression_name(vol.default_compression()).data(), vol.dup_meta_enabled() ? "yes" : "no",
      static_cast<int>(enc_algo_name(sb.default_enc_algo).size()),
      enc_algo_name(sb.default_enc_algo).data(), vol.is_unlocked() ? "yes" : "no",
      sb.crypto.key_epoch, sb.crypto.kek_epoch,
      erebus::has_flag(vol.policy_flags(), orbis::VolumePolicyFlags::StrictConfidential) ? "yes"
                                                                                         : "no");
  print_out(buf);
}

[[nodiscard]] std::expected<std::vector<host::FileDeviceSpec>, ExitCode> collect_devices(
    const std::vector<std::string_view>& pos_imgs, const std::vector<std::string_view>& extra_devs,
    bool read_only, std::uint64_t offset, std::uint64_t size) noexcept {
  std::vector<host::FileDeviceSpec> out{};
  out.reserve(pos_imgs.size() + extra_devs.size());
  for (std::size_t i = 0; i < pos_imgs.size(); ++i) {
    out.push_back(host::FileDeviceSpec{
        .path = pos_imgs[i],
        .read_only = read_only,
        .offset_bytes = (i == 0) ? offset : 0,
        .size_bytes = (i == 0) ? size : 0,
    });
  }

  for (std::string_view d : extra_devs) {
    out.push_back(host::FileDeviceSpec{
        .path = d,
        .read_only = read_only,
        .offset_bytes = 0,
        .size_bytes = 0,
    });
  }

  if (out.empty()) {
    print_err("orbis: missing image path\n");
    return std::unexpected(ExitCode::Error);
  }

  return out;
}
}  // namespace

ExitCode cmd_mkfs(CmdArgs args) noexcept {
  static constexpr FlagSpec kFlags[] = {
      {"dev", 'd', FlagKind::RepeatValue, "PATH", "Additional pool device"},
      {"size", 's', FlagKind::Value, "SIZE", "Create/truncate primary image to SIZE"},
      {"offset", 'o', FlagKind::Value, "BYTES", "Byte offset of partition inside primary image"},
      {"label", 'l', FlagKind::Value, "NAME", "Volume label"},
      {"segment-size", '\0', FlagKind::Value, "SIZE", "Segment size (4M..64M)"},
      {"encrypt", 'e', FlagKind::Bool, "", "Enable encryption (default: xchacha20-poly1305)"},
      {"cipher", '\0', FlagKind::Value, "ALGO",
       "Encryption cipher (none|xchacha20-poly1305|aes-256-gcm-siv)"},
      {"key-file", '\0', FlagKind::Value, "PATH", "Read 32-byte or 64-hex KEK from file"},
      {"key-fd", '\0', FlagKind::Value, "FD", "Read KEK from file descriptor"},
      {"compress", 'c', FlagKind::Value, "CODEC", "Default compression (none|lz4)"},
      {"dup-meta", '\0', FlagKind::Bool, "", "Enable 2x metadata replication"},
      {"strict-confidential", '\0', FlagKind::Bool, "", "Disable compression when encrypted"},
      {"populate", 'p', FlagKind::Value, "DIR", "Populate root directory from host directory"},
      {"sparse", '\0', FlagKind::Bool, "", "Create sparse image file (default)"},
      {"no-sparse", '\0', FlagKind::Bool, "", "Preallocate image file via fallocate"},
      {"json", '\0', FlagKind::Bool, "", "Emit JSON output"},
  };

  std::vector<std::string_view> pos{};
  std::vector<std::string_view> extra_devs{};
  std::optional<std::string_view> size_s{};
  std::optional<std::string_view> offset_s{};
  std::string_view label{"orbis"};
  std::optional<std::string_view> seg_s{};
  bool encrypt = false;
  std::optional<std::string_view> cipher_s{};
  std::optional<std::string_view> key_file{};
  std::optional<std::string_view> key_fd_s{};
  std::string_view compress_s{"none"};
  bool dup_meta = false;
  bool strict_conf = false;
  std::optional<std::string_view> populate_dir{};
  bool sparse = true;
  bool json = false;

  auto parsed = erebus::cli::parse_args(
      args, kFlags,
      [&](const FlagSpec& spec, std::string_view val) noexcept {
        if (spec.long_name == "dev") {
          extra_devs.push_back(val);
        } else if (spec.long_name == "size") {
          size_s = val;
        } else if (spec.long_name == "offset") {
          offset_s = val;
        } else if (spec.long_name == "label") {
          label = val;
        } else if (spec.long_name == "segment-size") {
          seg_s = val;
        } else if (spec.long_name == "encrypt") {
          encrypt = true;
        } else if (spec.long_name == "cipher") {
          cipher_s = val;
        } else if (spec.long_name == "key-file") {
          key_file = val;
        } else if (spec.long_name == "key-fd") {
          key_fd_s = val;
        } else if (spec.long_name == "compress") {
          compress_s = val;
        } else if (spec.long_name == "dup-meta") {
          dup_meta = true;
        } else if (spec.long_name == "strict-confidential") {
          strict_conf = true;
        } else if (spec.long_name == "populate") {
          populate_dir = val;
        } else if (spec.long_name == "sparse") {
          sparse = true;
        } else if (spec.long_name == "no-sparse") {
          sparse = false;
        } else if (spec.long_name == "json") {
          json = true;
        }
      },
      [&](std::string_view p) noexcept { pos.push_back(p); });

  if (!parsed) {
    if (parsed.error().kind == erebus::cli::CliErrorKind::Help) {
      print_help("orbis mkfs <img...> [options]", "Format a new Orbis filesystem image.", kFlags);
      return ExitCode::Ok;
    }

    print_cli_error(parsed.error());
    return ExitCode::Error;
  }

  if (pos.empty()) {
    print_err("orbis: mkfs requires at least one image path\n");
    return ExitCode::Error;
  }

  std::uint64_t size_bytes = 0;
  std::uint64_t offset_bytes = 0;
  if (size_s) {
    auto v = parse_size_or_fail(*size_s);
    if (!v) {
      return v.error();
    }

    size_bytes = *v;
  }

  if (offset_s) {
    auto v = parse_size_or_fail(*offset_s);
    if (!v) {
      return v.error();
    }

    offset_bytes = *v;
  }

  auto codec = parse_compression(compress_s);
  if (!codec) {
    return codec.error();
  }

  orbis::EncAlgo enc_algo = orbis::EncAlgo::None;
  if (cipher_s) {
    auto parsed_cipher = parse_cipher(*cipher_s);
    if (!parsed_cipher) {
      return parsed_cipher.error();
    }

    enc_algo = *parsed_cipher;
    if (encrypt && enc_algo == orbis::EncAlgo::None) {
      print_err("orbis: --encrypt cannot be combined with --cipher none\n");
      return ExitCode::Error;
    }

    encrypt = (enc_algo != orbis::EncAlgo::None);
  } else if (encrypt) {
    enc_algo = orbis::EncAlgo::XChaCha20Poly1305;
  }

  std::uint64_t seg_bytes = orbis::DEFAULT_SEGMENT_BYTES;
  if (seg_s) {
    auto v = parse_size_or_fail(*seg_s);
    if (!v) {
      return v.error();
    }

    seg_bytes = *v;
  }

  auto key_fd = parse_fd_opt(key_fd_s);
  if (!key_fd) {
    return key_fd.error();
  }

  ScopedKey kek{};
  if (encrypt) {
    auto k = load_key(key_file, *key_fd, "New volume key (hex or 32 bytes): ");
    if (!k) {
      return k.error();
    }

    kek = std::move(*k);
  }

  // Create primary image file when missing or explicitly sized (raw mode).
  const std::string_view primary_path = pos[0];
  std::uint64_t part_offset = offset_bytes;
  std::uint64_t part_size = size_bytes;
  if (part_offset == 0 && !size_s && file_exists(primary_path)) {
    std::uint64_t gpt_off = 0;
    std::uint64_t gpt_sz = 0;
    if (host::FileDisk::detect_orbis_gpt_partition(primary_path, gpt_off, gpt_sz)) {
      part_offset = gpt_off;
      part_size = gpt_sz;
    }
  } else if (part_offset == 0 && (!file_exists(primary_path) || size_s.has_value())) {
    if (size_bytes == 0) {
      print_err("orbis: --size is required to create a new image\n");
      return ExitCode::Error;
    }

    if (auto cr = host::FileDisk::create_image_file(primary_path, size_bytes, sparse); !cr) {
      print_disk_error(primary_path, cr.error());
      return exit_code_for(cr.error().fs_err);
    }
  }

  // Collect any secondary pool device paths (extra positionals + --dev).
  std::vector<std::string_view> sec_paths{};
  for (std::size_t i = 1; i < pos.size(); ++i) sec_paths.push_back(pos[i]);
  for (std::string_view d : extra_devs) sec_paths.push_back(d);

  for (std::string_view sp : sec_paths) {
    if (!file_exists(sp)) {
      if (size_bytes == 0) {
        print_err("orbis: secondary image missing and --size not given: ");
        print_err(sp);
        print_err("\n");
        return ExitCode::Error;
      }

      if (auto cr = host::FileDisk::create_image_file(sp, size_bytes, sparse); !cr) {
        print_disk_error(sp, cr.error());
        return exit_code_for(cr.error().fs_err);
      }
    }
  }

  host::FileDisk disk{};
  if (auto id0 = disk.add_device({primary_path, false, part_offset, part_size}); !id0) {
    print_disk_error(primary_path, id0.error());
    return exit_code_for(id0.error().fs_err);
  }

  for (std::string_view sp : sec_paths) {
    std::uint64_t goff = 0;
    std::uint64_t gsz = 0;
    (void)host::FileDisk::detect_orbis_gpt_partition(sp, goff, gsz);
    if (auto id = disk.add_device({sp, false, goff, gsz}); !id) {
      print_disk_error(sp, id.error());
      return exit_code_for(id.error().fs_err);
    }
  }

  PosixPageCache cache{};
  cache.secure_wipe = true;
  PosixRuntime rt{};
  CliVolume vol{disk, cache, rt};

  orbis::FormatOptions opts{};
  opts.label = label;
  opts.segment_bytes = seg_bytes;
  opts.compression = *codec;
  if (encrypt) {
    opts.enc_algo = enc_algo;
    opts.kek = kek.key;
  }

  if (dup_meta) {
    opts.meta_redundancy = orbis::RedundancyProfile::DupMeta;
    opts.policy_flags = opts.policy_flags | orbis::VolumePolicyFlags::DupMeta;
  }

  if (strict_conf) {
    opts.policy_flags = opts.policy_flags | orbis::VolumePolicyFlags::StrictConfidential;
  }

  if (auto f = vol.format(opts); !f) {
    print_fs_error("format failed", f.error());
    return exit_code_for(f.error());
  }

  if (auto m = vol.mount(false); !m) {
    print_fs_error("mount after format failed", m.error());
    return exit_code_for(m.error());
  }

  if (encrypt) {
    if (auto u = vol.unlock_volume(kek.key); !u) {
      print_fs_error("unlock after format failed", u.error());
      return exit_code_for(u.error());
    }
  }

  // Register any additional pool devices.
  for (std::uint16_t dev_id = 1; dev_id < disk.device_count(); ++dev_id) {
    const auto* di = disk.device_info(dev_id);
    orbis::DeviceDescriptor desc{};
    desc.device_id = dev_id;
    desc.tier = orbis::DeviceTier::NvmeFast;
    desc.state = orbis::DeviceState::Online;
    desc.sector_size = di->sec_sz;
    desc.total_blocks = di->total_bytes / orbis::BLOCK_SIZE;
    rt.fill_random(desc.dev_uuid);
    if (auto r = vol.register_device(desc); !r) {
      print_fs_error("register_device failed", r.error());
      return exit_code_for(r.error());
    }
  }

  if (populate_dir) {
    ExitCode ec = import_host_tree(vol, *populate_dir, orbis::ROOT_INODE_ID, ".");
    if (ec != ExitCode::Ok) {
      return ec;
    }
  }

  if (auto s = vol.sync(); !s) {
    print_fs_error("sync failed", s.error());
    return exit_code_for(s.error());
  }

  if (auto fl = disk.flush(); !fl) {
    print_fs_error("flush failed", fl.error());
    return exit_code_for(fl.error());
  }

  write_sb_info(vol, disk.device_count(), json);
  return ExitCode::Ok;
}

ExitCode cmd_info(CmdArgs args) noexcept {
  static constexpr FlagSpec kFlags[] = {
      {"dev", 'd', FlagKind::RepeatValue, "PATH", "Additional pool device"},
      {"ro", 'r', FlagKind::Bool, "", "Open read-only (default)"},
      {"offset", 'o', FlagKind::Value, "BYTES", "Partition byte offset"},
      {"size", 's', FlagKind::Value, "BYTES", "Partition byte length"},
      {"key-file", '\0', FlagKind::Value, "PATH", "Optional KEK file"},
      {"key-fd", '\0', FlagKind::Value, "FD", "Optional KEK fd"},
      {"json", '\0', FlagKind::Bool, "", "Emit JSON output"},
  };

  std::vector<std::string_view> pos{};
  std::vector<std::string_view> extra_devs{};
  std::optional<std::string_view> offset_s{}, size_s{}, key_file{}, key_fd_s{};
  bool json = false;

  auto parsed = erebus::cli::parse_args(
      args, kFlags,
      [&](const FlagSpec& spec, std::string_view val) noexcept {
        if (spec.long_name == "dev") {
          extra_devs.push_back(val);
        } else if (spec.long_name == "offset") {
          offset_s = val;
        } else if (spec.long_name == "size") {
          size_s = val;
        } else if (spec.long_name == "key-file") {
          key_file = val;
        } else if (spec.long_name == "key-fd") {
          key_fd_s = val;
        } else if (spec.long_name == "json") {
          json = true;
        }
      },
      [&](std::string_view p) noexcept { pos.push_back(p); });

  if (!parsed) {
    if (parsed.error().kind == erebus::cli::CliErrorKind::Help) {
      print_help("orbis info <img...> [options]", "Display Orbis volume metadata.", kFlags);
      return ExitCode::Ok;
    }

    print_cli_error(parsed.error());
    return ExitCode::Error;
  }

  std::uint64_t off = 0, sz = 0;
  if (offset_s) {
    auto v = parse_size_or_fail(*offset_s);
    if (!v) {
      return v.error();
    }

    off = *v;
  }

  if (size_s) {
    auto v = parse_size_or_fail(*size_s);
    if (!v) {
      return v.error();
    }

    sz = *v;
  }

  auto key_fd = parse_fd_opt(key_fd_s);
  if (!key_fd) {
    return key_fd.error();
  }

  auto devs = collect_devices(pos, extra_devs, true, off, sz);
  if (!devs) {
    return devs.error();
  }

  SessionOptions sopts{};
  sopts.devices = std::move(*devs);
  sopts.read_only = true;
  sopts.key_file = key_file;
  sopts.key_fd = *key_fd;
  sopts.json = json;
  sopts.allow_locked = true;
  sopts.prompt_if_encrypted = false;

  auto sess = Session::open(sopts);
  if (!sess) {
    return sess.error();
  }

  write_sb_info(sess->vol(), sess->disk().device_count(), json);
  return ExitCode::Ok;
}

ExitCode cmd_fsck(CmdArgs args) noexcept {
  static constexpr FlagSpec kFlags[] = {
      {"dev", 'd', FlagKind::RepeatValue, "PATH", "Additional pool device"},
      {"ro", 'r', FlagKind::Bool, "", "Open read-only (default)"},
      {"offset", 'o', FlagKind::Value, "BYTES", "Partition byte offset"},
      {"size", 's', FlagKind::Value, "BYTES", "Partition byte length"},
      {"json", '\0', FlagKind::Bool, "", "Emit JSON output"},
  };

  std::vector<std::string_view> pos{}, extra_devs{};
  std::optional<std::string_view> offset_s{}, size_s{};
  bool json = false;

  auto parsed = erebus::cli::parse_args(
      args, kFlags,
      [&](const FlagSpec& spec, std::string_view val) noexcept {
        if (spec.long_name == "dev") {
          extra_devs.push_back(val);
        } else if (spec.long_name == "offset") {
          offset_s = val;
        } else if (spec.long_name == "size") {
          size_s = val;
        } else if (spec.long_name == "json") {
          json = true;
        }
      },
      [&](std::string_view p) noexcept { pos.push_back(p); });

  if (!parsed) {
    if (parsed.error().kind == erebus::cli::CliErrorKind::Help) {
      print_help("orbis fsck <img...> [options]", "Verify Orbis volume integrity.", kFlags);
      return ExitCode::Ok;
    }

    print_cli_error(parsed.error());
    return ExitCode::Error;
  }

  std::uint64_t off = 0, sz = 0;
  if (offset_s) {
    auto v = parse_size_or_fail(*offset_s);
    if (!v) {
      return v.error();
    }

    off = *v;
  }

  if (size_s) {
    auto v = parse_size_or_fail(*size_s);
    if (!v) {
      return v.error();
    }

    sz = *v;
  }

  auto devs = collect_devices(pos, extra_devs, true, off, sz);
  if (!devs) {
    return devs.error();
  }

  SessionOptions sopts{};
  sopts.devices = std::move(*devs);
  sopts.read_only = true;
  sopts.json = json;
  sopts.allow_locked = true;
  sopts.prompt_if_encrypted = false;

  auto sess = Session::open(sopts);
  if (!sess) {
    return sess.error();
  }

  auto res = sess->vol().fsck();
  if (json) {
    JsonWriter jw{};
    jw.begin_object();
    jw.field_bool("ok", res.has_value());
    jw.field_u64("generation", sess->vol().superblock().generation);
    jw.field_bool("rmap_loaded_from_disk", sess->vol().rmap_loaded_from_disk());
    jw.field_bool("encrypted", sess->vol().is_encrypted());
    if (!res) {
      jw.field_str("error", fs_error_name(res.error()));
    }

    jw.end_object();
    jw.print();
  } else if (res) {
    print_out("fsck: OK\n");
  } else {
    print_fs_error("fsck failed", res.error());
  }

  return res ? ExitCode::Ok : exit_code_for(res.error());
}

ExitCode cmd_scrub(CmdArgs args) noexcept {
  static constexpr FlagSpec kFlags[] = {
      {"dev", 'd', FlagKind::RepeatValue, "PATH", "Additional pool device"},
      {"ro", 'r', FlagKind::Bool, "", "Open read-only (no self-heal writes)"},
      {"offset", 'o', FlagKind::Value, "BYTES", "Partition byte offset"},
      {"size", 's', FlagKind::Value, "BYTES", "Partition byte length"},
      {"key-file", '\0', FlagKind::Value, "PATH", "Optional KEK file"},
      {"key-fd", '\0', FlagKind::Value, "FD", "Optional KEK fd"},
      {"max-extents", '\0', FlagKind::Value, "N", "Cap extents checked (0 = all)"},
      {"no-snapshots", '\0', FlagKind::Bool, "", "Skip snapshot trees"},
      {"cached", '\0', FlagKind::Bool, "", "Allow cached reads instead of bypassing cache"},
      {"json", '\0', FlagKind::Bool, "", "Emit JSON output"},
  };

  std::vector<std::string_view> pos{}, extra_devs{};
  std::optional<std::string_view> offset_s{}, size_s{}, key_file{}, key_fd_s{}, max_ext_s{};
  bool ro = false, no_snaps = false, cached = false, json = false;

  auto parsed = erebus::cli::parse_args(
      args, kFlags,
      [&](const FlagSpec& spec, std::string_view val) noexcept {
        if (spec.long_name == "dev") {
          extra_devs.push_back(val);
        } else if (spec.long_name == "ro") {
          ro = true;
        } else if (spec.long_name == "offset") {
          offset_s = val;
        } else if (spec.long_name == "size") {
          size_s = val;
        } else if (spec.long_name == "key-file") {
          key_file = val;
        } else if (spec.long_name == "key-fd") {
          key_fd_s = val;
        } else if (spec.long_name == "max-extents") {
          max_ext_s = val;
        } else if (spec.long_name == "no-snapshots") {
          no_snaps = true;
        } else if (spec.long_name == "cached") {
          cached = true;
        } else if (spec.long_name == "json") {
          json = true;
        }
      },
      [&](std::string_view p) noexcept { pos.push_back(p); });

  if (!parsed) {
    if (parsed.error().kind == erebus::cli::CliErrorKind::Help) {
      print_help("orbis scrub <img...> [options]", "Check integrity and self-heal extents.",
                 kFlags);
      return ExitCode::Ok;
    }

    print_cli_error(parsed.error());
    return ExitCode::Error;
  }

  std::uint64_t off = 0, sz = 0, max_ext = 0;
  if (offset_s) {
    auto v = parse_size_or_fail(*offset_s);
    if (!v) {
      return v.error();
    }

    off = *v;
  }

  if (size_s) {
    auto v = parse_size_or_fail(*size_s);
    if (!v) {
      return v.error();
    }

    sz = *v;
  }

  if (max_ext_s) {
    auto v = parse_u64_or_fail(*max_ext_s);
    if (!v) {
      return v.error();
    }

    max_ext = *v;
  }

  auto key_fd = parse_fd_opt(key_fd_s);
  if (!key_fd) {
    return key_fd.error();
  }

  auto devs = collect_devices(pos, extra_devs, ro, off, sz);
  if (!devs) {
    return devs.error();
  }

  SessionOptions sopts{};
  sopts.devices = std::move(*devs);
  sopts.read_only = ro;
  sopts.key_file = key_file;
  sopts.key_fd = *key_fd;
  sopts.json = json;
  sopts.allow_locked = true;
  sopts.prompt_if_encrypted = false;

  auto sess = Session::open(sopts);
  if (!sess) {
    return sess.error();
  }

  orbis::ScrubOptions opts{
      .max_extents = max_ext,
      .verify_data_checksums = true,
      .verify_snapshots = !no_snaps,
      .bypass_cache = !cached,
  };
  auto res = sess->vol().scrub(opts);
  if (!res) {
    print_fs_error("scrub failed", res.error());
    return exit_code_for(res.error());
  }

  if (res->metadata_self_heals > 0 || res->data_self_heals > 0) {
    (void)sess->finish();
  }

  if (json) {
    JsonWriter jw{};
    jw.begin_object();
    jw.field_u64("metadata_nodes_checked", res->metadata_nodes_checked);
    jw.field_u64("extents_checked", res->extents_checked);
    jw.field_u64("encrypted_extents_checked", res->encrypted_extents_checked);
    jw.field_u64("encrypted_extents_skipped_locked", res->encrypted_extents_skipped_locked);
    jw.field_u64("checksum_errors", res->checksum_errors);
    jw.field_u64("metadata_self_heals", res->metadata_self_heals);
    jw.field_u64("data_self_heals", res->data_self_heals);
    jw.end_object();
    jw.print();
  } else {
    char buf[512]{};
    std::snprintf(buf, sizeof(buf),
                  "scrub: meta=%llu extents=%llu enc_checked=%llu enc_skipped=%llu "
                  "errors=%llu meta_heals=%llu data_heals=%llu\n",
                  static_cast<unsigned long long>(res->metadata_nodes_checked),
                  static_cast<unsigned long long>(res->extents_checked),
                  static_cast<unsigned long long>(res->encrypted_extents_checked),
                  static_cast<unsigned long long>(res->encrypted_extents_skipped_locked),
                  static_cast<unsigned long long>(res->checksum_errors),
                  static_cast<unsigned long long>(res->metadata_self_heals),
                  static_cast<unsigned long long>(res->data_self_heals));
    print_out(buf);
  }

  return res->checksum_errors > 0 ? ExitCode::Corrupt : ExitCode::Ok;
}

ExitCode cmd_grow(CmdArgs args) noexcept {
  static constexpr FlagSpec kFlags[] = {
      {"dev", 'd', FlagKind::RepeatValue, "PATH", "Additional pool device"},
      {"size", 's', FlagKind::Value, "SIZE", "New total volume size (extends raw image)"},
      {"offset", 'o', FlagKind::Value, "BYTES", "Partition byte offset"},
      {"json", '\0', FlagKind::Bool, "", "Emit JSON output"},
  };

  std::vector<std::string_view> pos{}, extra_devs{};
  std::optional<std::string_view> size_s{}, offset_s{};
  bool json = false;

  auto parsed = erebus::cli::parse_args(
      args, kFlags,
      [&](const FlagSpec& spec, std::string_view val) noexcept {
        if (spec.long_name == "dev") {
          extra_devs.push_back(val);
        } else if (spec.long_name == "size") {
          size_s = val;
        } else if (spec.long_name == "offset") {
          offset_s = val;
        } else if (spec.long_name == "json") {
          json = true;
        }
      },
      [&](std::string_view p) noexcept { pos.push_back(p); });

  if (!parsed) {
    if (parsed.error().kind == erebus::cli::CliErrorKind::Help) {
      print_help("orbis grow <img...> [--size SIZE]", "Grow an Orbis volume.", kFlags);
      return ExitCode::Ok;
    }

    print_cli_error(parsed.error());
    return ExitCode::Error;
  }

  std::uint64_t off = 0;
  std::uint64_t target_bytes = 0;
  if (offset_s) {
    auto v = parse_size_or_fail(*offset_s);
    if (!v) {
      return v.error();
    }

    off = *v;
  }

  if (size_s) {
    auto v = parse_size_or_fail(*size_s);
    if (!v) {
      return v.error();
    }

    target_bytes = *v;
  }

  auto devs = collect_devices(pos, extra_devs, false, off, 0);
  if (!devs) {
    return devs.error();
  }

  SessionOptions sopts{};
  sopts.devices = std::move(*devs);
  sopts.json = json;
  sopts.allow_locked = true;
  sopts.prompt_if_encrypted = false;

  auto sess = Session::open(sopts);
  if (!sess) {
    return sess.error();
  }

  std::uint64_t new_blocks = 0;
  if (target_bytes > 0) {
    const auto* di = sess->disk().device_info(0);
    if (di != nullptr && !di->is_block_dev && target_bytes > di->total_bytes) {
      if (auto rs = sess->disk().resize_file(0, target_bytes); !rs) {
        print_disk_error(di->path, rs.error());
        return exit_code_for(rs.error().fs_err);
      }
    }

    new_blocks = target_bytes / orbis::BLOCK_SIZE;
  }

  auto res = sess->vol().grow_volume(new_blocks);
  if (!res) {
    print_fs_error("grow failed", res.error());
    return exit_code_for(res.error());
  }

  if (ExitCode ec = sess->finish(); ec != ExitCode::Ok) {
    return ec;
  }

  if (json) {
    JsonWriter jw{};
    jw.begin_object();
    jw.field_u64("old_total_blocks", res->old_total_blocks);
    jw.field_u64("new_total_blocks", res->new_total_blocks);
    jw.field_u64("blocks_added", res->blocks_added);
    jw.field_u64("metadata_nodes_relocated", res->metadata_nodes_relocated);
    jw.field_u64("extents_relocated", res->extents_relocated);
    jw.end_object();
    jw.print();
  } else {
    char buf[256]{};
    std::snprintf(buf, sizeof(buf), "grow: %llu -> %llu blocks (+%llu)\n",
                  static_cast<unsigned long long>(res->old_total_blocks),
                  static_cast<unsigned long long>(res->new_total_blocks),
                  static_cast<unsigned long long>(res->blocks_added));
    print_out(buf);
  }

  return ExitCode::Ok;
}

ExitCode cmd_shrink(CmdArgs args) noexcept {
  static constexpr FlagSpec kFlags[] = {
      {"dev", 'd', FlagKind::RepeatValue, "PATH", "Additional pool device"},
      {"size", 's', FlagKind::Value, "SIZE", "New total volume size"},
      {"offset", 'o', FlagKind::Value, "BYTES", "Partition byte offset"},
      {"truncate", '\0', FlagKind::Bool, "", "Truncate raw backing file after shrink"},
      {"json", '\0', FlagKind::Bool, "", "Emit JSON output"},
  };

  std::vector<std::string_view> pos{}, extra_devs{};
  std::optional<std::string_view> size_s{}, offset_s{};
  bool truncate_file = false, json = false;

  auto parsed = erebus::cli::parse_args(
      args, kFlags,
      [&](const FlagSpec& spec, std::string_view val) noexcept {
        if (spec.long_name == "dev") {
          extra_devs.push_back(val);
        } else if (spec.long_name == "size") {
          size_s = val;
        } else if (spec.long_name == "offset") {
          offset_s = val;
        } else if (spec.long_name == "truncate") {
          truncate_file = true;
        } else if (spec.long_name == "json") {
          json = true;
        }
      },
      [&](std::string_view p) noexcept { pos.push_back(p); });

  if (!parsed) {
    if (parsed.error().kind == erebus::cli::CliErrorKind::Help) {
      print_help("orbis shrink <img...> --size SIZE [--truncate]", "Shrink an Orbis volume.",
                 kFlags);
      return ExitCode::Ok;
    }

    print_cli_error(parsed.error());
    return ExitCode::Error;
  }

  if (!size_s) {
    print_err("orbis: shrink requires --size\n");
    return ExitCode::Error;
  }

  auto target_bytes = parse_size_or_fail(*size_s);
  if (!target_bytes) {
    return target_bytes.error();
  }

  std::uint64_t off = 0;
  if (offset_s) {
    auto v = parse_size_or_fail(*offset_s);
    if (!v) {
      return v.error();
    }

    off = *v;
  }

  auto devs = collect_devices(pos, extra_devs, false, off, 0);
  if (!devs) {
    return devs.error();
  }

  SessionOptions sopts{};
  sopts.devices = std::move(*devs);
  sopts.json = json;
  sopts.allow_locked = true;
  sopts.prompt_if_encrypted = false;

  auto sess = Session::open(sopts);
  if (!sess) {
    return sess.error();
  }

  const std::uint64_t new_blocks = *target_bytes / orbis::BLOCK_SIZE;
  auto res = sess->vol().shrink_volume(new_blocks);
  if (!res) {
    print_fs_error("shrink failed", res.error());
    return exit_code_for(res.error());
  }

  if (ExitCode ec = sess->finish(); ec != ExitCode::Ok) {
    return ec;
  }

  if (truncate_file) {
    const auto* di = sess->disk().device_info(0);
    if (di != nullptr && !di->is_block_dev && di->base_offset == 0) {
      if (auto rs = sess->disk().resize_file(0, res->new_total_blocks * orbis::BLOCK_SIZE); !rs) {
        print_disk_error(di->path, rs.error());
        return exit_code_for(rs.error().fs_err);
      }
    }
  }

  if (json) {
    JsonWriter jw{};
    jw.begin_object();
    jw.field_u64("old_total_blocks", res->old_total_blocks);
    jw.field_u64("new_total_blocks", res->new_total_blocks);
    jw.field_u64("extents_relocated", res->extents_relocated);
    jw.field_u64("blocks_relocated", res->blocks_relocated);
    jw.field_u64("metadata_nodes_relocated", res->metadata_nodes_relocated);
    jw.end_object();
    jw.print();
  } else {
    char buf[256]{};
    std::snprintf(buf, sizeof(buf), "shrink: %llu -> %llu blocks (relocated %llu blocks)\n",
                  static_cast<unsigned long long>(res->old_total_blocks),
                  static_cast<unsigned long long>(res->new_total_blocks),
                  static_cast<unsigned long long>(res->blocks_relocated));
    print_out(buf);
  }

  return ExitCode::Ok;
}

ExitCode cmd_rotate_kek(CmdArgs args) noexcept {
  static constexpr FlagSpec kFlags[] = {
      {"dev", 'd', FlagKind::RepeatValue, "PATH", "Additional pool device"},
      {"offset", 'o', FlagKind::Value, "BYTES", "Partition byte offset"},
      {"size", 's', FlagKind::Value, "BYTES", "Partition byte length"},
      {"old-key-file", '\0', FlagKind::Value, "PATH", "Current KEK file"},
      {"old-key-fd", '\0', FlagKind::Value, "FD", "Current KEK fd"},
      {"new-key-file", '\0', FlagKind::Value, "PATH", "New KEK file"},
      {"new-key-fd", '\0', FlagKind::Value, "FD", "New KEK fd"},
      {"json", '\0', FlagKind::Bool, "", "Emit JSON output"},
  };

  std::vector<std::string_view> pos{}, extra_devs{};
  std::optional<std::string_view> offset_s{}, size_s{}, old_kf{}, old_fd_s{}, new_kf{}, new_fd_s{};
  bool json = false;

  auto parsed = erebus::cli::parse_args(
      args, kFlags,
      [&](const FlagSpec& spec, std::string_view val) noexcept {
        if (spec.long_name == "dev") {
          extra_devs.push_back(val);
        } else if (spec.long_name == "offset") {
          offset_s = val;
        } else if (spec.long_name == "size") {
          size_s = val;
        } else if (spec.long_name == "old-key-file") {
          old_kf = val;
        } else if (spec.long_name == "old-key-fd") {
          old_fd_s = val;
        } else if (spec.long_name == "new-key-file") {
          new_kf = val;
        } else if (spec.long_name == "new-key-fd") {
          new_fd_s = val;
        } else if (spec.long_name == "json") {
          json = true;
        }
      },
      [&](std::string_view p) noexcept { pos.push_back(p); });

  if (!parsed) {
    if (parsed.error().kind == erebus::cli::CliErrorKind::Help) {
      print_help("orbis rotate-kek <img...> [options]", "Rotate volume KEK.", kFlags);
      return ExitCode::Ok;
    }

    print_cli_error(parsed.error());
    return ExitCode::Error;
  }

  std::uint64_t off = 0, sz = 0;
  if (offset_s) {
    auto v = parse_size_or_fail(*offset_s);
    if (!v) {
      return v.error();
    }

    off = *v;
  }

  if (size_s) {
    auto v = parse_size_or_fail(*size_s);
    if (!v) {
      return v.error();
    }

    sz = *v;
  }

  auto old_fd = parse_fd_opt(old_fd_s);
  auto new_fd = parse_fd_opt(new_fd_s);
  if (!old_fd) {
    return old_fd.error();
  }

  if (!new_fd) {
    return new_fd.error();
  }

  auto old_key = load_key(old_kf, *old_fd, "Current KEK (hex or 32 bytes): ");
  if (!old_key) {
    return old_key.error();
  }

  auto new_key = load_key(new_kf, *new_fd, "New KEK (hex or 32 bytes): ");
  if (!new_key) {
    return new_key.error();
  }

  auto devs = collect_devices(pos, extra_devs, false, off, sz);
  if (!devs) {
    return devs.error();
  }

  SessionOptions sopts{};
  sopts.devices = std::move(*devs);
  sopts.json = json;
  sopts.allow_locked = true;
  sopts.prompt_if_encrypted = false;

  auto sess = Session::open(sopts);
  if (!sess) {
    return sess.error();
  }

  if (auto u = sess->vol().unlock_volume(old_key->key); !u) {
    print_fs_error("unlock failed", u.error());
    return exit_code_for(u.error());
  }

  auto res = sess->vol().rotate_kek(old_key->key, new_key->key);
  old_key->wipe();
  new_key->wipe();
  if (!res) {
    print_fs_error("rotate-kek failed", res.error());
    return exit_code_for(res.error());
  }

  if (ExitCode ec = sess->finish(); ec != ExitCode::Ok) {
    return ec;
  }

  if (json) {
    JsonWriter jw{};
    jw.begin_object();
    jw.field_bool("ok", true);
    jw.field_u64("kek_epoch", sess->vol().superblock().crypto.kek_epoch);
    jw.field_u64("key_epoch", sess->vol().superblock().crypto.key_epoch);
    jw.end_object();
    jw.print();
  } else {
    char buf[128]{};
    std::snprintf(buf, sizeof(buf), "rotate-kek: OK (kek_epoch=%u)\n",
                  sess->vol().superblock().crypto.kek_epoch);
    print_out(buf);
  }

  return ExitCode::Ok;
}
}  // namespace orbis_cli
