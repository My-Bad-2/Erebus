set(erebus_base_modules
    interface/bitfield.cppm
    interface/bitmask.cppm
    interface/bmi_word.cppm
    interface/endian.cppm
    interface/maths.cppm
    interface/string.cppm
    interface/chrono.cppm
    interface/base.cppm
)
set(erebus_base_macros
    include/macros/compiler.h
    include/macros/bitfield.hpp
)

add_library(erebus_kbase STATIC)
add_library(erebus::kbase ALIAS erebus_kbase)
target_sources(
  erebus_kbase
  PUBLIC FILE_SET HEADERS BASE_DIRS include FILES ${erebus_base_macros}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES ${erebus_base_modules}
)
target_link_libraries(
  erebus_kbase
  PRIVATE erebus::kernel_abi erebus::warnings
  PUBLIC erebus::cxx_headers
)
set_target_properties(erebus_kbase PROPERTIES SYSTEM TRUE)

add_library(erebus_ubase STATIC)
add_library(erebus::ubase ALIAS erebus_ubase)
target_sources(
  erebus_ubase
  PUBLIC FILE_SET HEADERS BASE_DIRS include FILES ${erebus_base_macros}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES ${erebus_base_modules}
)
target_compile_definitions(erebus_ubase PUBLIC KLIB_USER)
target_link_libraries(
  erebus_ubase
  PRIVATE erebus::user_abi erebus::warnings
  PUBLIC erebus::cxx_headers
)
set_target_properties(erebus_ubase PROPERTIES SYSTEM TRUE)

erebus_code_quality(erebus_kbase)
