file(GLOB_RECURSE vfs_sources CONFIGURE_DEPENDS "src/*.cpp")
list(REMOVE_ITEM vfs_sources "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
file(GLOB_RECURSE vfs_headers CONFIGURE_DEPENDS "include/*.hpp")

add_library(vfs_objects OBJECT ${vfs_sources} ${vfs_headers})
target_include_directories(vfs_objects PUBLIC include)
target_link_libraries(vfs_objects PUBLIC erebus::rt erebus::vfs_server)
erebus_code_quality(vfs_objects)

add_initrd_elf(vfs "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
target_link_libraries(vfs PRIVATE vfs_objects)
