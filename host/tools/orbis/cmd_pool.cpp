module;

#include <sys/stat.h>

#include <cstdint>
#include <cstdio>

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

[[nodiscard]] std::expected<orbis::DeviceTier, ExitCode> parse_tier(std::string_view s) noexcept {
  if (s == "nvme") {
    return orbis::DeviceTier::NvmeFast;
  }

  if (s == "zns") {
    return orbis::DeviceTier::ZnsZone;
  }

  if (s == "hdd") {
    return orbis::DeviceTier::CapacityHdd;
  }

  if (s == "s3") {
    return orbis::DeviceTier::ObjectS3;
  }

  print_err("orbis: invalid tier (expected nvme|zns|hdd|s3): ");
  print_err(s);
  print_err("\n");
  return std::unexpected(ExitCode::Error);
}

[[nodiscard]] std::expected<orbis::DeviceState, ExitCode> parse_dev_state(
    std::string_view s) noexcept {
  if (s == "online") {
    return orbis::DeviceState::Online;
  }

  if (s == "degraded") {
    return orbis::DeviceState::Degraded;
  }

  if (s == "draining") {
    return orbis::DeviceState::Draining;
  }

  if (s == "offline") {
    return orbis::DeviceState::Offline;
  }

  print_err("orbis: invalid device state (expected online|degraded|draining|offline): ");
  print_err(s);
  print_err("\n");
  return std::unexpected(ExitCode::Error);
}

[[nodiscard]] std::expected<std::vector<host::FileDeviceSpec>, ExitCode> make_pool_devs(
    std::string_view img, const std::vector<std::string_view>& extra, bool ro,
    std::optional<std::string_view> off_s, std::optional<std::string_view> sz_s) noexcept {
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

  std::vector<host::FileDeviceSpec> out{};
  out.push_back({img, ro, off, sz});
  for (std::string_view d : extra) out.push_back({d, ro, 0, 0});
  return out;
}
}  // namespace

ExitCode cmd_dev(CmdArgs args) noexcept {
  static constexpr FlagSpec kFlags[] = {
      {"dev", 'd', FlagKind::RepeatValue, "PATH", "Additional attached pool device"},
      {"tier", '\0', FlagKind::Value, "TIER", "Device tier for add (nvme|zns|hdd|s3)"},
      {"size", 's', FlagKind::Value, "SIZE", "Create/truncate new device image (for add)"},
      {"offset", 'o', FlagKind::Value, "BYTES", "Partition byte offset"},
      {"max-blocks", '\0', FlagKind::Value, "N", "Max blocks to evacuate (0 = all)"},
      {"json", '\0', FlagKind::Bool, "", "Emit JSON output"},
  };

  if (args.empty() || std::string_view{args[0]} == "-h" || std::string_view{args[0]} == "--help") {
    print_help("orbis dev <list|add|evacuate|remove|state> <img> [args...] [options]",
               "Manage Orbis multi-device pools.", kFlags);
    return args.empty() ? ExitCode::Error : ExitCode::Ok;
  }

  const std::string_view sub{args[0]};
  std::vector<std::string_view> pos{}, extra_devs{};
  std::optional<std::string_view> tier_s{}, sz_s{}, off_s{}, max_blk_s{};
  bool json = false;

  auto parsed = erebus::cli::parse_args(
      args.subspan(1), kFlags,
      [&](const FlagSpec& spec, std::string_view val) noexcept {
        if (spec.long_name == "dev") {
          extra_devs.push_back(val);
        } else if (spec.long_name == "tier") {
          tier_s = val;
        } else if (spec.long_name == "size") {
          sz_s = val;
        } else if (spec.long_name == "offset") {
          off_s = val;
        } else if (spec.long_name == "max-blocks") {
          max_blk_s = val;
        } else if (spec.long_name == "json") {
          json = true;
        }
      },
      [&](std::string_view p) noexcept { pos.push_back(p); });
  if (!parsed) {
    if (parsed.error().kind == erebus::cli::CliErrorKind::Help) {
      print_help("orbis dev <list|add|evacuate|remove|state> <img> [args...] [options]",
                 "Manage Orbis multi-device pools.", kFlags);
      return ExitCode::Ok;
    }

    print_cli_error(parsed.error());
    return ExitCode::Error;
  }

  if (pos.empty()) {
    print_err("orbis: dev requires an image path\n");
    return ExitCode::Error;
  }

  const bool ro = (sub == "list");
  auto devs = make_pool_devs(pos[0], extra_devs, ro, off_s, std::nullopt);
  if (!devs) {
    return devs.error();
  }

  auto sess = Session::open({*devs, ro, std::nullopt, std::nullopt, json, true, false});
  if (!sess) {
    return sess.error();
  }

  if (sub == "list") {
    JsonWriter jw{};
    if (json) {
      jw.begin_array();
    }

    sess->vol().for_each_device([&](const orbis::DeviceDescriptor& d) noexcept {
      const std::string uuid = format_uuid(d.dev_uuid);
      if (json) {
        jw.begin_object();
        jw.field_u64("device_id", d.device_id);
        jw.field_str("tier", tier_name(d.tier));
        jw.field_str("state", device_state_name(d.state));
        jw.field_u64("total_blocks", d.total_blocks);
        jw.field_u64("allocated_blocks", d.allocated_blocks);
        jw.field_u64("sector_size", d.sector_size);
        jw.field_str("uuid", uuid);
        jw.end_object();
      } else {
        char buf[256]{};
        std::snprintf(
            buf, sizeof(buf), "dev%-3u  tier=%-4.*s state=%-8.*s blocks=%llu/%llu uuid=%s\n",
            d.device_id, static_cast<int>(tier_name(d.tier).size()), tier_name(d.tier).data(),
            static_cast<int>(device_state_name(d.state).size()), device_state_name(d.state).data(),
            static_cast<unsigned long long>(d.allocated_blocks),
            static_cast<unsigned long long>(d.total_blocks), uuid.c_str());
        print_out(buf);
      }

      return true;
    });
    if (json) {
      jw.end_array();
      jw.print();
    }

    return ExitCode::Ok;
  }

  if (sub == "add") {
    if (pos.size() < 2) {
      print_err("orbis: dev add requires <img> <new-dev-img>\n");
      return ExitCode::Error;
    }

    const std::string_view new_path = pos[1];
    orbis::DeviceTier tier = orbis::DeviceTier::NvmeFast;
    if (tier_s) {
      auto t = parse_tier(*tier_s);
      if (!t) {
        return t.error();
      }

      tier = *t;
    }

    std::uint64_t new_size = 0;
    if (sz_s) {
      auto v = parse_size_or_fail(*sz_s);
      if (!v) {
        return v.error();
      }

      new_size = *v;
    }

    struct stat st{};
    std::string np{new_path};
    if (::stat(np.c_str(), &st) != 0) {
      if (new_size == 0) {
        print_err("orbis: new device image does not exist and --size was not specified\n");
        return ExitCode::Error;
      }

      if (auto cr = host::FileDisk::create_image_file(new_path, new_size, true); !cr) {
        print_disk_error(new_path, cr.error());
        return exit_code_for(cr.error().fs_err);
      }
    }

    std::uint16_t next_id = 1;
    while (sess->vol().device_descriptor(next_id).has_value() &&
           next_id < std::numeric_limits<std::uint16_t>::max()) {
      ++next_id;
    }

    if (next_id == std::numeric_limits<std::uint16_t>::max()) {
      print_err("orbis: no free device IDs\n");
      return ExitCode::Error;
    }

    std::uint64_t goff = 0, gsz = 0;
    (void)host::FileDisk::detect_orbis_gpt_partition(new_path, goff, gsz);
    if (auto ad = sess->disk().add_device_at(next_id, {new_path, false, goff, gsz}); !ad) {
      print_disk_error(new_path, ad.error());
      return exit_code_for(ad.error().fs_err);
    }

    const auto* di = sess->disk().device_info(next_id);
    orbis::DeviceDescriptor desc{};
    desc.device_id = next_id;
    desc.tier = tier;
    desc.state = orbis::DeviceState::Online;
    desc.sector_size = di->sec_sz;
    desc.total_blocks = di->total_bytes / orbis::BLOCK_SIZE;
    sess->rt().fill_random(desc.dev_uuid);

    if (auto r = sess->vol().register_device(desc); !r) {
      print_fs_error("register_device failed", r.error());
      return exit_code_for(r.error());
    }

    if (ExitCode ec = sess->finish(); ec != ExitCode::Ok) {
      return ec;
    }

    if (json) {
      JsonWriter jw{};
      jw.begin_object();
      jw.field_u64("device_id", desc.device_id);
      jw.field_str("tier", tier_name(desc.tier));
      jw.field_u64("total_blocks", desc.total_blocks);
      jw.field_str("uuid", format_uuid(desc.dev_uuid));
      jw.end_object();
      jw.print();
    } else {
      char buf[160]{};
      std::snprintf(buf, sizeof(buf), "added device %u (%.*s, %llu blocks)\n", desc.device_id,
                    static_cast<int>(tier_name(desc.tier).size()), tier_name(desc.tier).data(),
                    static_cast<unsigned long long>(desc.total_blocks));
      print_out(buf);
    }

    return ExitCode::Ok;
  }

  if (sub == "evacuate") {
    if (pos.size() < 2) {
      print_err("orbis: dev evacuate requires <img> <dev-id>\n");
      return ExitCode::Error;
    }

    auto dev_id = parse_u64_or_fail(pos[1]);
    if (!dev_id || *dev_id > std::numeric_limits<std::uint16_t>::max()) {
      return ExitCode::Error;
    }

    std::uint64_t max_blk = 0;
    if (max_blk_s) {
      auto v = parse_u64_or_fail(*max_blk_s);
      if (!v) {
        return v.error();
      }

      max_blk = *v;
    }

    auto ev = sess->vol().evacuate_device(static_cast<std::uint16_t>(*dev_id), max_blk);
    if (!ev) {
      print_fs_error("dev evacuate failed", ev.error());
      return exit_code_for(ev.error());
    }

    if (ExitCode ec = sess->finish(); ec != ExitCode::Ok) {
      return ec;
    }

    if (json) {
      JsonWriter jw{};
      jw.begin_object();
      jw.field_u64("device_id", ev->device_id);
      jw.field_u64("extents_relocated", ev->extents_relocated);
      jw.field_u64("blocks_relocated", ev->blocks_relocated);
      jw.field_u64("remaining_extents", ev->remaining_extents);
      jw.field_bool("completed", ev->completed);
      jw.end_object();
      jw.print();
    } else {
      char buf[200]{};
      std::snprintf(buf, sizeof(buf),
                    "evacuate dev%u: extents=%llu blocks=%llu remaining=%llu completed=%s\n",
                    ev->device_id, static_cast<unsigned long long>(ev->extents_relocated),
                    static_cast<unsigned long long>(ev->blocks_relocated),
                    static_cast<unsigned long long>(ev->remaining_extents),
                    ev->completed ? "yes" : "no");
      print_out(buf);
    }

    return ExitCode::Ok;
  }

  if (sub == "remove") {
    if (pos.size() < 2) {
      print_err("orbis: dev remove requires <img> <dev-id>\n");
      return ExitCode::Error;
    }

    auto dev_id = parse_u64_or_fail(pos[1]);
    if (!dev_id || *dev_id > std::numeric_limits<std::uint16_t>::max()) {
      return ExitCode::Error;
    }

    if (auto rm = sess->vol().remove_device(static_cast<std::uint16_t>(*dev_id)); !rm) {
      print_fs_error("dev remove failed", rm.error());
      return exit_code_for(rm.error());
    }

    if (ExitCode ec = sess->finish(); ec != ExitCode::Ok) {
      return ec;
    }

    if (json) {
      JsonWriter jw{};
      jw.begin_object();
      jw.field_bool("ok", true);
      jw.field_u64("removed_device_id", *dev_id);
      jw.end_object();
      jw.print();
    } else {
      char buf[96]{};
      std::snprintf(buf, sizeof(buf), "removed device %llu\n",
                    static_cast<unsigned long long>(*dev_id));
      print_out(buf);
    }

    return ExitCode::Ok;
  }

  if (sub == "state") {
    if (pos.size() < 3) {
      print_err("orbis: dev state requires <img> <dev-id> <online|degraded|draining|offline>\n");
      return ExitCode::Error;
    }

    auto dev_id = parse_u64_or_fail(pos[1]);
    if (!dev_id || *dev_id > std::numeric_limits<std::uint16_t>::max()) {
      return ExitCode::Error;
    }

    auto st = parse_dev_state(pos[2]);
    if (!st) {
      return st.error();
    }

    if (auto r = sess->vol().set_device_state(static_cast<std::uint16_t>(*dev_id), *st); !r) {
      print_fs_error("dev state failed", r.error());
      return exit_code_for(r.error());
    }

    if (ExitCode ec = sess->finish(); ec != ExitCode::Ok) {
      return ec;
    }

    if (json) {
      JsonWriter jw{};
      jw.begin_object();
      jw.field_u64("device_id", *dev_id);
      jw.field_str("state", device_state_name(*st));
      jw.end_object();
      jw.print();
    } else {
      print_out("device state updated\n");
    }

    return ExitCode::Ok;
  }

  print_err("orbis: unknown dev subcommand: ");
  print_err(sub);
  print_err("\n");
  return ExitCode::Error;
}

ExitCode cmd_gc(CmdArgs args) noexcept {
  static constexpr FlagSpec kFlags[] = {
      {"dev", 'd', FlagKind::RepeatValue, "PATH", "Additional pool device"},
      {"min-free", '\0', FlagKind::Value, "PCT", "Minimum free percent threshold"},
      {"max-segments", '\0', FlagKind::Value, "N", "Maximum segments to evacuate"},
      {"budget", '\0', FlagKind::Value, "BLOCKS", "Max blocks to relocate"},
      {"device", '\0', FlagKind::Value, "ID", "Target device ID"},
      {"no-metadata", '\0', FlagKind::Bool, "", "Skip relocating metadata nodes"},
      {"offset", 'o', FlagKind::Value, "BYTES", "Partition byte offset"},
      {"json", '\0', FlagKind::Bool, "", "Emit JSON output"},
  };

  std::vector<std::string_view> pos{}, extra_devs{};
  std::optional<std::string_view> min_free_s{}, max_seg_s{}, budget_s{}, dev_id_s{}, off_s{};
  bool no_meta = false, json = false;

  auto parsed = erebus::cli::parse_args(
      args, kFlags,
      [&](const FlagSpec& spec, std::string_view val) noexcept {
        if (spec.long_name == "dev") {
          extra_devs.push_back(val);
        } else if (spec.long_name == "min-free") {
          min_free_s = val;
        } else if (spec.long_name == "max-segments") {
          max_seg_s = val;
        } else if (spec.long_name == "budget") {
          budget_s = val;
        } else if (spec.long_name == "device") {
          dev_id_s = val;
        } else if (spec.long_name == "no-metadata") {
          no_meta = true;
        } else if (spec.long_name == "offset") {
          off_s = val;
        } else if (spec.long_name == "json") {
          json = true;
        }
      },
      [&](std::string_view p) noexcept { pos.push_back(p); });
  if (!parsed) {
    if (parsed.error().kind == erebus::cli::CliErrorKind::Help) {
      print_help("orbis gc <img...> [options]", "Run segment garbage collection.", kFlags);
      return ExitCode::Ok;
    }

    print_cli_error(parsed.error());
    return ExitCode::Error;
  }

  if (pos.empty()) {
    print_err("orbis: gc requires an image path\n");
    return ExitCode::Error;
  }

  auto devs = make_pool_devs(pos[0], extra_devs, false, off_s, std::nullopt);
  if (!devs) {
    return devs.error();
  }

  orbis::GcOptions gopts{};
  gopts.relocate_metadata = !no_meta;
  gopts.checkpoint = true;
  if (min_free_s) {
    auto v = parse_u64_or_fail(*min_free_s);
    if (!v || *v > 100) {
      return ExitCode::Error;
    }

    gopts.min_free_percent = static_cast<std::uint8_t>(*v);
  }

  if (max_seg_s) {
    auto v = parse_u64_or_fail(*max_seg_s);
    if (!v || *v > std::numeric_limits<std::uint32_t>::max()) {
      return ExitCode::Error;
    }

    gopts.max_segments = static_cast<std::uint32_t>(*v);
  }

  if (budget_s) {
    auto v = parse_u64_or_fail(*budget_s);
    if (!v || *v > std::numeric_limits<std::uint32_t>::max()) {
      return ExitCode::Error;
    }

    gopts.max_relocate_blocks = static_cast<std::uint32_t>(*v);
  }

  if (dev_id_s) {
    auto v = parse_u64_or_fail(*dev_id_s);
    if (!v || *v > std::numeric_limits<std::uint16_t>::max()) {
      return ExitCode::Error;
    }

    gopts.device_id = static_cast<std::uint16_t>(*v);
  }

  auto sess = Session::open({*devs, false, std::nullopt, std::nullopt, json, true, false});
  if (!sess) {
    return sess.error();
  }

  auto res = sess->vol().gc_segments(gopts);
  if (!res) {
    print_fs_error("gc failed", res.error());
    return exit_code_for(res.error());
  }

  if (ExitCode ec = sess->finish(); ec != ExitCode::Ok) {
    return ec;
  }

  if (json) {
    JsonWriter jw{};
    jw.begin_object();
    jw.field_u64("segments_scanned", res->segments_scanned);
    jw.field_u64("segments_evacuated", res->segments_evacuated);
    jw.field_u64("extents_relocated", res->extents_relocated);
    jw.field_u64("blocks_relocated", res->blocks_relocated);
    jw.field_u64("metadata_nodes_relocated", res->metadata_nodes_relocated);
    jw.field_bool("budget_exhausted", res->budget_exhausted);
    jw.end_object();
    jw.print();
  } else {
    char buf[256]{};
    std::snprintf(buf, sizeof(buf),
                  "gc: scanned=%llu evacuated=%llu extents=%llu blocks=%llu meta=%llu\n",
                  static_cast<unsigned long long>(res->segments_scanned),
                  static_cast<unsigned long long>(res->segments_evacuated),
                  static_cast<unsigned long long>(res->extents_relocated),
                  static_cast<unsigned long long>(res->blocks_relocated),
                  static_cast<unsigned long long>(res->metadata_nodes_relocated));
    print_out(buf);
  }

  return ExitCode::Ok;
}

ExitCode cmd_dedup(CmdArgs args) noexcept {
  static constexpr FlagSpec kFlags[] = {
      {"dev", 'd', FlagKind::RepeatValue, "PATH", "Additional pool device"},
      {"inode", 'i', FlagKind::Value, "ID", "Deduplicate single inode"},
      {"path", 'p', FlagKind::Value, "PATH", "Deduplicate file at path"},
      {"max-extents", '\0', FlagKind::Value, "N", "Max extents to scan"},
      {"offset", 'o', FlagKind::Value, "BYTES", "Partition byte offset"},
      {"key-file", '\0', FlagKind::Value, "PATH", "KEK file"},
      {"key-fd", '\0', FlagKind::Value, "FD", "KEK fd"},
      {"json", '\0', FlagKind::Bool, "", "Emit JSON output"},
  };

  std::vector<std::string_view> pos{}, extra_devs{};
  std::optional<std::string_view> ino_s{}, path_s{}, max_s{}, off_s{}, kf{}, kfd_s{};
  bool json = false;
  auto parsed = erebus::cli::parse_args(
      args, kFlags,
      [&](const FlagSpec& spec, std::string_view val) noexcept {
        if (spec.long_name == "dev") {
          extra_devs.push_back(val);
        } else if (spec.long_name == "inode") {
          ino_s = val;
        } else if (spec.long_name == "path") {
          path_s = val;
        } else if (spec.long_name == "max-extents") {
          max_s = val;
        } else if (spec.long_name == "offset") {
          off_s = val;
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
      print_help("orbis dedup <img...> [options]", "Run opt-in deduplication scan.", kFlags);
      return ExitCode::Ok;
    }

    print_cli_error(parsed.error());
    return ExitCode::Error;
  }

  if (pos.empty()) {
    print_err("orbis: dedup requires an image path\n");
    return ExitCode::Error;
  }

  auto kfd = parse_fd_opt(kfd_s);
  if (!kfd) {
    return kfd.error();
  }

  auto devs = make_pool_devs(pos[0], extra_devs, false, off_s, std::nullopt);
  if (!devs) {
    return devs.error();
  }

  std::uint32_t max_ext = 64;
  if (max_s) {
    auto v = parse_u64_or_fail(*max_s);
    if (!v || *v > std::numeric_limits<std::uint32_t>::max()) {
      return ExitCode::Error;
    }

    max_ext = static_cast<std::uint32_t>(*v);
  }

  auto sess = Session::open({*devs, false, kf, *kfd, json, false, true});
  if (!sess) {
    return sess.error();
  }

  orbis::Result<orbis::DedupStats> res{};
  if (ino_s) {
    auto v = parse_u64_or_fail(*ino_s);
    if (!v) {
      return v.error();
    }

    res = sess->vol().dedup_inode(*v, max_ext);
  } else if (path_s) {
    auto ino = resolve_orbis_path(sess->vol(), *path_s);
    if (!ino) {
      print_fs_error("dedup lookup failed", ino.error());
      return exit_code_for(ino.error());
    }

    res = sess->vol().dedup_inode(*ino, max_ext);
  } else {
    res = sess->vol().dedup_scan_and_merge(max_ext);
  }

  if (!res) {
    print_fs_error("dedup failed", res.error());
    return exit_code_for(res.error());
  }

  if (ExitCode ec = sess->finish(); ec != ExitCode::Ok) {
    return ec;
  }

  if (json) {
    JsonWriter jw{};
    jw.begin_object();
    jw.field_u64("extents_scanned", res->extents_scanned);
    jw.field_u64("extents_deduped", res->extents_deduped);
    jw.field_u64("blocks_saved", res->blocks_saved);
    jw.field_u64("hints_recorded", res->hints_recorded);
    jw.end_object();
    jw.print();
  } else {
    char buf[192]{};
    std::snprintf(buf, sizeof(buf),
                  "dedup: scanned=%llu deduped=%llu blocks_saved=%llu hints=%llu\n",
                  static_cast<unsigned long long>(res->extents_scanned),
                  static_cast<unsigned long long>(res->extents_deduped),
                  static_cast<unsigned long long>(res->blocks_saved),
                  static_cast<unsigned long long>(res->hints_recorded));
    print_out(buf);
  }

  return ExitCode::Ok;
}

ExitCode cmd_migrate_tiers(CmdArgs args) noexcept {
  static constexpr FlagSpec kFlags[] = {
      {"dev", 'd', FlagKind::RepeatValue, "PATH", "Additional pool device"},
      {"max-extents", '\0', FlagKind::Value, "N", "Max extents to migrate"},
      {"max-blocks", '\0', FlagKind::Value, "N", "Max blocks to migrate"},
      {"offset", 'o', FlagKind::Value, "BYTES", "Partition byte offset"},
      {"json", '\0', FlagKind::Bool, "", "Emit JSON output"},
  };

  std::vector<std::string_view> pos{}, extra_devs{};
  std::optional<std::string_view> max_ext_s{}, max_blk_s{}, off_s{};
  bool json = false;
  auto parsed = erebus::cli::parse_args(
      args, kFlags,
      [&](const FlagSpec& spec, std::string_view val) noexcept {
        if (spec.long_name == "dev") {
          extra_devs.push_back(val);
        } else if (spec.long_name == "max-extents") {
          max_ext_s = val;
        } else if (spec.long_name == "max-blocks") {
          max_blk_s = val;
        } else if (spec.long_name == "offset") {
          off_s = val;
        } else if (spec.long_name == "json") {
          json = true;
        }
      },
      [&](std::string_view p) noexcept { pos.push_back(p); });
  if (!parsed) {
    if (parsed.error().kind == erebus::cli::CliErrorKind::Help) {
      print_help("orbis migrate-tiers <img...> [options]", "Migrate extents across storage tiers.",
                 kFlags);
      return ExitCode::Ok;
    }

    print_cli_error(parsed.error());
    return ExitCode::Error;
  }

  if (pos.empty()) {
    print_err("orbis: migrate-tiers requires an image path\n");
    return ExitCode::Error;
  }

  auto devs = make_pool_devs(pos[0], extra_devs, false, off_s, std::nullopt);
  if (!devs) {
    return devs.error();
  }

  orbis::TierMigrateOptions opts{};
  if (max_ext_s) {
    auto v = parse_u64_or_fail(*max_ext_s);
    if (!v || *v > std::numeric_limits<std::uint32_t>::max()) {
      return ExitCode::Error;
    }

    opts.max_extents = static_cast<std::uint32_t>(*v);
  }

  if (max_blk_s) {
    auto v = parse_u64_or_fail(*max_blk_s);
    if (!v || *v > std::numeric_limits<std::uint32_t>::max()) {
      return ExitCode::Error;
    }

    opts.max_blocks = static_cast<std::uint32_t>(*v);
  }

  auto sess = Session::open({*devs, false, std::nullopt, std::nullopt, json, true, false});
  if (!sess) {
    return sess.error();
  }

  auto res = sess->vol().migrate_tiers(opts);
  if (!res) {
    print_fs_error("migrate-tiers failed", res.error());
    return exit_code_for(res.error());
  }

  if (ExitCode ec = sess->finish(); ec != ExitCode::Ok) {
    return ec;
  }

  if (json) {
    JsonWriter jw{};
    jw.begin_object();
    jw.field_u64("extents_scanned", res->extents_scanned);
    jw.field_u64("extents_promoted", res->extents_promoted);
    jw.field_u64("extents_demoted", res->extents_demoted);
    jw.field_u64("blocks_migrated", res->blocks_migrated);
    jw.end_object();
    jw.print();
  } else {
    char buf[192]{};
    std::snprintf(buf, sizeof(buf),
                  "migrate-tiers: scanned=%llu promoted=%llu demoted=%llu blocks=%llu\n",
                  static_cast<unsigned long long>(res->extents_scanned),
                  static_cast<unsigned long long>(res->extents_promoted),
                  static_cast<unsigned long long>(res->extents_demoted),
                  static_cast<unsigned long long>(res->blocks_migrated));
    print_out(buf);
  }

  return ExitCode::Ok;
}
}  // namespace orbis_cli
