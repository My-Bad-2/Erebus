file(GLOB_RECURSE erebus_simd_headers CONFIGURE_DEPENDS "include/*.h" "include/*.hpp")

add_library(erebus_simd INTERFACE)
add_library(erebus::simd ALIAS erebus_simd)

target_sources(
  erebus_simd
  INTERFACE FILE_SET HEADERS BASE_DIRS include FILES ${erebus_simd_headers}
)
set_target_properties(erebus_simd PROPERTIES SYSTEM TRUE)
target_link_libraries(erebus_simd INTERFACE erebus::base)

erebus_code_quality(erebus_simd)