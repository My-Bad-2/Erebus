module;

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

[[nodiscard]] std::expected<std::vector<host::FileDeviceSpec>, ExitCode> make_devs(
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

ExitCode cmd_snap(CmdArgs args) noexcept {
  static constexpr FlagSpec kFlags[] = {
      {"dev", 'd', FlagKind::RepeatValue, "PATH", "Additional pool device"},
      {"parent", 'p', FlagKind::Value, "ID", "Parent snapshot ID (for create)"},
      {"offset", 'o', FlagKind::Value, "BYTES", "Partition byte offset"},
      {"size", 's', FlagKind::Value, "BYTES", "Partition byte length"},
      {"key-file", '\0', FlagKind::Value, "PATH", "KEK file"},
      {"key-fd", '\0', FlagKind::Value, "FD", "KEK fd"},
      {"json", '\0', FlagKind::Bool, "", "Emit JSON output"},
  };

  if (args.empty() || std::string_view{args[0]} == "-h" || std::string_view{args[0]} == "--help") {
    print_help("orbis snap <list|create|stat|delete|extract> <img> [args...] [options]",
               "Manage Orbis snapshots.", kFlags);
    return args.empty() ? ExitCode::Error : ExitCode::Ok;
  }

  const std::string_view sub{args[0]};
  std::vector<std::string_view> pos{}, extra_devs{};
  std::optional<std::string_view> parent_s{}, off_s{}, sz_s{}, kf{}, kfd_s{};
  bool json = false;

  auto parsed = erebus::cli::parse_args(
      args.subspan(1), kFlags,
      [&](const FlagSpec& spec, std::string_view val) noexcept {
        if (spec.long_name == "dev") {
          extra_devs.push_back(val);
        } else if (spec.long_name == "parent") {
          parent_s = val;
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
      print_help("orbis snap <list|create|stat|delete|extract> <img> [args...] [options]",
                 "Manage Orbis snapshots.", kFlags);
      return ExitCode::Ok;
    }

    print_cli_error(parsed.error());
    return ExitCode::Error;
  }

  if (pos.empty()) {
    print_err("orbis: snap requires an image path\n");
    return ExitCode::Error;
  }

  auto kfd = parse_fd_opt(kfd_s);
  if (!kfd) {
    return kfd.error();
  }

  const bool ro = (sub == "list" || sub == "stat" || sub == "extract");
  auto devs = make_devs(pos[0], extra_devs, ro, off_s, sz_s);
  if (!devs) {
    return devs.error();
  }

  const bool need_unlock = (sub == "extract");
  auto sess = Session::open({*devs, ro, kf, *kfd, json, !need_unlock, need_unlock});
  if (!sess) {
    return sess.error();
  }

  if (sub == "list") {
    JsonWriter jw{};
    if (json) {
      jw.begin_array();
    }

    auto r = sess->vol().list_snapshots([&](const orbis::SnapshotView& sv) noexcept {
      if (json) {
        jw.begin_object();
        jw.field_u64("snap_id", sv.snap_id);
        jw.field_u64("parent_snap_id", sv.parent_snap_id);
        jw.field_str("name", sv.name);
        jw.field_u64("created_gen", sv.created_gen);
        jw.field_u64("created_extent_gen", sv.created_extent_gen);
        jw.field_u64("created_ns", sv.created_ns);
        jw.field_u64("flags", sv.flags);
        jw.end_object();
      } else {
        char buf[256]{};
        std::snprintf(buf, sizeof(buf), "%4u  parent=%-4u gen=%-6llu name=%.*s\n", sv.snap_id,
                      sv.parent_snap_id, static_cast<unsigned long long>(sv.created_gen),
                      static_cast<int>(sv.name.size()), sv.name.data());
        print_out(buf);
      }

      return true;
    });
    if (!r) {
      print_fs_error("snap list failed", r.error());
      return exit_code_for(r.error());
    }

    if (json) {
      jw.end_array();
      jw.print();
    }

    return ExitCode::Ok;
  }

  if (sub == "create") {
    if (pos.size() < 2) {
      print_err("orbis: snap create requires <img> <name>\n");
      return ExitCode::Error;
    }

    std::uint32_t parent_id = 0;
    if (parent_s) {
      auto v = parse_u64_or_fail(*parent_s);
      if (!v || *v > std::numeric_limits<std::uint32_t>::max()) {
        return ExitCode::Error;
      }

      parent_id = static_cast<std::uint32_t>(*v);
    }

    auto sid = sess->vol().create_snapshot(pos[1], parent_id);
    if (!sid) {
      print_fs_error("snap create failed", sid.error());
      return exit_code_for(sid.error());
    }

    if (ExitCode ec = sess->finish(); ec != ExitCode::Ok) {
      return ec;
    }

    if (json) {
      JsonWriter jw{};
      jw.begin_object();
      jw.field_u64("snap_id", *sid);
      jw.field_str("name", pos[1]);
      jw.field_u64("parent_snap_id", parent_id);
      jw.end_object();
      jw.print();
    } else {
      char buf[128]{};
      std::snprintf(buf, sizeof(buf), "snapshot created: id=%u name=%.*s\n", *sid,
                    static_cast<int>(pos[1].size()), pos[1].data());
      print_out(buf);
    }

    return ExitCode::Ok;
  }

  if (sub == "stat") {
    if (pos.size() < 2) {
      print_err("orbis: snap stat requires <img> <id-or-name>\n");
      return ExitCode::Error;
    }

    auto sid = resolve_snapshot_id(sess->vol(), pos[1]);
    if (!sid) {
      print_fs_error("snap stat failed", sid.error());
      return exit_code_for(sid.error());
    }

    auto sv = sess->vol().stat_snapshot(*sid);
    if (!sv) {
      print_fs_error("snap stat failed", sv.error());
      return exit_code_for(sv.error());
    }

    const std::string_view nm = ulib::bounded_cstr(sv->name);
    if (json) {
      JsonWriter jw{};
      jw.begin_object();
      jw.field_u64("snap_id", sv->snap_id);
      jw.field_u64("parent_snap_id", sv->parent_snap_id);
      jw.field_str("name", nm);
      jw.field_u64("created_gen", sv->created_gen);
      jw.field_u64("created_extent_gen", sv->created_extent_gen);
      jw.field_u64("created_ns", sv->created_ns);
      jw.field_u64("flags", sv->flags);
      jw.end_object();
      jw.print();
    } else {
      char buf[256]{};
      std::snprintf(buf, sizeof(buf),
                    "ID:         %u\nParent:     %u\nName:       %.*s\n"
                    "Gen:        %llu\nExtent gen: %llu\n",
                    sv->snap_id, sv->parent_snap_id, static_cast<int>(nm.size()), nm.data(),
                    static_cast<unsigned long long>(sv->created_gen),
                    static_cast<unsigned long long>(sv->created_extent_gen));
      print_out(buf);
    }

    return ExitCode::Ok;
  }

  if (sub == "delete") {
    if (pos.size() < 2) {
      print_err("orbis: snap delete requires <img> <id-or-name>\n");
      return ExitCode::Error;
    }

    auto sid = resolve_snapshot_id(sess->vol(), pos[1]);
    if (!sid) {
      print_fs_error("snap delete failed", sid.error());
      return exit_code_for(sid.error());
    }

    if (auto r = sess->vol().delete_snapshot(*sid); !r) {
      print_fs_error("snap delete failed", r.error());
      return exit_code_for(r.error());
    }

    if (ExitCode ec = sess->finish(); ec != ExitCode::Ok) {
      return ec;
    }

    if (json) {
      JsonWriter jw{};
      jw.begin_object();
      jw.field_bool("ok", true);
      jw.field_u64("deleted_snap_id", *sid);
      jw.end_object();
      jw.print();
    } else {
      char buf[96]{};
      std::snprintf(buf, sizeof(buf), "snapshot deleted: id=%u\n", *sid);
      print_out(buf);
    }

    return ExitCode::Ok;
  }

  if (sub == "extract") {
    if (pos.size() < 4) {
      print_err("orbis: snap extract requires <img> <id-or-name> <orbis-path> <host-dir>\n");
      return ExitCode::Error;
    }

    auto sid = resolve_snapshot_id(sess->vol(), pos[1]);
    if (!sid) {
      print_fs_error("snap extract failed", sid.error());
      return exit_code_for(sid.error());
    }

    auto ino = resolve_orbis_path(sess->vol(), pos[2], *sid);
    if (!ino) {
      print_fs_error("snap extract lookup failed", ino.error());
      return exit_code_for(ino.error());
    }

    return extract_orbis_tree(sess->vol(), *ino, pos[3], *sid);
  }

  print_err("orbis: unknown snap subcommand: ");
  print_err(sub);
  print_err("\n");
  return ExitCode::Error;
}
}  // namespace orbis_cli
