cmake_minimum_required(VERSION 4.5)

set(EREBUS_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/HostStdModule.cmake")
erebus_configure_host_std_module()

project(ErebusHost LANGUAGES CXX)

if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  message(FATAL_ERROR "Host build requires Clang; got ${CMAKE_CXX_COMPILER_ID}")
endif()

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(HOST_FUZZ "Build sanitized libFuzzer targets under host/fuzz/" OFF)
set(HOST_ARCH_LEVEL "x86-64-v2" CACHE STRING "Host microarchitecture (-march)")
set(HOST_OPT_LEVEL "O2" CACHE STRING "Optimization level for host builds")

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
    BUILD_ALWAYS ON
    INSTALL_COMMAND ""
  )
endif()
