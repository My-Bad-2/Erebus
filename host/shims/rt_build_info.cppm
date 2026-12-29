export module erebus.rt.build_info;

import std;

export namespace erebus::build {
inline constexpr std::string_view os_name = "ErebusHostFuzz";
inline constexpr std::string_view os_version = "0.2.0";
inline constexpr std::string_view git_commit = "host-fuzz";
}  // namespace erebus::build
