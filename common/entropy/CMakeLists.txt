file(GLOB_RECURSE erebus_entropy_sources CONFIGURE_DEPENDS "src/*.cpp")
set(erebus_entropy_internal_modules src/internal/simd_dispatch.cppm)
set(erebus_entropy_modules
    interface/bitstream.cppm
    interface/histogram.cppm
    interface/fse.cppm
    interface/huffman.cppm
    interface/entropy.cppm
)

add_library(kentropy STATIC)
add_library(erebus::kentropy ALIAS kentropy)
target_sources(
  kentropy
  PRIVATE ${erebus_entropy_sources}
  PRIVATE
    FILE_SET internal_modules
      TYPE CXX_MODULES
      BASE_DIRS src
      FILES ${erebus_entropy_internal_modules}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES ${erebus_entropy_modules}
)
target_link_libraries(
  kentropy
  PRIVATE erebus::kernel_abi erebus::ksimd erebus::warnings
  PUBLIC erebus::klibc
)
set_target_properties(kentropy PROPERTIES SYSTEM TRUE)

add_library(uentropy STATIC)
add_library(erebus::uentropy ALIAS uentropy)
target_sources(
  uentropy
  PRIVATE ${erebus_entropy_sources}
  PRIVATE
    FILE_SET internal_modules
      TYPE CXX_MODULES
      BASE_DIRS src
      FILES ${erebus_entropy_internal_modules}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES ${erebus_entropy_modules}
)
target_link_libraries(
  uentropy
  PRIVATE erebus::user_abi erebus::usimd erebus::warnings
  PUBLIC erebus::ulibc
)
set_target_properties(uentropy PROPERTIES SYSTEM TRUE)

erebus_code_quality(kentropy)
