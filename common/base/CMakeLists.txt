file(GLOB_RECURSE erebus_base_headers CONFIGURE_DEPENDS "include/*.h" "include/*.hpp")

add_library(erebus_base INTERFACE)
add_library(erebus::base ALIAS erebus_base)

target_sources(
  erebus_base
  INTERFACE FILE_SET HEADERS BASE_DIRS include FILES ${erebus_base_headers}
)
set_target_properties(erebus_base PROPERTIES SYSTEM TRUE)

erebus_code_quality(erebus_base)