file(GLOB_RECURSE vfs_sources CONFIGURE_DEPENDS "src/*.cpp")
list(REMOVE_ITEM vfs_sources "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")

add_library(vfs_objects OBJECT)
target_sources(
  vfs_objects
  PRIVATE ${vfs_sources}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES interface/vfs.cppm
)
target_link_libraries(vfs_objects PUBLIC erebus::rt erebus::vfs_server)
erebus_code_quality(vfs_objects)

add_initrd_elf(vfs "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
target_link_libraries(vfs PRIVATE vfs_objects)
