cmake_minimum_required(VERSION 4.5)

set(EREBUS_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../..")
set(HOST_DIR "${CMAKE_CURRENT_SOURCE_DIR}/..")

include("${HOST_DIR}/cmake/HostStdModule.cmake")
erebus_configure_host_std_module()

project(ErebusHostFuzz LANGUAGES CXX)

include("${EREBUS_ROOT}/cmake/CodeQuality.cmake")

if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  message(FATAL_ERROR "Host fuzz suite requires Clang; got ${CMAKE_CXX_COMPILER_ID}")
endif()

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(HOST_ARCH_LEVEL "x86-64-v2" CACHE STRING "Host microarchitecture (-march)")
set(HOST_OPT_LEVEL "O2" CACHE STRING "Optimization level for fuzz builds (O1 or O2)")

# Sanitizer and coverage flags are strictly scoped to host/fuzz/.
add_library(fuzz_sanitizers INTERFACE)
target_compile_options(
  fuzz_sanitizers
  INTERFACE
    "-march=${HOST_ARCH_LEVEL}"
    "-${HOST_OPT_LEVEL}"
    -g
    -fno-omit-frame-pointer
    -fno-optimize-sibling-calls
    -fno-strict-aliasing
    -fno-exceptions
    -fno-rtti
    -fsanitize=address,undefined
    -fno-sanitize-recover=all
    -fcolor-diagnostics
)
target_link_options(
  fuzz_sanitizers
  INTERFACE
    -fsanitize=address,undefined
    -fno-sanitize-recover=all
)

add_library(fuzz_cov INTERFACE)
target_compile_options(fuzz_cov INTERFACE -fsanitize=fuzzer-no-link)

add_library(fuzz_link INTERFACE)
target_link_options(fuzz_link INTERFACE -fsanitize=fuzzer)

include("${HOST_DIR}/shims/HostLibs.cmake")
erebus_add_host_libs(
  EREBUS_ROOT "${EREBUS_ROOT}"
  SHIMS_DIR "${HOST_DIR}/shims"
  EXTRA_LIBS fuzz_sanitizers fuzz_cov
)

# Isolated scalar crypto subproject avoids C++20 module name collisions with host_crypto.
include(ExternalProject)
set(_scalar_build_dir "${CMAKE_CURRENT_BINARY_DIR}/scalar_crypto_build")
set(_scalar_lib "${_scalar_build_dir}/libscalar_crypto_bridge.so")
ExternalProject_Add(
  scalar_crypto_ep
  SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/scalar_crypto"
  BINARY_DIR "${_scalar_build_dir}"
  CMAKE_ARGS
    "-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
    "-DCMAKE_CXX_STDLIB_MODULES_JSON=${CMAKE_CXX_STDLIB_MODULES_JSON}"
    "-DHOST_STDLIB_IS_LIBCXX=${HOST_STDLIB_IS_LIBCXX}"
    "-DHOST_ARCH_LEVEL=${HOST_ARCH_LEVEL}"
    "-DHOST_OPT_LEVEL=${HOST_OPT_LEVEL}"
    "-DEREBUS_CLANG_TIDY=${EREBUS_CLANG_TIDY}"
  BUILD_ALWAYS ON
  BUILD_BYPRODUCTS "${_scalar_lib}"
  INSTALL_COMMAND ""
)
if(TARGET format)
  add_custom_target(
    format_scalar_crypto_ep
    COMMAND "${CMAKE_COMMAND}" --build "${_scalar_build_dir}" --target format
    DEPENDS scalar_crypto_ep
    COMMENT "clang-format: scalar_crypto_ep"
    VERBATIM
  )
  add_dependencies(format format_scalar_crypto_ep)
endif()
if(TARGET format_check)
  add_custom_target(
    format_check_scalar_crypto_ep
    COMMAND "${CMAKE_COMMAND}" --build "${_scalar_build_dir}" --target format_check
    DEPENDS scalar_crypto_ep
    COMMENT "clang-format: checking scalar_crypto_ep"
    VERBATIM
  )
  add_dependencies(format_check format_check_scalar_crypto_ep)
endif()
add_library(host_crypto_scalar_bridge SHARED IMPORTED GLOBAL)
add_dependencies(host_crypto_scalar_bridge scalar_crypto_ep)
set_target_properties(
  host_crypto_scalar_bridge
  PROPERTIES
    IMPORTED_LOCATION "${_scalar_lib}"
    INTERFACE_INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/scalar_crypto"
)

function(add_host_fuzzer name src)
  add_executable("${name}" "${CMAKE_CURRENT_SOURCE_DIR}/${src}")
  target_link_libraries(
    "${name}"
    PRIVATE
      fuzz_sanitizers
      fuzz_cov
      fuzz_link
      host_strict_warnings
      ${ARGN}
  )
  erebus_code_quality("${name}")
endfunction()

add_host_fuzzer(fuzz_orbis_disk fuzz_orbis_disk.cpp host_shims host_liborbis)
add_host_fuzzer(fuzz_orbis_btree fuzz_orbis_btree.cpp host_shims host_liborbis)
add_host_fuzzer(fuzz_orbis_lz4 fuzz_orbis_lz4.cpp host_shims host_liborbis)
add_host_fuzzer(fuzz_orbis_zstd fuzz_orbis_zstd.cpp host_shims host_liborbis)
add_host_fuzzer(fuzz_crypto fuzz_crypto.cpp host_crypto host_crypto_scalar_bridge)
target_link_options(fuzz_crypto PRIVATE "-Wl,-rpath,${_scalar_build_dir}")
add_host_fuzzer(fuzz_entropy fuzz_entropy.cpp host_entropy host_simd)
add_host_fuzzer(fuzz_orbis_verity fuzz_orbis_verity.cpp host_shims host_liborbis)
add_host_fuzzer(fuzz_orbis_stateful fuzz_orbis_stateful.cpp host_shims host_liborbis)
add_host_fuzzer(fuzz_ipc_vfs fuzz_ipc_vfs.cpp host_shims host_svc_vfs host_svc_orbis host_vfs_server)
add_host_fuzzer(fuzz_ipc_orbis_admin fuzz_ipc_orbis_admin.cpp host_shims host_svc_orbis host_vfs_server)

add_executable(seed_gen "${CMAKE_CURRENT_SOURCE_DIR}/seed_gen.cpp")
target_link_libraries(
  seed_gen
  PRIVATE
    fuzz_sanitizers
    host_strict_warnings
    host_shims
    host_liborbis
    host_svc_orbis
    host_svc_vfs
    host_vfs_server
)
erebus_code_quality(seed_gen)
