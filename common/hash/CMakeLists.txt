file(GLOB_RECURSE erebus_hash_sources CONFIGURE_DEPENDS "src/*.cpp")
set(erebus_hash_internal_modules src/internal/xxh3_simd.cppm)
set(erebus_hash_modules
    interface/xxh_common.cppm
    interface/xxh32.cppm
    interface/xxh64.cppm
    interface/xxh3.cppm
    interface/xxh.cppm
    interface/hash.cppm
)

add_library(khash STATIC)
add_library(erebus::khash ALIAS khash)
target_sources(
  khash
  PRIVATE ${erebus_hash_sources}
  PRIVATE
    FILE_SET internal_modules
      TYPE CXX_MODULES
      BASE_DIRS src
      FILES ${erebus_hash_internal_modules}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES ${erebus_hash_modules}
)
target_link_libraries(
  khash
  PRIVATE erebus::kernel_abi erebus::ksimd erebus::warnings
  PUBLIC erebus::klibc
)
set_target_properties(khash PROPERTIES SYSTEM TRUE)

add_library(uhash STATIC)
add_library(erebus::uhash ALIAS uhash)
target_sources(
  uhash
  PRIVATE ${erebus_hash_sources}
  PRIVATE
    FILE_SET internal_modules
      TYPE CXX_MODULES
      BASE_DIRS src
      FILES ${erebus_hash_internal_modules}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES ${erebus_hash_modules}
)
target_link_libraries(
  uhash
  PRIVATE erebus::user_abi erebus::usimd erebus::warnings
  PUBLIC erebus::ulibc
)
set_target_properties(uhash PROPERTIES SYSTEM TRUE)

erebus_code_quality(khash)
