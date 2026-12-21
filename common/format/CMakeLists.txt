set(erebus_format_modules
    interface/string_buffer.cppm
    interface/format_string.cppm
    interface/formatters.cppm
    interface/kformat.cppm
    interface/fixed_point.cppm
    interface/log.cppm
    interface/format.cppm
)

add_library(erebus_kformat STATIC)
add_library(erebus::kformat ALIAS erebus_kformat)
target_sources(
  erebus_kformat
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES ${erebus_format_modules}
)
target_link_libraries(
  erebus_kformat
  PRIVATE erebus::kernel_abi erebus::warnings
  PUBLIC erebus::klibc
)
set_target_properties(erebus_kformat PROPERTIES SYSTEM TRUE)

add_library(erebus_uformat STATIC)
add_library(erebus::uformat ALIAS erebus_uformat)
target_sources(
  erebus_uformat
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES ${erebus_format_modules}
)
target_link_libraries(
  erebus_uformat
  PRIVATE erebus::user_abi erebus::warnings
  PUBLIC erebus::ulibc
)
set_target_properties(erebus_uformat PROPERTIES SYSTEM TRUE)

erebus_code_quality(erebus_kformat)
