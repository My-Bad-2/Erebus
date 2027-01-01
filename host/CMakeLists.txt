cmake_minimum_required(VERSION 4.5)

set(EREBUS_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/HostStdModule.cmake")
erebus_configure_host_std_module()

project(ErebusHost LANGUAGES CXX)

include("${EREBUS_ROOT}/cmake/CodeQuality.cmake")

if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  message(FATAL_ERROR "Host build requires Clang; got ${CMAKE_CXX_COMPILER_ID}")
endif()

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(HOST_FUZZ "Build sanitized libFuzzer targets under host/fuzz/" OFF)
option(HOST_BUILD_TOOLS "Build host CLI tools under host/tools/" ON)
set(HOST_ARCH_LEVEL "x86-64-v2" CACHE STRING "Host microarchitecture (-march)")
set(HOST_OPT_LEVEL "O2" CACHE STRING "Optimization level for host builds")

include(CTest)

add_library(host_compile_flags INTERFACE)
target_compile_options(
  host_compile_flags
  INTERFACE
    "-march=${HOST_ARCH_LEVEL}"
    "-${HOST_OPT_LEVEL}"
    -g
    -fno-strict-aliasing
    -fno-exceptions
    -fno-rtti
    -fcolor-diagnostics
)

add_subdirectory(shims)
if(HOST_BUILD_TOOLS)
  add_subdirectory(tools/orbis)
endif()

if(HOST_FUZZ)
  include(ExternalProject)
  ExternalProject_Add(
    host_fuzz
    SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/fuzz"
    BINARY_DIR "${CMAKE_CURRENT_BINARY_DIR}/fuzz"
    CMAKE_ARGS
      "-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
      "-DHOST_STDLIB=${HOST_STDLIB}"
      "-DHOST_ARCH_LEVEL=${HOST_ARCH_LEVEL}"
      "-DHOST_OPT_LEVEL=${HOST_OPT_LEVEL}"
      "-DEREBUS_CLANG_TIDY=${EREBUS_CLANG_TIDY}"
    BUILD_ALWAYS ON
    INSTALL_COMMAND ""
  )
  if(TARGET format)
    add_custom_target(
      format_host_fuzz
      COMMAND "${CMAKE_COMMAND}" --build "${CMAKE_CURRENT_BINARY_DIR}/fuzz" --target format
      DEPENDS host_fuzz
      COMMENT "clang-format: host_fuzz"
      VERBATIM
    )
    add_dependencies(format format_host_fuzz)
  endif()
  if(TARGET format_check)
    add_custom_target(
      format_check_host_fuzz
      COMMAND "${CMAKE_COMMAND}" --build "${CMAKE_CURRENT_BINARY_DIR}/fuzz" --target format_check
      DEPENDS host_fuzz
      COMMENT "clang-format: checking host_fuzz"
      VERBATIM
    )
    add_dependencies(format_check format_check_host_fuzz)
  endif()
endif()
