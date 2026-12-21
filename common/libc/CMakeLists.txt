file(GLOB_RECURSE erebus_libc_sources CONFIGURE_DEPENDS "src/*.c" "src/*.cpp" "src/*.S")
file(GLOB_RECURSE erebus_libc_headers CONFIGURE_DEPENDS "include/*")

add_library(klibc STATIC)
add_library(erebus::klibc ALIAS klibc)

add_library(ulibc STATIC)
add_library(erebus::ulibc ALIAS ulibc)

target_sources(
  klibc
  PRIVATE ${erebus_libc_sources}
  PUBLIC FILE_SET HEADERS BASE_DIRS include FILES ${erebus_libc_headers}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES interface/libc.cppm
)
set_target_properties(klibc PROPERTIES SYSTEM TRUE)

target_sources(
  ulibc
  PRIVATE ${erebus_libc_sources}
  PUBLIC FILE_SET HEADERS BASE_DIRS include FILES ${erebus_libc_headers}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES interface/libc.cppm
)
set_target_properties(ulibc PROPERTIES SYSTEM TRUE)

# Link kbase/ubase (which transitively link freestanding::libstdcxx_headers) so the C++ <c*>
# wrapper headers in freestanding-libstdcxx resolve this target's ISO C headers (*.h).
target_link_libraries(
  klibc
  PRIVATE erebus::kernel_abi erebus::warnings erebus::ksimd
  PUBLIC erebus::kbase
)

target_link_libraries(
  ulibc
  PRIVATE erebus::user_abi erebus::warnings erebus::usimd
  PUBLIC erebus::ubase
)
target_compile_definitions(ulibc PRIVATE KLIB_THREAD_LOCAL_STRTOK)

erebus_code_quality(klibc)
