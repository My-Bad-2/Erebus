cmake_minimum_required(VERSION 4.5)

set(EREBUS_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")

# Synthesize a host libstdc++ module manifest that also exports std::uint128_t/int128_t,
# matching the freestanding manifest expected by common/containers and common/crypto.
find_program(HOST_CLANGXX NAMES clang++ REQUIRED)
execute_process(
  COMMAND "${HOST_CLANGXX}" -print-file-name=libstdc++.modules.json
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
file(APPEND "${_gen_std_dir}/std.cc" "
// Host fuzz shim: expose GNU 128-bit integer aliases matching freestanding-libstdcxx.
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

project(ErebusHostFuzz LANGUAGES CXX)

if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  message(FATAL_ERROR "Host fuzz suite requires Clang; got ${CMAKE_CXX_COMPILER_ID}")
endif()

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(HOST_ARCH_LEVEL "x86-64-v2" CACHE STRING "Host microarchitecture (-march)")
set(HOST_OPT_LEVEL "O2" CACHE STRING "Optimization level for fuzz builds (O1 or O2)")

# Sanitizer flags (applied to every library and executable in the fuzz build).
add_library(host_sanitizers INTERFACE)
target_compile_options(
  host_sanitizers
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
  host_sanitizers
  INTERFACE
    -fsanitize=address,undefined
    -fno-sanitize-recover=all
)

# Coverage instrumentation for libraries (link -fsanitize=fuzzer only on fuzz executables).
add_library(host_fuzz_cov INTERFACE)
target_compile_options(host_fuzz_cov INTERFACE -fsanitize=fuzzer-no-link)

add_library(host_fuzz_link INTERFACE)
target_link_options(host_fuzz_link INTERFACE -fsanitize=fuzzer)

# Warnings matching cmake/CompilerFlags.cmake for reused Erebus code.
add_library(host_erebus_warnings INTERFACE)
target_compile_options(
  host_erebus_warnings
  INTERFACE
    -Wall
    -Wextra
    -Wno-unused-parameter
    -Wno-missing-field-initializers
    -Wno-gnu
    -Wno-pass-failed
    -Werror=return-type
    -Werror=uninitialized
    -Werror=sometimes-uninitialized
    -Werror=array-bounds
    -Werror=dangling
    -Werror=return-stack-address
    -Werror=division-by-zero
    -Werror=shift-count-overflow
    -Werror=shift-count-negative
    -Werror=null-dereference
    -Werror=nonnull
    -Werror=sizeof-pointer-memaccess
    -Werror=memset-transposed-args
    -Werror=unsequenced
    -Werror=infinite-recursion
    -Werror=self-move
    -Werror=mismatched-new-delete
    -Werror=free-nonheap-object
    -Werror=format
)

# Strict zero-warning policy for host shims and fuzz harnesses.
add_library(host_fuzz_warnings INTERFACE)
target_compile_options(
  host_fuzz_warnings
  INTERFACE
    -Wall
    -Wextra
    -Werror
    -Wno-gnu
)

# ------------------------------------------------------------------------------
# Reused Erebus libraries compiled for host (ulib namespace, -DKLIB_USER)
# ------------------------------------------------------------------------------
set(_base_modules
    "${EREBUS_ROOT}/common/base/interface/bitfield.cppm"
    "${EREBUS_ROOT}/common/base/interface/bitmask.cppm"
    "${EREBUS_ROOT}/common/base/interface/bmi_word.cppm"
    "${EREBUS_ROOT}/common/base/interface/endian.cppm"
    "${EREBUS_ROOT}/common/base/interface/maths.cppm"
    "${EREBUS_ROOT}/common/base/interface/string.cppm"
    "${EREBUS_ROOT}/common/base/interface/chrono.cppm"
    "${EREBUS_ROOT}/common/base/interface/base.cppm"
)
set(_base_headers
    "${EREBUS_ROOT}/common/base/include/macros/compiler.h"
    "${EREBUS_ROOT}/common/base/include/macros/bitfield.hpp"
)

add_library(host_base STATIC)
target_sources(
  host_base
  PUBLIC FILE_SET HEADERS BASE_DIRS "${EREBUS_ROOT}/common/base/include" FILES ${_base_headers}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS "${EREBUS_ROOT}/common/base/interface" FILES ${_base_modules}
)
target_compile_definitions(host_base PUBLIC KLIB_USER)
target_link_libraries(host_base PRIVATE host_sanitizers host_fuzz_cov host_erebus_warnings)

set(_api_modules
    "${EREBUS_ROOT}/common/api/interface/errors.cppm"
    "${EREBUS_ROOT}/common/api/interface/abi.cppm"
    "${EREBUS_ROOT}/common/api/interface/pci_regs.cppm"
    "${EREBUS_ROOT}/common/api/interface/api.cppm"
)
add_library(host_api STATIC)
target_sources(
  host_api
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS "${EREBUS_ROOT}/common/api/interface" FILES ${_api_modules}
)
target_link_libraries(
  host_api
  PRIVATE host_sanitizers host_fuzz_cov host_erebus_warnings
  PUBLIC host_base
)

set(_simd_modules
    "${EREBUS_ROOT}/common/simd/interface/isa.cppm"
    "${EREBUS_ROOT}/common/simd/interface/arch_x86.cppm"
    "${EREBUS_ROOT}/common/simd/interface/simd.cppm"
)
add_library(host_simd STATIC)
target_sources(
  host_simd
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS "${EREBUS_ROOT}/common/simd/interface" FILES ${_simd_modules}
)
target_link_libraries(
  host_simd
  PRIVATE host_sanitizers host_fuzz_cov host_erebus_warnings
  PUBLIC host_base
)

# Host libc wrapper module only (no common/libc/src so ASan intercepts memcpy/memset/etc.).
add_library(host_libc STATIC)
target_sources(
  host_libc
  PUBLIC
    FILE_SET CXX_MODULES
      BASE_DIRS "${EREBUS_ROOT}/common/libc/interface"
      FILES "${EREBUS_ROOT}/common/libc/interface/libc.cppm"
)
target_link_libraries(
  host_libc
  PRIVATE host_sanitizers host_fuzz_cov host_erebus_warnings
  PUBLIC host_base
)

set(_container_modules
    "${EREBUS_ROOT}/common/containers/interface/allocator.cppm"
    "${EREBUS_ROOT}/common/containers/interface/lock_policy.cppm"
    "${EREBUS_ROOT}/common/containers/interface/linked_list.cppm"
    "${EREBUS_ROOT}/common/containers/interface/avl_tree.cppm"
    "${EREBUS_ROOT}/common/containers/interface/ring_buffer.cppm"
    "${EREBUS_ROOT}/common/containers/interface/vector.cppm"
    "${EREBUS_ROOT}/common/containers/interface/hashmap.cppm"
    "${EREBUS_ROOT}/common/containers/interface/bplus_tree.cppm"
    "${EREBUS_ROOT}/common/containers/interface/containers.cppm"
)
add_library(host_containers STATIC)
target_sources(
  host_containers
  PUBLIC
    FILE_SET CXX_MODULES
      BASE_DIRS "${EREBUS_ROOT}/common/containers/interface"
      FILES ${_container_modules}
)
target_link_libraries(
  host_containers
  PRIVATE host_sanitizers host_fuzz_cov host_erebus_warnings
  PUBLIC host_libc
)

file(GLOB _crypto_sources CONFIGURE_DEPENDS "${EREBUS_ROOT}/common/crypto/src/*.cpp")
set(_crypto_modules
    "${EREBUS_ROOT}/common/crypto/interface/bytes.cppm"
    "${EREBUS_ROOT}/common/crypto/interface/blake2b.cppm"
    "${EREBUS_ROOT}/common/crypto/interface/blake3.cppm"
    "${EREBUS_ROOT}/common/crypto/interface/chacha20.cppm"
    "${EREBUS_ROOT}/common/crypto/interface/siphash.cppm"
    "${EREBUS_ROOT}/common/crypto/interface/crypto.cppm"
    "${EREBUS_ROOT}/common/crypto/interface/aead.cppm"
)
add_library(host_crypto STATIC)
target_sources(
  host_crypto
  PRIVATE ${_crypto_sources}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS "${EREBUS_ROOT}/common/crypto/interface" FILES ${_crypto_modules}
)
target_link_libraries(
  host_crypto
  PRIVATE host_sanitizers host_fuzz_cov host_erebus_warnings host_simd
  PUBLIC host_libc
)

set(_format_modules
    "${EREBUS_ROOT}/common/format/interface/fixed_point.cppm"
    "${EREBUS_ROOT}/common/format/interface/format_string.cppm"
    "${EREBUS_ROOT}/common/format/interface/string_buffer.cppm"
    "${EREBUS_ROOT}/common/format/interface/formatters.cppm"
    "${EREBUS_ROOT}/common/format/interface/log.cppm"
    "${EREBUS_ROOT}/common/format/interface/kformat.cppm"
    "${EREBUS_ROOT}/common/format/interface/format.cppm"
)
add_library(host_format STATIC)
target_sources(
  host_format
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS "${EREBUS_ROOT}/common/format/interface" FILES ${_format_modules}
)
target_link_libraries(
  host_format
  PRIVATE host_sanitizers host_fuzz_cov host_erebus_warnings
  PUBLIC host_libc
)

# ------------------------------------------------------------------------------
# Scalar crypto differential library (built in isolated sub-project so its
# `erebus.crypto` / `erebus.simd` module names never collide with host_crypto).
# ------------------------------------------------------------------------------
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
    "-DHOST_ARCH_LEVEL=${HOST_ARCH_LEVEL}"
    "-DHOST_OPT_LEVEL=${HOST_OPT_LEVEL}"
  BUILD_ALWAYS ON
  BUILD_BYPRODUCTS "${_scalar_lib}"
  INSTALL_COMMAND ""
)
add_library(host_crypto_scalar_bridge SHARED IMPORTED GLOBAL)
add_dependencies(host_crypto_scalar_bridge scalar_crypto_ep)
set_target_properties(
  host_crypto_scalar_bridge
  PROPERTIES
    IMPORTED_LOCATION "${_scalar_lib}"
    INTERFACE_INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/shims/simd_scalar"
)

# ------------------------------------------------------------------------------
# Orbis filesystem library (100% unmodified user/libs/liborbis)
# ------------------------------------------------------------------------------
file(GLOB _orbis_modules CONFIGURE_DEPENDS "${EREBUS_ROOT}/user/libs/liborbis/interface/*.cppm")
add_library(host_liborbis STATIC)
target_sources(
  host_liborbis
  PUBLIC
    FILE_SET CXX_MODULES
      BASE_DIRS "${EREBUS_ROOT}/user/libs/liborbis/interface"
      FILES ${_orbis_modules}
)
target_link_libraries(
  host_liborbis
  PRIVATE host_sanitizers host_fuzz_cov host_erebus_warnings
  PUBLIC host_base host_containers host_crypto
)

# ------------------------------------------------------------------------------
# Mocked sys + rt for unmodified libvfs-server, user/orbis, and user/vfs
# ------------------------------------------------------------------------------
add_library(host_sys STATIC)
target_sources(
  host_sys
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/shims/host_sys_ctrl.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/shims/host_syscalls.cpp"
  PUBLIC
    FILE_SET sys_modules
      TYPE CXX_MODULES
      BASE_DIRS "${EREBUS_ROOT}/user/libs/libsys/interface"
      FILES
        "${EREBUS_ROOT}/user/libs/libsys/interface/abi.cppm"
        "${EREBUS_ROOT}/user/libs/libsys/interface/syscalls.cppm"
        "${EREBUS_ROOT}/user/libs/libsys/interface/sys.cppm"
  PUBLIC
    FILE_SET shim_modules
      TYPE CXX_MODULES
      BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/shims"
      FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/shims/sys_invoker.cppm"
        "${CMAKE_CURRENT_SOURCE_DIR}/shims/host_sys_ctrl.cppm"
)
target_link_libraries(
  host_sys
  PRIVATE host_sanitizers host_fuzz_cov host_erebus_warnings
  PUBLIC host_api host_format
)

file(GLOB _rt_modules CONFIGURE_DEPENDS "${EREBUS_ROOT}/user/libs/librt/interface/*.cppm")
list(REMOVE_ITEM _rt_modules
  "${EREBUS_ROOT}/user/libs/librt/interface/heap.cppm"
  "${EREBUS_ROOT}/user/libs/librt/interface/tls.cppm"
)
add_library(host_rt STATIC)
target_sources(
  host_rt
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/shims/host_rt.cpp"
  PUBLIC
    FILE_SET rt_modules
      TYPE CXX_MODULES
      BASE_DIRS "${EREBUS_ROOT}/user/libs/librt/interface"
      FILES ${_rt_modules}
  PUBLIC
    FILE_SET rt_shim_modules
      TYPE CXX_MODULES
      BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/shims"
      FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/shims/rt_heap.cppm"
        "${CMAKE_CURRENT_SOURCE_DIR}/shims/rt_build_info.cppm"
)
target_link_libraries(
  host_rt
  PRIVATE host_sanitizers host_fuzz_cov host_erebus_warnings
  PUBLIC host_sys host_containers host_format
)

file(GLOB _vfs_server_modules CONFIGURE_DEPENDS "${EREBUS_ROOT}/user/libs/libvfs-server/interface/*.cppm")
file(GLOB _vfs_server_sources CONFIGURE_DEPENDS "${EREBUS_ROOT}/user/libs/libvfs-server/src/*.cpp")
add_library(host_vfs_server STATIC)
target_sources(
  host_vfs_server
  PRIVATE ${_vfs_server_sources}
  PUBLIC
    FILE_SET CXX_MODULES
      BASE_DIRS "${EREBUS_ROOT}/user/libs/libvfs-server/interface"
      FILES ${_vfs_server_modules}
)
target_link_libraries(
  host_vfs_server
  PRIVATE host_sanitizers host_fuzz_cov host_erebus_warnings
  PUBLIC host_rt
)

file(GLOB _orbis_srv_modules CONFIGURE_DEPENDS "${EREBUS_ROOT}/user/orbis/interface/*.cppm")
file(GLOB _orbis_srv_sources CONFIGURE_DEPENDS "${EREBUS_ROOT}/user/orbis/src/*.cpp")
list(REMOVE_ITEM _orbis_srv_sources "${EREBUS_ROOT}/user/orbis/src/main.cpp")
add_library(host_svc_orbis STATIC)
target_sources(
  host_svc_orbis
  PRIVATE ${_orbis_srv_sources}
  PUBLIC
    FILE_SET CXX_MODULES
      BASE_DIRS "${EREBUS_ROOT}/user/orbis/interface"
      FILES ${_orbis_srv_modules}
)
target_link_libraries(
  host_svc_orbis
  PRIVATE host_sanitizers host_fuzz_cov host_erebus_warnings
  PUBLIC host_rt host_vfs_server host_liborbis
)

file(GLOB _vfs_svc_sources CONFIGURE_DEPENDS "${EREBUS_ROOT}/user/vfs/src/*.cpp")
list(REMOVE_ITEM _vfs_svc_sources "${EREBUS_ROOT}/user/vfs/src/main.cpp")
add_library(host_svc_vfs STATIC)
target_sources(
  host_svc_vfs
  PRIVATE ${_vfs_svc_sources}
  PUBLIC
    FILE_SET CXX_MODULES
      BASE_DIRS "${EREBUS_ROOT}/user/vfs/interface"
      FILES "${EREBUS_ROOT}/user/vfs/interface/vfs.cppm"
)
target_link_libraries(
  host_svc_vfs
  PRIVATE host_sanitizers host_fuzz_cov host_erebus_warnings
  PUBLIC host_rt host_vfs_server
)

# ------------------------------------------------------------------------------
# Host disk / block driver / helper shims
# ------------------------------------------------------------------------------
add_library(host_shims STATIC)
target_sources(
  host_shims
  PUBLIC
    FILE_SET CXX_MODULES
      BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/shims"
      FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/shims/host_disk.cppm"
        "${CMAKE_CURRENT_SOURCE_DIR}/shims/host_blk_driver.cppm"
)
target_link_libraries(
  host_shims
  PRIVATE host_sanitizers host_fuzz_cov host_fuzz_warnings
  PUBLIC host_liborbis host_rt host_vfs_server host_svc_orbis
)

# ------------------------------------------------------------------------------
# Fuzz targets & seed generator
# ------------------------------------------------------------------------------
function(add_host_fuzzer name src)
  add_executable("${name}" "${CMAKE_CURRENT_SOURCE_DIR}/fuzz/${src}")
  target_link_libraries(
    "${name}"
    PRIVATE
      host_sanitizers
      host_fuzz_cov
      host_fuzz_link
      host_fuzz_warnings
      ${ARGN}
  )
endfunction()

add_host_fuzzer(fuzz_orbis_disk fuzz_orbis_disk.cpp host_shims host_liborbis)
add_host_fuzzer(fuzz_orbis_btree fuzz_orbis_btree.cpp host_shims host_liborbis)
add_host_fuzzer(fuzz_orbis_lz4 fuzz_orbis_lz4.cpp host_shims host_liborbis)
add_host_fuzzer(fuzz_crypto fuzz_crypto.cpp host_crypto host_crypto_scalar_bridge)
target_link_options(fuzz_crypto PRIVATE "-Wl,-rpath,${_scalar_build_dir}")
add_host_fuzzer(fuzz_orbis_verity fuzz_orbis_verity.cpp host_shims host_liborbis)
add_host_fuzzer(fuzz_orbis_stateful fuzz_orbis_stateful.cpp host_shims host_liborbis)
add_host_fuzzer(fuzz_ipc_vfs fuzz_ipc_vfs.cpp host_shims host_svc_vfs host_svc_orbis host_vfs_server)
add_host_fuzzer(fuzz_ipc_orbis_admin fuzz_ipc_orbis_admin.cpp host_shims host_svc_orbis host_vfs_server)

add_executable(seed_gen "${CMAKE_CURRENT_SOURCE_DIR}/fuzz/seed_gen.cpp")
target_link_libraries(
  seed_gen
  PRIVATE
    host_sanitizers
    host_fuzz_warnings
    host_shims
    host_liborbis
    host_svc_orbis
    host_svc_vfs
    host_vfs_server
)
