export module erebus.orbis_cli.commands;

import std;
export import erebus.orbis_cli.session;

export namespace orbis_cli {
using CmdArgs = std::span<const char* const>;

// Shared helpers used across subcommands.
[[nodiscard]] ExitCode import_host_tree(CliVolume& vol, std::string_view host_path,
                                        std::uint64_t dst_dir_ino,
                                        std::string_view dst_name_override = {}) noexcept;

[[nodiscard]] ExitCode extract_orbis_tree(CliVolume& vol, std::uint64_t src_ino,
                                          std::string_view host_dir,
                                          std::uint32_t snap_id = 0) noexcept;

// Phase 2: Volume commands (cmd_volume.cpp)
[[nodiscard]] ExitCode cmd_mkfs(CmdArgs args) noexcept;
[[nodiscard]] ExitCode cmd_info(CmdArgs args) noexcept;
[[nodiscard]] ExitCode cmd_fsck(CmdArgs args) noexcept;
[[nodiscard]] ExitCode cmd_scrub(CmdArgs args) noexcept;
[[nodiscard]] ExitCode cmd_grow(CmdArgs args) noexcept;
[[nodiscard]] ExitCode cmd_shrink(CmdArgs args) noexcept;
[[nodiscard]] ExitCode cmd_rotate_kek(CmdArgs args) noexcept;

// Phase 3: Tree commands (cmd_tree.cpp)
[[nodiscard]] ExitCode cmd_ls(CmdArgs args) noexcept;
[[nodiscard]] ExitCode cmd_stat(CmdArgs args) noexcept;
[[nodiscard]] ExitCode cmd_cat(CmdArgs args) noexcept;
[[nodiscard]] ExitCode cmd_readlink(CmdArgs args) noexcept;
[[nodiscard]] ExitCode cmd_extract(CmdArgs args) noexcept;
[[nodiscard]] ExitCode cmd_mkdir(CmdArgs args) noexcept;
[[nodiscard]] ExitCode cmd_rm(CmdArgs args) noexcept;
[[nodiscard]] ExitCode cmd_mv(CmdArgs args) noexcept;
[[nodiscard]] ExitCode cmd_ln(CmdArgs args) noexcept;
[[nodiscard]] ExitCode cmd_cp(CmdArgs args) noexcept;
[[nodiscard]] ExitCode cmd_import(CmdArgs args) noexcept;

// Phase 4: Snapshot, pool, and metadata commands
[[nodiscard]] ExitCode cmd_snap(CmdArgs args) noexcept;
[[nodiscard]] ExitCode cmd_dev(CmdArgs args) noexcept;
[[nodiscard]] ExitCode cmd_gc(CmdArgs args) noexcept;
[[nodiscard]] ExitCode cmd_dedup(CmdArgs args) noexcept;
[[nodiscard]] ExitCode cmd_migrate_tiers(CmdArgs args) noexcept;
[[nodiscard]] ExitCode cmd_policy(CmdArgs args) noexcept;
[[nodiscard]] ExitCode cmd_quota(CmdArgs args) noexcept;
[[nodiscard]] ExitCode cmd_verity(CmdArgs args) noexcept;
[[nodiscard]] ExitCode cmd_xattr(CmdArgs args) noexcept;
[[nodiscard]] ExitCode cmd_acl(CmdArgs args) noexcept;
}  // namespace orbis_cli
