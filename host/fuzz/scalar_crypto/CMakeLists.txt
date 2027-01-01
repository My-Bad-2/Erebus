cmake_minimum_required(VERSION 4.5)

if(HOST_STDLIB_IS_LIBCXX)
  string(STRIP "${CMAKE_CXX_FLAGS_INIT} -stdlib=libc++" CMAKE_CXX_FLAGS_INIT)
  string(STRIP "${CMAKE_SHARED_LINKER_FLAGS_INIT} -stdlib=libc++" CMAKE_SHARED_LINKER_FLAGS_INIT)
endif()

project(ErebusScalarCrypto LANGUAGES CXX)

set(EREBUS_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../..")
include("${EREBUS_ROOT}/cmake/CodeQuality.cmake")

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS ON)

set(HOST_ARCH_LEVEL "x86-64-v2" CACHE STRING "Host microarchitecture (-march)")
set(HOST_OPT_LEVEL "O2" CACHE STRING "Optimization level")

add_library(scalar_san INTERFACE)
target_compile_options(
  scalar_san
  INTERFACE
    "-march=${HOST_ARCH_LEVEL}"
    "-${HOST_OPT_LEVEL}"
    -g
    -fPIC
    -fvisibility=hidden
    -fno-omit-frame-pointer
    -fno-optimize-sibling-calls
    -fno-strict-aliasing
    -fno-exceptions
    -fno-rtti
    -fsanitize=address,undefined,fuzzer-no-link
    -fno-sanitize-recover=all
    -Wno-gnu
)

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

add_library(kbase STATIC)
target_sources(
  kbase
  PUBLIC FILE_SET HEADERS BASE_DIRS "${EREBUS_ROOT}/common/base/include" FILES ${_base_headers}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS "${EREBUS_ROOT}/common/base/interface" FILES ${_base_modules}
)
target_link_libraries(kbase PRIVATE scalar_san)

add_library(klibc STATIC)
target_sources(
  klibc
  PUBLIC
    FILE_SET CXX_MODULES
      BASE_DIRS "${EREBUS_ROOT}/common/libc/interface"
      FILES "${EREBUS_ROOT}/common/libc/interface/libc.cppm"
)
target_link_libraries(klibc PRIVATE scalar_san PUBLIC kbase)

add_library(simd_scalar STATIC)
target_sources(
  simd_scalar
  PUBLIC
    FILE_SET CXX_MODULES
      BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}"
      FILES "${CMAKE_CURRENT_SOURCE_DIR}/simd.cppm"
)
target_link_libraries(simd_scalar PRIVATE scalar_san PUBLIC kbase)
erebus_code_quality(simd_scalar)

file(GLOB_RECURSE _crypto_sources CONFIGURE_DEPENDS "${EREBUS_ROOT}/common/crypto/src/*.cpp")
set(_crypto_internal_modules
    "${EREBUS_ROOT}/common/crypto/src/internal/wipe.cppm"
    "${EREBUS_ROOT}/common/crypto/src/internal/aes_gcm_siv.cppm"
    "${EREBUS_ROOT}/common/crypto/src/internal/blake2b.cppm"
    "${EREBUS_ROOT}/common/crypto/src/internal/blake3.cppm"
    "${EREBUS_ROOT}/common/crypto/src/internal/chacha20.cppm"
    "${EREBUS_ROOT}/common/crypto/src/internal/poly1305.cppm"
)
set(_crypto_modules
    "${EREBUS_ROOT}/common/crypto/interface/bytes.cppm"
    "${EREBUS_ROOT}/common/crypto/interface/blake2b.cppm"
    "${EREBUS_ROOT}/common/crypto/interface/blake3.cppm"
    "${EREBUS_ROOT}/common/crypto/interface/chacha20.cppm"
    "${EREBUS_ROOT}/common/crypto/interface/siphash.cppm"
    "${EREBUS_ROOT}/common/crypto/interface/crypto.cppm"
    "${EREBUS_ROOT}/common/crypto/interface/aead.cppm"
    "${EREBUS_ROOT}/common/crypto/interface/aes_gcm_siv.cppm"
)
add_library(crypto_scalar STATIC)
target_sources(
  crypto_scalar
  PRIVATE ${_crypto_sources}
  PRIVATE
    FILE_SET internal_modules
      TYPE CXX_MODULES
      BASE_DIRS "${EREBUS_ROOT}/common/crypto/src"
      FILES ${_crypto_internal_modules}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS "${EREBUS_ROOT}/common/crypto/interface" FILES ${_crypto_modules}
)
target_compile_definitions(crypto_scalar PRIVATE EREBUS_CRYPTO_SCALAR_ONLY)
target_link_libraries(crypto_scalar PRIVATE scalar_san simd_scalar PUBLIC klibc)

add_library(scalar_crypto_bridge SHARED "${CMAKE_CURRENT_SOURCE_DIR}/scalar_bridge.cpp")
target_sources(
  scalar_crypto_bridge
  PUBLIC
    FILE_SET HEADERS
      BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}"
      FILES "${CMAKE_CURRENT_SOURCE_DIR}/scalar_crypto.hpp"
)
target_include_directories(scalar_crypto_bridge PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(scalar_crypto_bridge PRIVATE crypto_scalar scalar_san)
target_link_options(
  scalar_crypto_bridge
  PRIVATE
    -fsanitize=address,undefined
    -fno-sanitize-recover=all
    -Wl,-Bsymbolic
)
erebus_code_quality(scalar_crypto_bridge)
