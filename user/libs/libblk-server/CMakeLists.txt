file(GLOB_RECURSE blk_server_sources CONFIGURE_DEPENDS "src/*.cpp")
file(GLOB_RECURSE blk_server_modules CONFIGURE_DEPENDS "interface/*.cppm")

add_library(libblk_server STATIC)
target_sources(
  libblk_server
  PRIVATE ${blk_server_sources}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES ${blk_server_modules}
)
set_target_properties(libblk_server PROPERTIES OUTPUT_NAME blk_server)
add_library(erebus::blk_server ALIAS libblk_server)

target_link_libraries(libblk_server PUBLIC erebus::rt)

erebus_code_quality(libblk_server)
