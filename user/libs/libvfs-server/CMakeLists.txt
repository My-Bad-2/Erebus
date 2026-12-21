file(GLOB_RECURSE vfs_server_sources CONFIGURE_DEPENDS "src/*.cpp")
file(GLOB_RECURSE vfs_server_modules CONFIGURE_DEPENDS "interface/*.cppm")

add_library(libvfs_server STATIC)
target_sources(
  libvfs_server
  PRIVATE ${vfs_server_sources}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES ${vfs_server_modules}
)
set_target_properties(libvfs_server PROPERTIES OUTPUT_NAME vfs_server)
add_library(erebus::vfs_server ALIAS libvfs_server)

target_link_libraries(libvfs_server PUBLIC erebus::rt)

erebus_code_quality(libvfs_server)
