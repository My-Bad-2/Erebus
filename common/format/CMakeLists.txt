file(GLOB_RECURSE erebus_format_headers CONFIGURE_DEPENDS "include/*.h" "include/*.hpp")

add_library(erebus_format INTERFACE)
add_library(erebus::format ALIAS erebus_format)

target_sources(
  erebus_format
  INTERFACE FILE_SET HEADERS BASE_DIRS include FILES ${erebus_format_headers}
)
set_target_properties(erebus_format PROPERTIES SYSTEM TRUE)
target_link_libraries(erebus_format INTERFACE erebus::base)
target_precompile_headers(
  erebus_format
  INTERFACE $<$<COMPILE_LANGUAGE:CXX>:${CMAKE_CURRENT_SOURCE_DIR}/include/format/kformat.hpp>
)

erebus_code_quality(erebus_format)