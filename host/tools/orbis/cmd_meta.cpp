module;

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

[[nodiscard]] std::expected<std::vector<host::FileDeviceSpec>, ExitCode> make_meta_devs(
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

[[nodiscard]] std::expected<bool, ExitCode> parse_bool_str(std::string_view s) noexcept {
  if (s == "on" || s == "true" || s == "1" || s == "yes") {
    return true;
  }

  if (s == "off" || s == "false" || s == "0" || s == "no") {
    return false;
  }

  print_err("orbis: expected on|off: ");
  print_err(s);
  print_err("\n");
  return std::unexpected(ExitCode::Error);
}

[[nodiscard]] std::string format_hex(std::span<const std::byte> data) noexcept {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out{};
  out.reserve(data.size() * 2);
  for (std::byte raw : data) {
    const auto b = static_cast<std::uint8_t>(raw);
    out.push_back(kHex[b >> 4]);
    out.push_back(kHex[b & 0x0F]);
  }

  return out;
}

[[nodiscard]] std::string format_acl_perms(orbis::AclPerm p) noexcept {
  std::string out{};
  const auto test = [&](orbis::AclPerm bit, char ch) noexcept {
    if (erebus::has_flag(p, bit)) {
      out.push_back(ch);
    }
  };

  test(orbis::AclPerm::Read, 'r');
  test(orbis::AclPerm::Write, 'w');
  test(orbis::AclPerm::Execute, 'x');
  test(orbis::AclPerm::Append, 'a');
  test(orbis::AclPerm::Delete, 'd');
  test(orbis::AclPerm::ReadAttr, 'R');
  test(orbis::AclPerm::WriteAttr, 'W');
  test(orbis::AclPerm::ReadAcl, 'c');
  test(orbis::AclPerm::WriteAcl, 'C');
  return out.empty() ? std::string{"-"} : out;
}

[[nodiscard]] std::expected<orbis::AclEntry, ExitCode> parse_acl_spec(
    std::string_view spec) noexcept {
  // Format: tag:[principal:]allow|deny:perms
  std::vector<std::string_view> parts{};
  std::size_t pos = 0;
  while (pos <= spec.size()) {
    const std::size_t c = spec.find(':', pos);
    if (c == std::string_view::npos) {
      parts.push_back(spec.substr(pos));
      break;
    }

    parts.push_back(spec.substr(pos, c - pos));
    pos = c + 1;
  }

  if (parts.size() != 3 && parts.size() != 4) {
    print_err("orbis: invalid ACL entry: ");
    print_err(spec);
    print_err("\n");
    return std::unexpected(ExitCode::Error);
  }

  orbis::AclEntry entry{};
  if (parts[0] == "owner") {
    entry.tag = orbis::AclTag::Owner;
  } else if (parts[0] == "group") {
    entry.tag = orbis::AclTag::Group;
  } else if (parts[0] == "everyone") {
    entry.tag = orbis::AclTag::Everyone;
  } else if (parts[0] == "user") {
    entry.tag = orbis::AclTag::User;
  } else if (parts[0] == "group_id") {
    entry.tag = orbis::AclTag::GroupId;
  } else {
    print_err("orbis: unknown ACL tag: ");
    print_err(parts[0]);
    print_err("\n");
    return std::unexpected(ExitCode::Error);
  }

  std::size_t idx = 1;
  if (parts.size() == 4) {
    auto id = parse_u64_or_fail(parts[1]);
    if (!id || *id > std::numeric_limits<std::uint32_t>::max()) {
      return std::unexpected(ExitCode::Error);
    }

    entry.principal_id = static_cast<std::uint32_t>(*id);
    idx = 2;
  } else if (entry.tag == orbis::AclTag::User || entry.tag == orbis::AclTag::GroupId) {
    print_err("orbis: user/group_id ACL requires principal ID\n");
    return std::unexpected(ExitCode::Error);
  }

  if (parts[idx] == "allow") {
    entry.type = orbis::AclType::Allow;
  } else if (parts[idx] == "deny") {
    entry.type = orbis::AclType::Deny;
  } else {
    print_err("orbis: ACL type must be allow or deny\n");
    return std::unexpected(ExitCode::Error);
  }

  const std::string_view pstr = parts[idx + 1];
  if (pstr == "all") {
    entry.perms = orbis::AclPerm::All;
  } else {
    for (char ch : pstr) {
      switch (ch) {
        case 'r':
          entry.perms = entry.perms | orbis::AclPerm::Read;
          break;
        case 'w':
          entry.perms = entry.perms | orbis::AclPerm::Write;
          break;
        case 'x':
          entry.perms = entry.perms | orbis::AclPerm::Execute;
          break;
        case 'a':
          entry.perms = entry.perms | orbis::AclPerm::Append;
          break;
        case 'd':
          entry.perms = entry.perms | orbis::AclPerm::Delete;
          break;
        case 'R':
          entry.perms = entry.perms | orbis::AclPerm::ReadAttr;
          break;
        case 'W':
          entry.perms = entry.perms | orbis::AclPerm::WriteAttr;
          break;
        case 'c':
          entry.perms = entry.perms | orbis::AclPerm::ReadAcl;
          break;
        case 'C':
          entry.perms = entry.perms | orbis::AclPerm::WriteAcl;
          break;
        case '-':
          break;
        default:
          print_err("orbis: unknown ACL permission character\n");
          return std::unexpected(ExitCode::Error);
      }
    }
  }

  return entry;
}
}  // namespace

ExitCode cmd_policy(CmdArgs args) noexcept {
  static constexpr FlagSpec kFlags[] = {
      {"dev", 'd', FlagKind::RepeatValue, "PATH", "Additional pool device"},
      {"profile", '\0', FlagKind::Value, "P", "balanced|oltp|bulk|archive"},
      {"compress", '\0', FlagKind::Value, "C", "none|lz4"},
      {"stream", '\0', FlagKind::Value, "S", "hot|warm|cold"},
      {"tier", '\0', FlagKind::Value, "T", "nvme|zns|hdd|s3"},
      {"redundancy", '\0', FlagKind::Value, "R", "single|dup-meta|mirror2|mirror3|ec-rs"},
      {"dedup", '\0', FlagKind::Value, "on|off", "Toggle opt-in dedup"},
      {"strict-confidential", '\0', FlagKind::Value, "on|off", "Toggle strict confidentiality"},
      {"clear", '\0', FlagKind::Bool, "", "Clear storage policy"},
      {"offset", 'o', FlagKind::Value, "BYTES", "Partition byte offset"},
      {"key-file", '\0', FlagKind::Value, "PATH", "KEK file"},
      {"key-fd", '\0', FlagKind::Value, "FD", "KEK fd"},
      {"json", '\0', FlagKind::Bool, "", "Emit JSON output"},
  };

  if (args.empty() || std::string_view{args[0]} == "-h" || std::string_view{args[0]} == "--help") {
    print_help("orbis policy <get|set> <img> <path-or-ino> [options]",
               "Inspect or modify per-inode storage policies.", kFlags);
    return args.empty() ? ExitCode::Error : ExitCode::Ok;
  }

  const std::string_view sub{args[0]};
  std::vector<std::string_view> pos{}, extra_devs{};
  std::optional<std::string_view> prof_s{}, comp_s{}, strm_s{}, tier_s{}, red_s{}, dedup_s{},
      strict_s{}, off_s{}, kf{}, kfd_s{};
  bool clear = false, json = false;

  auto parsed = erebus::cli::parse_args(
      args.subspan(1), kFlags,
      [&](const FlagSpec& spec, std::string_view val) noexcept {
        if (spec.long_name == "dev") {
          extra_devs.push_back(val);
        } else if (spec.long_name == "profile") {
          prof_s = val;
        } else if (spec.long_name == "compress") {
          comp_s = val;
        } else if (spec.long_name == "stream") {
          strm_s = val;
        } else if (spec.long_name == "tier") {
          tier_s = val;
        } else if (spec.long_name == "redundancy") {
          red_s = val;
        } else if (spec.long_name == "dedup") {
          dedup_s = val;
        } else if (spec.long_name == "strict-confidential") {
          strict_s = val;
        } else if (spec.long_name == "clear") {
          clear = true;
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
      print_help("orbis policy <get|set> <img> <path-or-ino> [options]",
                 "Inspect or modify per-inode storage policies.", kFlags);
      return ExitCode::Ok;
    }

    print_cli_error(parsed.error());
    return ExitCode::Error;
  }

  if (pos.size() < 2) {
    print_err("orbis: policy requires <img> <path-or-ino>\n");
    return ExitCode::Error;
  }

  auto kfd = parse_fd_opt(kfd_s);
  if (!kfd) {
    return kfd.error();
  }

  const bool ro = (sub == "get");
  auto devs = make_meta_devs(pos[0], extra_devs, ro, off_s, std::nullopt);
  if (!devs) {
    return devs.error();
  }

  auto sess = Session::open({*devs, ro, kf, *kfd, json, false, true});
  if (!sess) {
    return sess.error();
  }

  auto ino = resolve_path_or_ino(sess->vol(), pos[1]);
  if (!ino) {
    print_fs_error("policy lookup failed", ino.error());
    return exit_code_for(ino.error());
  }

  if (sub == "get") {
    auto pol = sess->vol().get_storage_policy(*ino);
    if (!pol) {
      print_fs_error("get_storage_policy failed", pol.error());
      return exit_code_for(pol.error());
    }

    if (json) {
      JsonWriter jw{};
      jw.begin_object();
      jw.field_u64("ino", *ino);
      jw.field_bool("present", pol->has_value());
      if (*pol) {
        const auto& p = **pol;
        jw.field_u64("mask", std::to_underlying(p.mask));
        jw.field_str("profile", profile_name(p.profile));
        jw.field_str("compression", compression_name(p.compression));
        jw.field_str("stream", stream_name(p.preferred_stream));
        jw.field_str("tier", tier_name(p.target_tier));
        jw.field_str("redundancy", redundancy_name(p.redundancy));
        jw.field_bool("dedup_opt_in", p.dedup_opt_in != 0);
        jw.field_bool("strict_confidential", p.strict_confidential != 0);
      }

      jw.end_object();
      jw.print();
    } else if (!*pol) {
      print_out("policy: none\n");
    } else {
      const auto& p = **pol;
      char buf[256]{};
      std::snprintf(
          buf, sizeof(buf),
          "ino=%llu profile=%.*s compress=%.*s stream=%.*s tier=%.*s "
          "redundancy=%.*s dedup=%u strict=%u\n",
          static_cast<unsigned long long>(*ino), static_cast<int>(profile_name(p.profile).size()),
          profile_name(p.profile).data(), static_cast<int>(compression_name(p.compression).size()),
          compression_name(p.compression).data(),
          static_cast<int>(stream_name(p.preferred_stream).size()),
          stream_name(p.preferred_stream).data(), static_cast<int>(tier_name(p.target_tier).size()),
          tier_name(p.target_tier).data(), static_cast<int>(redundancy_name(p.redundancy).size()),
          redundancy_name(p.redundancy).data(), p.dedup_opt_in, p.strict_confidential);
      print_out(buf);
    }

    return ExitCode::Ok;
  }

  if (sub == "set") {
    if (clear) {
      if (auto r = sess->vol().clear_storage_policy(*ino); !r) {
        print_fs_error("clear_storage_policy failed", r.error());
        return exit_code_for(r.error());
      }

      return sess->finish();
    }

    auto existing = sess->vol().get_storage_policy(*ino);
    orbis::StoragePolicyVal p = (existing && *existing) ? **existing : orbis::StoragePolicyVal{};
    if (prof_s) {
      p.mask = p.mask | orbis::PolicyFieldMask::Profile;
      if (*prof_s == "balanced") {
        p.profile = orbis::WorkloadProfile::DefaultBalanced;
      } else if (*prof_s == "oltp") {
        p.profile = orbis::WorkloadProfile::LowLatencyOltp;
      } else if (*prof_s == "bulk") {
        p.profile = orbis::WorkloadProfile::SequentialBulk;
      } else if (*prof_s == "archive") {
        p.profile = orbis::WorkloadProfile::ArchiveImmutable;
      } else {
        print_err("orbis: invalid profile\n");
        return ExitCode::Error;
      }
    }

    if (comp_s) {
      p.mask = p.mask | orbis::PolicyFieldMask::Compression;
      if (*comp_s == "none") {
        p.compression = orbis::CompressionCodec::None;
      } else if (*comp_s == "lz4") {
        p.compression = orbis::CompressionCodec::Lz4;
      } else {
        print_err("orbis: invalid compression codec\n");
        return ExitCode::Error;
      }
    }

    if (strm_s) {
      p.mask = p.mask | orbis::PolicyFieldMask::Stream;
      if (*strm_s == "hot") {
        p.preferred_stream = orbis::AllocStream::Hot;
      } else if (*strm_s == "warm") {
        p.preferred_stream = orbis::AllocStream::Warm;
      } else if (*strm_s == "cold") {
        p.preferred_stream = orbis::AllocStream::Cold;
      } else {
        print_err("orbis: invalid stream\n");
        return ExitCode::Error;
      }
    }

    if (tier_s) {
      p.mask = p.mask | orbis::PolicyFieldMask::Tier;
      if (*tier_s == "nvme") {
        p.target_tier = orbis::DeviceTier::NvmeFast;
      } else if (*tier_s == "zns") {
        p.target_tier = orbis::DeviceTier::ZnsZone;
      } else if (*tier_s == "hdd") {
        p.target_tier = orbis::DeviceTier::CapacityHdd;
      } else if (*tier_s == "s3") {
        p.target_tier = orbis::DeviceTier::ObjectS3;
      } else {
        print_err("orbis: invalid tier\n");
        return ExitCode::Error;
      }
    }

    if (red_s) {
      p.mask = p.mask | orbis::PolicyFieldMask::Redundancy;
      if (*red_s == "single") {
        p.redundancy = orbis::RedundancyProfile::Single;
      } else if (*red_s == "dup-meta") {
        p.redundancy = orbis::RedundancyProfile::DupMeta;
      } else if (*red_s == "mirror2") {
        p.redundancy = orbis::RedundancyProfile::Mirror2;
      } else if (*red_s == "mirror3") {
        p.redundancy = orbis::RedundancyProfile::Mirror3;
      } else if (*red_s == "ec-rs") {
        p.redundancy = orbis::RedundancyProfile::EcRs;
      } else {
        print_err("orbis: invalid redundancy profile\n");
        return ExitCode::Error;
      }
    }

    if (dedup_s) {
      auto b = parse_bool_str(*dedup_s);
      if (!b) {
        return b.error();
      }

      p.mask = p.mask | orbis::PolicyFieldMask::DedupOptIn;
      p.dedup_opt_in = *b ? 1 : 0;
    }

    if (strict_s) {
      auto b = parse_bool_str(*strict_s);
      if (!b) {
        return b.error();
      }

      p.mask = p.mask | orbis::PolicyFieldMask::StrictConfidential;
      p.strict_confidential = *b ? 1 : 0;
    }

    if (auto r = sess->vol().set_storage_policy(*ino, p); !r) {
      print_fs_error("set_storage_policy failed", r.error());
      return exit_code_for(r.error());
    }

    if (ExitCode ec = sess->finish(); ec != ExitCode::Ok) {
      return ec;
    }

    if (json) {
      JsonWriter jw{};
      jw.begin_object();
      jw.field_bool("ok", true);
      jw.field_u64("ino", *ino);
      jw.end_object();
      jw.print();
    } else {
      print_out("policy updated\n");
    }

    return ExitCode::Ok;
  }

  print_err("orbis: unknown policy subcommand\n");
  return ExitCode::Error;
}

ExitCode cmd_quota(CmdArgs args) noexcept {
  static constexpr FlagSpec kFlags[] = {
      {"dev", 'd', FlagKind::RepeatValue, "PATH", "Additional pool device"},
      {"soft", '\0', FlagKind::Value, "SIZE", "Soft byte limit (0 = unlimited)"},
      {"hard", '\0', FlagKind::Value, "SIZE", "Hard byte limit (0 = unlimited)"},
      {"inodes", '\0', FlagKind::Value, "N", "Inode limit (0 = unlimited)"},
      {"clear", '\0', FlagKind::Bool, "", "Remove quota"},
      {"recompute", '\0', FlagKind::Bool, "", "Recompute quota usage"},
      {"offset", 'o', FlagKind::Value, "BYTES", "Partition byte offset"},
      {"json", '\0', FlagKind::Bool, "", "Emit JSON output"},
  };

  if (args.empty() || std::string_view{args[0]} == "-h" || std::string_view{args[0]} == "--help") {
    print_help("orbis quota <get|set> <img> <quota-id> [options]",
               "Inspect or configure owner quotas.", kFlags);
    return args.empty() ? ExitCode::Error : ExitCode::Ok;
  }

  const std::string_view sub{args[0]};
  std::vector<std::string_view> pos{}, extra_devs{};
  std::optional<std::string_view> soft_s{}, hard_s{}, inodes_s{}, off_s{};
  bool clear = false, recompute = false, json = false;

  auto parsed = erebus::cli::parse_args(
      args.subspan(1), kFlags,
      [&](const FlagSpec& spec, std::string_view val) noexcept {
        if (spec.long_name == "dev") {
          extra_devs.push_back(val);
        } else if (spec.long_name == "soft") {
          soft_s = val;
        } else if (spec.long_name == "hard") {
          hard_s = val;
        } else if (spec.long_name == "inodes") {
          inodes_s = val;
        } else if (spec.long_name == "clear") {
          clear = true;
        } else if (spec.long_name == "recompute") {
          recompute = true;
        } else if (spec.long_name == "offset") {
          off_s = val;
        } else if (spec.long_name == "json") {
          json = true;
        }
      },
      [&](std::string_view p) noexcept { pos.push_back(p); });
  if (!parsed) {
    if (parsed.error().kind == erebus::cli::CliErrorKind::Help) {
      print_help("orbis quota <get|set> <img> <quota-id> [options]",
                 "Inspect or configure owner quotas.", kFlags);
      return ExitCode::Ok;
    }

    print_cli_error(parsed.error());
    return ExitCode::Error;
  }

  if (pos.size() < 2) {
    print_err("orbis: quota requires <img> <quota-id>\n");
    return ExitCode::Error;
  }

  auto qid = parse_u64_or_fail(pos[1]);
  if (!qid) {
    return qid.error();
  }

  const bool ro = (sub == "get" && !recompute);
  auto devs = make_meta_devs(pos[0], extra_devs, ro, off_s, std::nullopt);
  if (!devs) {
    return devs.error();
  }

  auto sess = Session::open({*devs, ro, std::nullopt, std::nullopt, json, true, false});
  if (!sess) {
    return sess.error();
  }

  if (sub == "get") {
    std::optional<orbis::QuotaVal> q{};
    if (recompute) {
      auto rc = sess->vol().recompute_quota(*qid);
      if (!rc) {
        print_fs_error("recompute_quota failed", rc.error());
        return exit_code_for(rc.error());
      }

      q = *rc;
      if (ExitCode ec = sess->finish(); ec != ExitCode::Ok) {
        return ec;
      }
    } else {
      auto gr = sess->vol().get_quota(*qid);
      if (!gr) {
        print_fs_error("get_quota failed", gr.error());
        return exit_code_for(gr.error());
      }

      q = *gr;
    }

    if (json) {
      JsonWriter jw{};
      jw.begin_object();
      jw.field_u64("quota_id", *qid);
      jw.field_bool("present", q.has_value());
      if (q) {
        jw.field_u64("soft_limit_bytes", q->soft_limit_bytes);
        jw.field_u64("hard_limit_bytes", q->hard_limit_bytes);
        jw.field_u64("exclusive_bytes", q->exclusive_bytes);
        jw.field_u64("shared_bytes", q->shared_bytes);
        jw.field_u64("inode_limit", q->inode_limit);
        jw.field_u64("inode_count", q->inode_count);
      }

      jw.end_object();
      jw.print();
    } else if (!q) {
      print_out("quota: none\n");
    } else {
      char buf[256]{};
      std::snprintf(buf, sizeof(buf),
                    "quota %llu: soft=%llu hard=%llu excl=%llu shared=%llu inodes=%llu/%llu\n",
                    static_cast<unsigned long long>(*qid),
                    static_cast<unsigned long long>(q->soft_limit_bytes),
                    static_cast<unsigned long long>(q->hard_limit_bytes),
                    static_cast<unsigned long long>(q->exclusive_bytes),
                    static_cast<unsigned long long>(q->shared_bytes),
                    static_cast<unsigned long long>(q->inode_count),
                    static_cast<unsigned long long>(q->inode_limit));
      print_out(buf);
    }

    return ExitCode::Ok;
  }

  if (sub == "set") {
    if (clear) {
      if (auto r = sess->vol().clear_quota(*qid); !r) {
        print_fs_error("clear_quota failed", r.error());
        return exit_code_for(r.error());
      }

      return sess->finish();
    }

    std::uint64_t soft = 0, hard = 0, inodes = 0;
    if (soft_s) {
      auto v = parse_size_or_fail(*soft_s);
      if (!v) {
        return v.error();
      }

      soft = *v;
    }

    if (hard_s) {
      auto v = parse_size_or_fail(*hard_s);
      if (!v) {
        return v.error();
      }

      hard = *v;
    }

    if (inodes_s) {
      auto v = parse_u64_or_fail(*inodes_s);
      if (!v) {
        return v.error();
      }

      inodes = *v;
    }

    if (auto r = sess->vol().set_quota(*qid, soft, hard, inodes); !r) {
      print_fs_error("set_quota failed", r.error());
      return exit_code_for(r.error());
    }

    if (recompute) {
      auto rc = sess->vol().recompute_quota(*qid);
      if (!rc) {
        print_fs_error("recompute_quota failed", rc.error());
        return exit_code_for(rc.error());
      }
    }

    if (ExitCode ec = sess->finish(); ec != ExitCode::Ok) {
      return ec;
    }

    if (json) {
      JsonWriter jw{};
      jw.begin_object();
      jw.field_bool("ok", true);
      jw.field_u64("quota_id", *qid);
      jw.end_object();
      jw.print();
    } else {
      print_out("quota updated\n");
    }

    return ExitCode::Ok;
  }

  print_err("orbis: unknown quota subcommand\n");
  return ExitCode::Error;
}

ExitCode cmd_verity(CmdArgs args) noexcept {
  static constexpr FlagSpec kFlags[] = {
      {"dev", 'd', FlagKind::RepeatValue, "PATH", "Additional pool device"},
      {"offset", 'o', FlagKind::Value, "BYTES", "Partition byte offset"},
      {"key-file", '\0', FlagKind::Value, "PATH", "KEK file"},
      {"key-fd", '\0', FlagKind::Value, "FD", "KEK fd"},
      {"json", '\0', FlagKind::Bool, "", "Emit JSON output"},
  };

  if (args.empty() || std::string_view{args[0]} == "-h" || std::string_view{args[0]} == "--help") {
    print_help("orbis verity <seal|verify|measure> <img> <path> [options]",
               "Manage fs-verity BLAKE3 Merkle sealing and verification.", kFlags);
    return args.empty() ? ExitCode::Error : ExitCode::Ok;
  }

  const std::string_view sub{args[0]};
  std::vector<std::string_view> pos{}, extra_devs{};
  std::optional<std::string_view> off_s{}, kf{}, kfd_s{};
  bool json = false;
  auto parsed = erebus::cli::parse_args(
      args.subspan(1), kFlags,
      [&](const FlagSpec& spec, std::string_view val) noexcept {
        if (spec.long_name == "dev") {
          extra_devs.push_back(val);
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
      print_help("orbis verity <seal|verify|measure> <img> <path> [options]",
                 "Manage fs-verity BLAKE3 Merkle sealing and verification.", kFlags);
      return ExitCode::Ok;
    }

    print_cli_error(parsed.error());
    return ExitCode::Error;
  }

  if (pos.size() < 2) {
    print_err("orbis: verity requires <img> <path>\n");
    return ExitCode::Error;
  }

  auto kfd = parse_fd_opt(kfd_s);
  if (!kfd) {
    return kfd.error();
  }

  const bool ro = (sub != "seal");
  auto devs = make_meta_devs(pos[0], extra_devs, ro, off_s, std::nullopt);
  if (!devs) {
    return devs.error();
  }

  auto sess = Session::open({*devs, ro, kf, *kfd, json, false, true});
  if (!sess) {
    return sess.error();
  }

  auto ino = resolve_orbis_path(sess->vol(), pos[1]);
  if (!ino) {
    print_fs_error("verity lookup failed", ino.error());
    return exit_code_for(ino.error());
  }

  if (sub == "seal") {
    auto digest = sess->vol().enable_verity(*ino);
    if (!digest) {
      print_fs_error("verity seal failed", digest.error());
      return exit_code_for(digest.error());
    }

    if (ExitCode ec = sess->finish(); ec != ExitCode::Ok) {
      return ec;
    }

    const std::string hex = format_hex(*digest);
    if (json) {
      JsonWriter jw{};
      jw.begin_object();
      jw.field_u64("ino", *ino);
      jw.field_str("digest", hex);
      jw.end_object();
      jw.print();
    } else {
      print_out(hex);
      print_out("\n");
    }

    return ExitCode::Ok;
  }

  if (sub == "verify") {
    auto vr = sess->vol().verify_verity(*ino);
    if (json) {
      JsonWriter jw{};
      jw.begin_object();
      jw.field_u64("ino", *ino);
      jw.field_bool("ok", vr.has_value());
      if (!vr) {
        jw.field_str("error", fs_error_name(vr.error()));
      }

      jw.end_object();
      jw.print();
    } else if (vr) {
      print_out("verity: OK\n");
    } else {
      print_fs_error("verity failed", vr.error());
    }

    return vr ? ExitCode::Ok : exit_code_for(vr.error());
  }

  if (sub == "measure") {
    auto m = sess->vol().measure_verity(*ino);
    if (!m) {
      print_fs_error("verity measure failed", m.error());
      return exit_code_for(m.error());
    }

    const std::string hex = format_hex(*m);
    if (json) {
      JsonWriter jw{};
      jw.begin_object();
      jw.field_u64("ino", *ino);
      jw.field_str("digest", hex);
      jw.end_object();
      jw.print();
    } else {
      print_out(hex);
      print_out("\n");
    }

    return ExitCode::Ok;
  }

  print_err("orbis: unknown verity subcommand\n");
  return ExitCode::Error;
}

ExitCode cmd_xattr(CmdArgs args) noexcept {
  static constexpr FlagSpec kFlags[] = {
      {"dev", 'd', FlagKind::RepeatValue, "PATH", "Additional pool device"},
      {"offset", 'o', FlagKind::Value, "BYTES", "Partition byte offset"},
      {"key-file", '\0', FlagKind::Value, "PATH", "KEK file"},
      {"key-fd", '\0', FlagKind::Value, "FD", "KEK fd"},
      {"json", '\0', FlagKind::Bool, "", "Emit JSON output"},
  };

  if (args.empty() || std::string_view{args[0]} == "-h" || std::string_view{args[0]} == "--help") {
    print_help("orbis xattr <ls|get|set|rm> <img> <path> [name] [value] [options]",
               "Manage extended attributes.", kFlags);
    return args.empty() ? ExitCode::Error : ExitCode::Ok;
  }

  const std::string_view sub{args[0]};
  std::vector<std::string_view> pos{}, extra_devs{};
  std::optional<std::string_view> off_s{}, kf{}, kfd_s{};
  bool json = false;
  auto parsed = erebus::cli::parse_args(
      args.subspan(1), kFlags,
      [&](const FlagSpec& spec, std::string_view val) noexcept {
        if (spec.long_name == "dev") {
          extra_devs.push_back(val);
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
      print_help("orbis xattr <ls|get|set|rm> <img> <path> [name] [value] [options]",
                 "Manage extended attributes.", kFlags);
      return ExitCode::Ok;
    }

    print_cli_error(parsed.error());
    return ExitCode::Error;
  }

  if (pos.size() < 2) {
    print_err("orbis: xattr requires <img> <path>\n");
    return ExitCode::Error;
  }

  auto kfd = parse_fd_opt(kfd_s);
  if (!kfd) {
    return kfd.error();
  }

  const bool ro = (sub == "ls" || sub == "get");
  auto devs = make_meta_devs(pos[0], extra_devs, ro, off_s, std::nullopt);
  if (!devs) {
    return devs.error();
  }

  auto sess = Session::open({*devs, ro, kf, *kfd, json, false, true});
  if (!sess) {
    return sess.error();
  }

  auto ino = resolve_orbis_path(sess->vol(), pos[1]);
  if (!ino) {
    print_fs_error("xattr lookup failed", ino.error());
    return exit_code_for(ino.error());
  }

  if (sub == "ls") {
    JsonWriter jw{};
    if (json) {
      jw.begin_array();
    }

    auto r = sess->vol().listxattr(*ino, [&](std::string_view name) noexcept {
      if (json) {
        jw.str(name);
      } else {
        print_out(name);
        print_out("\n");
      }

      return true;
    });
    if (!r) {
      print_fs_error("listxattr failed", r.error());
      return exit_code_for(r.error());
    }

    if (json) {
      jw.end_array();
      jw.print();
    }

    return ExitCode::Ok;
  }

  if (sub == "get") {
    if (pos.size() < 3) {
      print_err("orbis: xattr get requires <img> <path> <name>\n");
      return ExitCode::Error;
    }

    std::array<std::byte, 4096> buf{};
    auto n = sess->vol().getxattr(*ino, pos[2], buf);
    if (!n) {
      print_fs_error("getxattr failed", n.error());
      return exit_code_for(n.error());
    }

    std::string_view val{reinterpret_cast<const char*>(buf.data()), *n};
    if (json) {
      JsonWriter jw{};
      jw.begin_object();
      jw.field_str("name", pos[2]);
      jw.field_str("value", val);
      jw.end_object();
      jw.print();
    } else {
      print_out(val);
      print_out("\n");
    }

    return ExitCode::Ok;
  }

  if (sub == "set") {
    if (pos.size() < 4) {
      print_err("orbis: xattr set requires <img> <path> <name> <value>\n");
      return ExitCode::Error;
    }

    auto bytes = std::as_bytes(std::span<const char>{pos[3].data(), pos[3].size()});
    if (auto r = sess->vol().setxattr(*ino, pos[2], bytes); !r) {
      print_fs_error("setxattr failed", r.error());
      return exit_code_for(r.error());
    }

    return sess->finish();
  }

  if (sub == "rm") {
    if (pos.size() < 3) {
      print_err("orbis: xattr rm requires <img> <path> <name>\n");
      return ExitCode::Error;
    }

    if (auto r = sess->vol().removexattr(*ino, pos[2]); !r) {
      print_fs_error("removexattr failed", r.error());
      return exit_code_for(r.error());
    }

    return sess->finish();
  }

  print_err("orbis: unknown xattr subcommand\n");
  return ExitCode::Error;
}

ExitCode cmd_acl(CmdArgs args) noexcept {
  static constexpr FlagSpec kFlags[] = {
      {"dev", 'd', FlagKind::RepeatValue, "PATH", "Additional pool device"},
      {"offset", 'o', FlagKind::Value, "BYTES", "Partition byte offset"},
      {"key-file", '\0', FlagKind::Value, "PATH", "KEK file"},
      {"key-fd", '\0', FlagKind::Value, "FD", "KEK fd"},
      {"json", '\0', FlagKind::Bool, "", "Emit JSON output"},
  };

  if (args.empty() || std::string_view{args[0]} == "-h" || std::string_view{args[0]} == "--help") {
    print_help("orbis acl <get|set|rm> <img> <path> [entries...] [options]",
               "Manage NFSv4-style ACL entries (e.g. owner:allow:rwx).", kFlags);
    return args.empty() ? ExitCode::Error : ExitCode::Ok;
  }

  const std::string_view sub{args[0]};
  std::vector<std::string_view> pos{}, extra_devs{};
  std::optional<std::string_view> off_s{}, kf{}, kfd_s{};
  bool json = false;
  auto parsed = erebus::cli::parse_args(
      args.subspan(1), kFlags,
      [&](const FlagSpec& spec, std::string_view val) noexcept {
        if (spec.long_name == "dev") {
          extra_devs.push_back(val);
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
      print_help("orbis acl <get|set|rm> <img> <path> [entries...] [options]",
                 "Manage NFSv4-style ACL entries (e.g. owner:allow:rwx).", kFlags);
      return ExitCode::Ok;
    }

    print_cli_error(parsed.error());
    return ExitCode::Error;
  }

  if (pos.size() < 2) {
    print_err("orbis: acl requires <img> <path>\n");
    return ExitCode::Error;
  }

  auto kfd = parse_fd_opt(kfd_s);
  if (!kfd) {
    return kfd.error();
  }

  const bool ro = (sub == "get");
  auto devs = make_meta_devs(pos[0], extra_devs, ro, off_s, std::nullopt);
  if (!devs) {
    return devs.error();
  }

  auto sess = Session::open({*devs, ro, kf, *kfd, json, false, true});
  if (!sess) {
    return sess.error();
  }

  auto ino = resolve_orbis_path(sess->vol(), pos[1]);
  if (!ino) {
    print_fs_error("acl lookup failed", ino.error());
    return exit_code_for(ino.error());
  }

  if (sub == "get") {
    std::array<orbis::AclEntry, orbis::MAX_ACL_ENTRIES> entries{};
    auto n = sess->vol().get_acl(*ino, entries);
    if (!n) {
      print_fs_error("get_acl failed", n.error());
      return exit_code_for(n.error());
    }

    if (json) {
      JsonWriter jw{};
      jw.begin_array();
      for (std::size_t i = 0; i < *n; ++i) {
        const auto& e = entries[i];
        jw.begin_object();
        jw.field_str("tag", acl_tag_name(e.tag));
        jw.field_str("type", acl_type_name(e.type));
        jw.field_u64("principal_id", e.principal_id);
        jw.field_str("perms", format_acl_perms(e.perms));
        jw.end_object();
      }

      jw.end_array();
      jw.print();
    } else {
      for (std::size_t i = 0; i < *n; ++i) {
        const auto& e = entries[i];
        char buf[128]{};
        if (e.tag == orbis::AclTag::User || e.tag == orbis::AclTag::GroupId) {
          std::snprintf(buf, sizeof(buf), "%.*s:%u:%.*s:%s\n",
                        static_cast<int>(acl_tag_name(e.tag).size()), acl_tag_name(e.tag).data(),
                        e.principal_id, static_cast<int>(acl_type_name(e.type).size()),
                        acl_type_name(e.type).data(), format_acl_perms(e.perms).c_str());
        } else {
          std::snprintf(buf, sizeof(buf), "%.*s:%.*s:%s\n",
                        static_cast<int>(acl_tag_name(e.tag).size()), acl_tag_name(e.tag).data(),
                        static_cast<int>(acl_type_name(e.type).size()),
                        acl_type_name(e.type).data(), format_acl_perms(e.perms).c_str());
        }

        print_out(buf);
      }
    }

    return ExitCode::Ok;
  }

  if (sub == "set") {
    if (pos.size() < 3) {
      print_err("orbis: acl set requires at least one ACL entry\n");
      return ExitCode::Error;
    }

    std::vector<orbis::AclEntry> entries{};
    for (std::size_t i = 2; i < pos.size(); ++i) {
      auto e = parse_acl_spec(pos[i]);
      if (!e) {
        return e.error();
      }

      entries.push_back(*e);
    }

    if (auto r = sess->vol().set_acl(*ino, entries); !r) {
      print_fs_error("set_acl failed", r.error());
      return exit_code_for(r.error());
    }

    return sess->finish();
  }

  if (sub == "rm") {
    if (auto r = sess->vol().remove_acl(*ino); !r) {
      print_fs_error("remove_acl failed", r.error());
      return exit_code_for(r.error());
    }

    return sess->finish();
  }

  print_err("orbis: unknown acl subcommand\n");
  return ExitCode::Error;
}
}  // namespace orbis_cli
