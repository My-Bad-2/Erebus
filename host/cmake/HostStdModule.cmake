include_guard(GLOBAL)

# Synthesize a host libstdc++ module manifest that also exports std::int128_t/uint128_t,
# matching the freestanding manifest expected by common/containers and common/crypto.
function(erebus_configure_host_std_module)
  find_program(_host_clangxx NAMES clang++ REQUIRED)
  execute_process(
    COMMAND "${_host_clangxx}" -print-file-name=libstdc++.modules.json
    OUTPUT_VARIABLE _host_stdlib_manifest
    OUTPUT_STRIP_TRAILING_WHITESPACE
    COMMAND_ERROR_IS_FATAL ANY
  )
  if(NOT EXISTS "${_host_stdlib_manifest}")
    message(FATAL_ERROR "Could not locate host libstdc++.modules.json: ${_host_stdlib_manifest}")
  endif()

  file(READ "${_host_stdlib_manifest}" _manifest_json)
  string(JSON _std_rel_path GET "${_manifest_json}" modules 0 source-path)
  get_filename_component(_manifest_dir "${_host_stdlib_manifest}" DIRECTORY)
  get_filename_component(_host_std_cc "${_manifest_dir}/${_std_rel_path}" REALPATH)
  if(NOT EXISTS "${_host_std_cc}")
    message(FATAL_ERROR "Could not locate host std.cc: ${_host_std_cc}")
  endif()

  set(_gen_std_dir "${CMAKE_CURRENT_BINARY_DIR}/generated")
  file(MAKE_DIRECTORY "${_gen_std_dir}")
  file(READ "${_host_std_cc}" _std_cc_src)
  file(WRITE "${_gen_std_dir}/std.cc" "${_std_cc_src}")
  # Use file(APPEND) with literal quotes so CMake does not strip semicolons.
  file(APPEND "${_gen_std_dir}/std.cc" "
// Host shim: expose GNU 128-bit integer aliases matching freestanding-libstdcxx.
export namespace std {
  using int128_t = __int128_t;
  using uint128_t = __uint128_t;
}
")

  string(JSON _std_compat_rel GET "${_manifest_json}" modules 1 source-path)
  get_filename_component(_host_std_compat_cc "${_manifest_dir}/${_std_compat_rel}" REALPATH)

  set(_gen_manifest "${_gen_std_dir}/libstdc++.modules.json")
  file(WRITE "${_gen_manifest}"
"{\n"
"  \"version\": 1,\n"
"  \"revision\": 1,\n"
"  \"modules\": [\n"
"    {\n"
"      \"logical-name\": \"std\",\n"
"      \"source-path\": \"${_gen_std_dir}/std.cc\",\n"
"      \"is-std-library\": true\n"
"    },\n"
"    {\n"
"      \"logical-name\": \"std.compat\",\n"
"      \"source-path\": \"${_host_std_compat_cc}\",\n"
"      \"is-std-library\": true\n"
"    }\n"
"  ]\n"
"}\n"
)

  set(CMAKE_CXX_STDLIB_MODULES_JSON "${_gen_manifest}" CACHE FILEPATH "Host libstdc++ modules" FORCE)
endfunction()
