file(GLOB_RECURSE orbis_srv_sources CONFIGURE_DEPENDS "src/*.cpp")
file(GLOB_RECURSE orbis_srv_modules CONFIGURE_DEPENDS "interface/*.cppm")
list(REMOVE_ITEM orbis_srv_sources "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")

add_library(orbis_srv_objects OBJECT)
target_sources(
  orbis_srv_objects
  PRIVATE ${orbis_srv_sources}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES ${orbis_srv_modules}
)
target_link_libraries(orbis_srv_objects PUBLIC erebus::rt erebus::vfs_server erebus::liborbis)
erebus_code_quality(orbis_srv_objects)

add_initrd_elf(orbis "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
target_link_libraries(orbis PRIVATE orbis_srv_objects)
