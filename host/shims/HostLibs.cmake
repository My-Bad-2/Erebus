include_guard(GLOBAL)

# Defines host-compiled Erebus libraries and host shims without embedding any
# sanitizer or fuzzer flags. Callers pass compile/link interface targets via EXTRA_LIBS.
function(erebus_add_host_libs)
  cmake_parse_arguments(PARSE_ARGV 0 ARG "" "EREBUS_ROOT;SHIMS_DIR" "EXTRA_LIBS")
  if(NOT ARG_EREBUS_ROOT OR NOT ARG_SHIMS_DIR)
    message(FATAL_ERROR "erebus_add_host_libs: EREBUS_ROOT and SHIMS_DIR are required")
  endif()

  set(_root "${ARG_EREBUS_ROOT}")
  set(_shims "${ARG_SHIMS_DIR}")
  set(_extra ${ARG_EXTRA_LIBS})

  if(NOT TARGET host_erebus_warnings)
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
  endif()

  if(NOT TARGET host_strict_warnings)
    add_library(host_strict_warnings INTERFACE)
    target_compile_options(host_strict_warnings INTERFACE -Wall -Wextra -Werror -Wno-gnu)
  endif()

  set(_base_modules
      "${_root}/common/base/interface/bitfield.cppm"
      "${_root}/common/base/interface/bitmask.cppm"
      "${_root}/common/base/interface/bmi_word.cppm"
      "${_root}/common/base/interface/endian.cppm"
      "${_root}/common/base/interface/maths.cppm"
      "${_root}/common/base/interface/string.cppm"
      "${_root}/common/base/interface/chrono.cppm"
      "${_root}/common/base/interface/base.cppm"
  )
  set(_base_headers
      "${_root}/common/base/include/macros/compiler.h"
      "${_root}/common/base/include/macros/bitfield.hpp"
  )

  add_library(host_base STATIC)
  target_sources(
    host_base
    PUBLIC FILE_SET HEADERS BASE_DIRS "${_root}/common/base/include" FILES ${_base_headers}
    PUBLIC FILE_SET CXX_MODULES BASE_DIRS "${_root}/common/base/interface" FILES ${_base_modules}
  )
  target_compile_definitions(host_base PUBLIC KLIB_USER)
  target_link_libraries(host_base PRIVATE ${_extra} host_erebus_warnings)

  set(_api_modules
      "${_root}/common/api/interface/errors.cppm"
      "${_root}/common/api/interface/abi.cppm"
      "${_root}/common/api/interface/pci_regs.cppm"
      "${_root}/common/api/interface/api.cppm"
  )
  add_library(host_api STATIC)
  target_sources(
    host_api
    PUBLIC FILE_SET CXX_MODULES BASE_DIRS "${_root}/common/api/interface" FILES ${_api_modules}
  )
  target_link_libraries(host_api PRIVATE ${_extra} host_erebus_warnings PUBLIC host_base)

  set(_simd_modules
      "${_root}/common/simd/interface/features.cppm"
      "${_root}/common/simd/interface/runtime.cppm"
      "${_root}/common/simd/interface/ct.cppm"
      "${_root}/common/simd/interface/swar.cppm"
      "${_root}/common/simd/interface/memory.cppm"
      "${_root}/common/simd/interface/vec128.cppm"
      "${_root}/common/simd/interface/vec256.cppm"
      "${_root}/common/simd/interface/vec512.cppm"
      "${_root}/common/simd/interface/aes.cppm"
      "${_root}/common/simd/interface/polyval.cppm"
      "${_root}/common/simd/interface/simd.cppm"
  )
  add_library(host_simd STATIC)
  target_sources(
    host_simd
    PUBLIC FILE_SET CXX_MODULES BASE_DIRS "${_root}/common/simd/interface" FILES ${_simd_modules}
  )
  target_link_libraries(host_simd PRIVATE ${_extra} host_erebus_warnings PUBLIC host_base)

  # Host libc wrapper module only (no common/libc/src so glibc/ASan provide memcpy/memset/etc.).
  add_library(host_libc STATIC)
  target_sources(
    host_libc
    PUBLIC
      FILE_SET CXX_MODULES
        BASE_DIRS "${_root}/common/libc/interface"
        FILES "${_root}/common/libc/interface/libc.cppm"
  )
  target_link_libraries(host_libc PRIVATE ${_extra} host_erebus_warnings PUBLIC host_base)

  set(_container_modules
      "${_root}/common/containers/interface/allocator.cppm"
      "${_root}/common/containers/interface/lock_policy.cppm"
      "${_root}/common/containers/interface/linked_list.cppm"
      "${_root}/common/containers/interface/avl_tree.cppm"
      "${_root}/common/containers/interface/ring_buffer.cppm"
      "${_root}/common/containers/interface/vector.cppm"
      "${_root}/common/containers/interface/hashmap.cppm"
      "${_root}/common/containers/interface/bplus_tree.cppm"
      "${_root}/common/containers/interface/containers.cppm"
  )
  add_library(host_containers STATIC)
  target_sources(
    host_containers
    PUBLIC
      FILE_SET CXX_MODULES
        BASE_DIRS "${_root}/common/containers/interface"
        FILES ${_container_modules}
  )
  target_link_libraries(host_containers PRIVATE ${_extra} host_erebus_warnings PUBLIC host_libc)

  file(GLOB_RECURSE _crypto_sources CONFIGURE_DEPENDS "${_root}/common/crypto/src/*.cpp")
  set(_crypto_internal_modules
      "${_root}/common/crypto/src/internal/wipe.cppm"
      "${_root}/common/crypto/src/internal/aes_gcm_siv.cppm"
      "${_root}/common/crypto/src/internal/blake2b.cppm"
      "${_root}/common/crypto/src/internal/blake3.cppm"
      "${_root}/common/crypto/src/internal/chacha20.cppm"
      "${_root}/common/crypto/src/internal/poly1305.cppm"
  )
  set(_crypto_modules
      "${_root}/common/crypto/interface/bytes.cppm"
      "${_root}/common/crypto/interface/blake2b.cppm"
      "${_root}/common/crypto/interface/blake3.cppm"
      "${_root}/common/crypto/interface/chacha20.cppm"
      "${_root}/common/crypto/interface/siphash.cppm"
      "${_root}/common/crypto/interface/crypto.cppm"
      "${_root}/common/crypto/interface/aead.cppm"
      "${_root}/common/crypto/interface/aes_gcm_siv.cppm"
  )
  add_library(host_crypto STATIC)
  target_sources(
    host_crypto
    PRIVATE ${_crypto_sources}
    PRIVATE
      FILE_SET internal_modules
        TYPE CXX_MODULES
        BASE_DIRS "${_root}/common/crypto/src"
        FILES ${_crypto_internal_modules}
    PUBLIC FILE_SET CXX_MODULES BASE_DIRS "${_root}/common/crypto/interface" FILES ${_crypto_modules}
  )
  target_link_libraries(
    host_crypto
    PRIVATE ${_extra} host_erebus_warnings host_simd
    PUBLIC host_libc
  )

  file(GLOB_RECURSE _hash_sources CONFIGURE_DEPENDS "${_root}/common/hash/src/*.cpp")
  set(_hash_internal_modules "${_root}/common/hash/src/internal/xxh3_simd.cppm")
  set(_hash_modules
      "${_root}/common/hash/interface/xxh_common.cppm"
      "${_root}/common/hash/interface/xxh32.cppm"
      "${_root}/common/hash/interface/xxh64.cppm"
      "${_root}/common/hash/interface/xxh3.cppm"
      "${_root}/common/hash/interface/xxh.cppm"
      "${_root}/common/hash/interface/hash.cppm"
  )
  add_library(host_hash STATIC)
  target_sources(
    host_hash
    PRIVATE ${_hash_sources}
    PRIVATE
      FILE_SET internal_modules
        TYPE CXX_MODULES
        BASE_DIRS "${_root}/common/hash/src"
        FILES ${_hash_internal_modules}
    PUBLIC FILE_SET CXX_MODULES BASE_DIRS "${_root}/common/hash/interface" FILES ${_hash_modules}
  )
  target_link_libraries(
    host_hash
    PRIVATE ${_extra} host_erebus_warnings host_simd
    PUBLIC host_libc
  )

  file(GLOB_RECURSE _entropy_sources CONFIGURE_DEPENDS "${_root}/common/entropy/src/*.cpp")
  set(_entropy_internal_modules "${_root}/common/entropy/src/internal/simd_dispatch.cppm")
  set(_entropy_modules
      "${_root}/common/entropy/interface/bitstream.cppm"
      "${_root}/common/entropy/interface/histogram.cppm"
      "${_root}/common/entropy/interface/fse.cppm"
      "${_root}/common/entropy/interface/huffman.cppm"
      "${_root}/common/entropy/interface/entropy.cppm"
  )
  add_library(host_entropy STATIC)
  target_sources(
    host_entropy
    PRIVATE ${_entropy_sources}
    PRIVATE
      FILE_SET internal_modules
        TYPE CXX_MODULES
        BASE_DIRS "${_root}/common/entropy/src"
        FILES ${_entropy_internal_modules}
    PUBLIC
      FILE_SET CXX_MODULES
        BASE_DIRS "${_root}/common/entropy/interface"
        FILES ${_entropy_modules}
  )
  target_link_libraries(
    host_entropy
    PRIVATE ${_extra} host_erebus_warnings host_simd
    PUBLIC host_libc
  )

  set(_format_modules
      "${_root}/common/format/interface/fixed_point.cppm"
      "${_root}/common/format/interface/format_string.cppm"
      "${_root}/common/format/interface/string_buffer.cppm"
      "${_root}/common/format/interface/formatters.cppm"
      "${_root}/common/format/interface/log.cppm"
      "${_root}/common/format/interface/kformat.cppm"
      "${_root}/common/format/interface/format.cppm"
  )
  add_library(host_format STATIC)
  target_sources(
    host_format
    PUBLIC FILE_SET CXX_MODULES BASE_DIRS "${_root}/common/format/interface" FILES ${_format_modules}
  )
  target_link_libraries(host_format PRIVATE ${_extra} host_erebus_warnings PUBLIC host_libc)

  add_library(host_cli STATIC)
  target_sources(
    host_cli
    PUBLIC
      FILE_SET CXX_MODULES
        BASE_DIRS "${_root}/common/cli/interface"
        FILES "${_root}/common/cli/interface/cli.cppm"
  )
  target_link_libraries(host_cli PRIVATE ${_extra} host_strict_warnings)

  file(GLOB_RECURSE _orbis_modules CONFIGURE_DEPENDS "${_root}/user/libs/liborbis/interface/*.cppm")
  file(GLOB_RECURSE _orbis_sources CONFIGURE_DEPENDS "${_root}/user/libs/liborbis/src/*.cpp")
  file(
    GLOB_RECURSE _orbis_internal_modules
    CONFIGURE_DEPENDS "${_root}/user/libs/liborbis/src/internal/*.cppm"
  )
  add_library(host_liborbis STATIC)
  target_sources(
    host_liborbis
    PRIVATE ${_orbis_sources}
    PRIVATE
      FILE_SET internal_modules
        TYPE CXX_MODULES
        BASE_DIRS "${_root}/user/libs/liborbis/src"
        FILES ${_orbis_internal_modules}
    PUBLIC
      FILE_SET CXX_MODULES
        BASE_DIRS "${_root}/user/libs/liborbis/interface"
        FILES ${_orbis_modules}
  )
  target_link_libraries(
    host_liborbis
    PRIVATE ${_extra} host_erebus_warnings host_hash host_entropy
    PUBLIC host_base host_containers host_crypto
  )

  add_library(host_sys STATIC)
  target_sources(
    host_sys
    PRIVATE
      "${_shims}/host_sys_ctrl.cpp"
      "${_shims}/host_syscalls.cpp"
    PUBLIC
      FILE_SET sys_modules
        TYPE CXX_MODULES
        BASE_DIRS "${_root}/user/libs/libsys/interface"
        FILES
          "${_root}/user/libs/libsys/interface/abi.cppm"
          "${_root}/user/libs/libsys/interface/syscalls.cppm"
          "${_root}/user/libs/libsys/interface/sys.cppm"
    PUBLIC
      FILE_SET shim_modules
        TYPE CXX_MODULES
        BASE_DIRS "${_shims}"
        FILES
          "${_shims}/sys_invoker.cppm"
          "${_shims}/host_sys_ctrl.cppm"
  )
  target_link_libraries(
    host_sys
    PRIVATE ${_extra} host_erebus_warnings
    PUBLIC host_api host_format
  )

  file(GLOB _rt_modules CONFIGURE_DEPENDS "${_root}/user/libs/librt/interface/*.cppm")
  list(REMOVE_ITEM _rt_modules
    "${_root}/user/libs/librt/interface/heap.cppm"
    "${_root}/user/libs/librt/interface/tls.cppm"
  )
  add_library(host_rt STATIC)
  target_sources(
    host_rt
    PRIVATE "${_shims}/host_rt.cpp"
    PUBLIC
      FILE_SET rt_modules
        TYPE CXX_MODULES
        BASE_DIRS "${_root}/user/libs/librt/interface"
        FILES ${_rt_modules}
    PUBLIC
      FILE_SET rt_shim_modules
        TYPE CXX_MODULES
        BASE_DIRS "${_shims}"
        FILES
          "${_shims}/rt_heap.cppm"
          "${_shims}/rt_build_info.cppm"
  )
  target_link_libraries(
    host_rt
    PRIVATE ${_extra} host_erebus_warnings
    PUBLIC host_sys host_containers host_format
  )

  file(GLOB _vfs_server_modules CONFIGURE_DEPENDS "${_root}/user/libs/libvfs-server/interface/*.cppm")
  file(GLOB _vfs_server_sources CONFIGURE_DEPENDS "${_root}/user/libs/libvfs-server/src/*.cpp")
  add_library(host_vfs_server STATIC)
  target_sources(
    host_vfs_server
    PRIVATE ${_vfs_server_sources}
    PUBLIC
      FILE_SET CXX_MODULES
        BASE_DIRS "${_root}/user/libs/libvfs-server/interface"
        FILES ${_vfs_server_modules}
  )
  target_link_libraries(host_vfs_server PRIVATE ${_extra} host_erebus_warnings PUBLIC host_rt)

  file(GLOB _orbis_srv_modules CONFIGURE_DEPENDS "${_root}/user/orbis/interface/*.cppm")
  file(GLOB _orbis_srv_sources CONFIGURE_DEPENDS "${_root}/user/orbis/src/*.cpp")
  list(REMOVE_ITEM _orbis_srv_sources "${_root}/user/orbis/src/main.cpp")
  add_library(host_svc_orbis STATIC)
  target_sources(
    host_svc_orbis
    PRIVATE ${_orbis_srv_sources}
    PUBLIC
      FILE_SET CXX_MODULES
        BASE_DIRS "${_root}/user/orbis/interface"
        FILES ${_orbis_srv_modules}
  )
  target_link_libraries(
    host_svc_orbis
    PRIVATE ${_extra} host_erebus_warnings
    PUBLIC host_rt host_vfs_server host_liborbis
  )

  file(GLOB _vfs_svc_sources CONFIGURE_DEPENDS "${_root}/user/vfs/src/*.cpp")
  list(REMOVE_ITEM _vfs_svc_sources "${_root}/user/vfs/src/main.cpp")
  add_library(host_svc_vfs STATIC)
  target_sources(
    host_svc_vfs
    PRIVATE ${_vfs_svc_sources}
    PUBLIC
      FILE_SET CXX_MODULES
        BASE_DIRS "${_root}/user/vfs/interface"
        FILES "${_root}/user/vfs/interface/vfs.cppm"
  )
  target_link_libraries(
    host_svc_vfs
    PRIVATE ${_extra} host_erebus_warnings
    PUBLIC host_rt host_vfs_server
  )

  add_library(host_shims STATIC)
  target_sources(
    host_shims
    PUBLIC
      FILE_SET CXX_MODULES
        BASE_DIRS "${_shims}"
        FILES
          "${_shims}/host_disk.cppm"
          "${_shims}/host_blk_driver.cppm"
  )
  target_link_libraries(
    host_shims
    PRIVATE ${_extra} host_strict_warnings
    PUBLIC host_liborbis host_rt host_vfs_server host_svc_orbis
  )

  if(COMMAND erebus_code_quality)
    erebus_code_quality(host_sys)
    erebus_code_quality(host_rt)
    erebus_code_quality(host_shims)
  endif()
endfunction()
