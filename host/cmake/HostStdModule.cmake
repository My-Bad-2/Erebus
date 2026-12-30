include_guard(GLOBAL)

# Synthesize a host C++ stdlib module manifest that also exports std::int128_t/uint128_t,
# matching the freestanding manifest expected by common/containers and common/crypto.
# Supports both libstdc++ (GCC 15+) and libc++ (LLVM 19+/23).
function(erebus_configure_host_std_module)
  set(HOST_STDLIB "auto" CACHE STRING "Host C++ standard library for modules (auto, libstdc++, libc++)")
  set_property(CACHE HOST_STDLIB PROPERTY STRINGS auto libstdc++ libc++)

  if(CMAKE_CXX_COMPILER)
    set(_host_clangxx "${CMAKE_CXX_COMPILER}")
  else()
    find_program(_host_clangxx NAMES clang++ REQUIRED)
  endif()

  get_filename_component(_cxx_real "${_host_clangxx}" REALPATH)
  get_filename_component(_cxx_bin_dir "${_cxx_real}" DIRECTORY)
  get_filename_component(_cxx_prefix "${_cxx_bin_dir}" DIRECTORY)

  set(_stdlib_kind "")
  set(_host_stdlib_manifest "")

  if(NOT HOST_STDLIB STREQUAL "libc++")
    execute_process(
      COMMAND "${_host_clangxx}" -print-file-name=libstdc++.modules.json
      OUTPUT_VARIABLE _candidate
      OUTPUT_STRIP_TRAILING_WHITESPACE
      RESULT_VARIABLE _rc
    )
    if(_rc EQUAL 0 AND EXISTS "${_candidate}")
      set(_stdlib_kind "libstdc++")
      set(_host_stdlib_manifest "${_candidate}")
    endif()
  endif()

  if(NOT _host_stdlib_manifest AND NOT HOST_STDLIB STREQUAL "libstdc++")
    execute_process(
      COMMAND "${_host_clangxx}" -stdlib=libc++ -print-file-name=libc++.modules.json
      OUTPUT_VARIABLE _candidate
      OUTPUT_STRIP_TRAILING_WHITESPACE
      RESULT_VARIABLE _rc
    )
    if(_rc EQUAL 0 AND EXISTS "${_candidate}")
      set(_stdlib_kind "libc++")
      set(_host_stdlib_manifest "${_candidate}")
    else()
      foreach(_fallback IN ITEMS
          "${_cxx_prefix}/lib/libc++.modules.json"
          "${_cxx_prefix}/lib/x86_64-linux-gnu/libc++.modules.json"
          "${_cxx_prefix}/share/libc++/v1/libc++.modules.json"
          "/usr/lib/x86_64-linux-gnu/libc++.modules.json"
      )
        if(EXISTS "${_fallback}")
          set(_stdlib_kind "libc++")
          set(_host_stdlib_manifest "${_fallback}")
          break()
        endif()
      endforeach()
    endif()
  endif()

  if(NOT _host_stdlib_manifest)
    message(
      FATAL_ERROR
      "Could not locate a host C++ stdlib modules manifest (HOST_STDLIB=${HOST_STDLIB}). "
      "Host `import std;` requires either GCC 15+ (libstdc++.modules.json) or LLVM libc++ "
      "development packages (e.g. libc++-23-dev libc++abi-23-dev)."
    )
  endif()

  message(STATUS "Host stdlib modules: ${_stdlib_kind} (${_host_stdlib_manifest})")

  file(READ "${_host_stdlib_manifest}" _manifest_json)
  get_filename_component(_manifest_dir "${_host_stdlib_manifest}" DIRECTORY)
  string(JSON _mod_count LENGTH "${_manifest_json}" modules)
  math(EXPR _last_idx "${_mod_count} - 1")

  set(_host_std_src "")
  set(_host_std_compat_src "")
  foreach(_idx RANGE 0 ${_last_idx})
    string(JSON _logical_name GET "${_manifest_json}" modules ${_idx} logical-name)
    string(JSON _src_path GET "${_manifest_json}" modules ${_idx} source-path)

    if(IS_ABSOLUTE "${_src_path}")
      get_filename_component(_resolved "${_src_path}" REALPATH)
    else()
      get_filename_component(_resolved "${_manifest_dir}/${_src_path}" REALPATH)
    endif()

    if(NOT EXISTS "${_resolved}" AND _stdlib_kind STREQUAL "libc++")
      get_filename_component(_src_name "${_src_path}" NAME)
      foreach(_alt_dir IN ITEMS
          "${_cxx_prefix}/share/libc++/v1"
          "${_cxx_prefix}/modules/c++/v1"
      )
        if(EXISTS "${_alt_dir}/${_src_name}")
          get_filename_component(_resolved "${_alt_dir}/${_src_name}" REALPATH)
          break()
        endif()
      endforeach()
    endif()

    if(_logical_name STREQUAL "std")
      set(_host_std_src "${_resolved}")
    elseif(_logical_name STREQUAL "std.compat")
      set(_host_std_compat_src "${_resolved}")
    endif()
  endforeach()

  if(NOT EXISTS "${_host_std_src}")
    message(FATAL_ERROR "Could not locate host std module source: ${_host_std_src}")
  endif()

  get_filename_component(_std_ext "${_host_std_src}" LAST_EXT)
  get_filename_component(_orig_std_dir "${_host_std_src}" DIRECTORY)

  set(_gen_std_dir "${CMAKE_CURRENT_BINARY_DIR}/generated")
  file(MAKE_DIRECTORY "${_gen_std_dir}")
  set(_gen_std_src "${_gen_std_dir}/std${_std_ext}")

  file(READ "${_host_std_src}" _std_src_contents)
  file(WRITE "${_gen_std_src}" "${_std_src_contents}")
  # Use file(APPEND) with literal quotes so CMake does not strip semicolons.
  file(APPEND "${_gen_std_src}" "
// Host shim: expose GNU 128-bit integer aliases matching freestanding-libstdcxx.
export namespace std {
  using int128_t = __int128_t;
  using uint128_t = __uint128_t;
}
")

  set(_std_local_args "")
  set(_compat_local_args "")
  if(_stdlib_kind STREQUAL "libc++")
    set(_std_local_args ",
      \"local-arguments\": {
        \"system-include-directories\": [
          \"${_orig_std_dir}\"
        ]
      }")
    if(EXISTS "${_host_std_compat_src}")
      get_filename_component(_orig_std_compat_dir "${_host_std_compat_src}" DIRECTORY)
      set(_compat_local_args ",
      \"local-arguments\": {
        \"system-include-directories\": [
          \"${_orig_std_compat_dir}\"
        ]
      }")
    endif()
  endif()

  set(_gen_manifest "${_gen_std_dir}/${_stdlib_kind}.modules.json")
  set(_compat_entry "")
  if(EXISTS "${_host_std_compat_src}")
    set(_compat_entry ",
    {
      \"logical-name\": \"std.compat\",
      \"source-path\": \"${_host_std_compat_src}\",
      \"is-std-library\": true${_compat_local_args}
    }")
  endif()

  file(WRITE "${_gen_manifest}"
"{\n"
"  \"version\": 1,\n"
"  \"revision\": 1,\n"
"  \"modules\": [\n"
"    {\n"
"      \"logical-name\": \"std\",\n"
"      \"source-path\": \"${_gen_std_src}\",\n"
"      \"is-std-library\": true${_std_local_args}\n"
"    }${_compat_entry}\n"
"  ]\n"
"}\n"
)

  set(CMAKE_CXX_STDLIB_MODULES_JSON "${_gen_manifest}" CACHE FILEPATH "Host C++ stdlib modules" FORCE)

  if(_stdlib_kind STREQUAL "libc++")
    set(HOST_STDLIB_IS_LIBCXX TRUE CACHE BOOL "Host build uses libc++" FORCE)
    foreach(_flag_var IN ITEMS
        CMAKE_CXX_FLAGS_INIT
        CMAKE_EXE_LINKER_FLAGS_INIT
        CMAKE_SHARED_LINKER_FLAGS_INIT
        CMAKE_MODULE_LINKER_FLAGS_INIT
    )
      set(_val "${${_flag_var}}")
      if(NOT _val MATCHES "-stdlib=libc\\+\\+")
        string(STRIP "${_val} -stdlib=libc++" _val)
      endif()
      set(${_flag_var} "${_val}" PARENT_SCOPE)
    endforeach()
  else()
    set(HOST_STDLIB_IS_LIBCXX FALSE CACHE BOOL "Host build uses libc++" FORCE)
  endif()
endfunction()
