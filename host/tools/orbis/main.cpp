import std;
import erebus.orbis_cli.commands;
import erebus.orbis_cli.session;

namespace {
using orbis_cli::CmdArgs;
using orbis_cli::ExitCode;

struct Subcmd {
  std::string_view name{};
  std::string_view summary{};
  ExitCode (*fn)(CmdArgs) noexcept;
};

constexpr std::array<Subcmd, 28> kSubcmds{{
    {"mkfs", "Format a new Orbis volume or multi-device pool", orbis_cli::cmd_mkfs},
    {"info", "Show superblock, geometry, feature flags, and crypto status", orbis_cli::cmd_info},
    {"fsck", "Verify metadata trees, allocator, refcounts, quotas, and rmap", orbis_cli::cmd_fsck},
    {"scrub", "Verify checksums and self-heal mirrored or EC extents", orbis_cli::cmd_scrub},
    {"grow", "Expand an Orbis volume online", orbis_cli::cmd_grow},
    {"shrink", "Shrink an Orbis volume and optionally truncate image", orbis_cli::cmd_shrink},
    {"rotate-kek", "Rotate the KEK wrapping the volume SMK", orbis_cli::cmd_rotate_kek},
    {"ls", "List directory entries", orbis_cli::cmd_ls},
    {"stat", "Show inode metadata and extent count", orbis_cli::cmd_stat},
    {"cat", "Stream a file to stdout", orbis_cli::cmd_cat},
    {"readlink", "Print a symlink target", orbis_cli::cmd_readlink},
    {"extract", "Safely extract a file or directory tree to the host", orbis_cli::cmd_extract},
    {"mkdir", "Create a directory", orbis_cli::cmd_mkdir},
    {"rm", "Remove files or directories", orbis_cli::cmd_rm},
    {"mv", "Rename or move an entry", orbis_cli::cmd_mv},
    {"ln", "Create a hard link or symlink (-s)", orbis_cli::cmd_ln},
    {"cp", "Copy a file (or clone with --reflink)", orbis_cli::cmd_cp},
    {"import", "Import a host file or directory tree into an image", orbis_cli::cmd_import},
    {"snap", "Manage snapshots (list|create|stat|delete|extract)", orbis_cli::cmd_snap},
    {"dev", "Manage pool devices (list|add|evacuate|remove|state)", orbis_cli::cmd_dev},
    {"gc", "Run segment garbage collection", orbis_cli::cmd_gc},
    {"dedup", "Run opt-in deduplication scan", orbis_cli::cmd_dedup},
    {"migrate-tiers", "Migrate extents between storage tiers", orbis_cli::cmd_migrate_tiers},
    {"policy", "Get or set per-inode storage policies", orbis_cli::cmd_policy},
    {"quota", "Get or set per-owner quotas", orbis_cli::cmd_quota},
    {"verity", "Seal, verify, or measure fs-verity files", orbis_cli::cmd_verity},
    {"xattr", "Manage extended attributes (ls|get|set|rm)", orbis_cli::cmd_xattr},
    {"acl", "Manage ACL entries (get|set|rm)", orbis_cli::cmd_acl},
}};

[[nodiscard]] std::string_view basename_of(std::string_view path) noexcept {
  const std::size_t slash = path.rfind('/');
  return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

void print_top_help() noexcept {
  orbis_cli::print_out("Usage: orbis <command> [options] [args...]\n\nCommands:\n");
  constexpr std::string_view kPad = "                  ";
  for (const auto& cmd : kSubcmds) {
    orbis_cli::print_out("  ");
    orbis_cli::print_out(cmd.name);
    if (cmd.name.size() < 16) {
      orbis_cli::print_out(kPad.substr(0, 16 - cmd.name.size()));
    } else {
      orbis_cli::print_out("  ");
    }

    orbis_cli::print_out(cmd.summary);
    orbis_cli::print_out("\n");
  }

  orbis_cli::print_out("\nAliases: mkfs.orbis -> mkfs, fsck.orbis -> fsck\n");
}
}  // namespace

int main(int argc, char** argv) noexcept {
  if (argc <= 0) {
    return static_cast<int>(ExitCode::Error);
  }

  const std::string_view prog = basename_of(argv[0]);
  const CmdArgs rest{argv + 1, static_cast<std::size_t>(argc - 1)};

  if (prog == "mkfs.orbis") {
    return static_cast<int>(orbis_cli::cmd_mkfs(rest));
  }

  if (prog == "fsck.orbis") {
    return static_cast<int>(orbis_cli::cmd_fsck(rest));
  }

  if (rest.empty()) {
    print_top_help();
    return static_cast<int>(ExitCode::Error);
  }

  const std::string_view cmd_name{rest[0]};
  if (cmd_name == "-h" || cmd_name == "--help" || cmd_name == "help") {
    print_top_help();
    return static_cast<int>(ExitCode::Ok);
  }

  const CmdArgs sub_args = rest.subspan(1);
  for (const auto& cmd : kSubcmds) {
    if (cmd.name == cmd_name) {
      return static_cast<int>(cmd.fn(sub_args));
    }
  }

  orbis_cli::print_err("orbis: unknown command: ");
  orbis_cli::print_err(cmd_name);
  orbis_cli::print_err("\n");
  return static_cast<int>(ExitCode::Error);
}
