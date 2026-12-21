file(GLOB_RECURSE orbis_modules CONFIGURE_DEPENDS "interface/*.cppm")

add_library(liborbis STATIC)
add_library(erebus::liborbis ALIAS liborbis)
target_sources(liborbis PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES ${orbis_modules})
set_target_properties(liborbis PROPERTIES OUTPUT_NAME orbis)
target_link_libraries(
  liborbis
  PRIVATE erebus::user_abi erebus::warnings
  PUBLIC erebus::ubase erebus::ucontainers erebus::ucrypto
)

erebus_code_quality(liborbis)
