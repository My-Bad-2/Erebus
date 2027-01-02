file(GLOB_RECURSE orbis_modules CONFIGURE_DEPENDS "interface/*.cppm")
file(GLOB_RECURSE orbis_sources CONFIGURE_DEPENDS "src/*.cpp")
file(GLOB_RECURSE orbis_internal_modules CONFIGURE_DEPENDS "src/internal/*.cppm")

add_library(liborbis STATIC)
add_library(erebus::liborbis ALIAS liborbis)
target_sources(
  liborbis
  PRIVATE ${orbis_sources}
  PRIVATE
    FILE_SET internal_modules
      TYPE CXX_MODULES
      BASE_DIRS src
      FILES ${orbis_internal_modules}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES ${orbis_modules}
)
set_target_properties(liborbis PROPERTIES OUTPUT_NAME orbis)
target_link_libraries(
  liborbis
  PRIVATE erebus::user_abi erebus::warnings erebus::uhash erebus::uentropy
  PUBLIC erebus::ubase erebus::ucontainers erebus::ucrypto
)

erebus_code_quality(liborbis)