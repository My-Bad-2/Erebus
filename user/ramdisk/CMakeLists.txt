file(GLOB_RECURSE ramdisk_sources CONFIGURE_DEPENDS "src/*.cpp")
list(REMOVE_ITEM ramdisk_sources "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
file(GLOB_RECURSE ramdisk_headers CONFIGURE_DEPENDS "include/*.hpp")

add_library(ramdisk_objects OBJECT ${ramdisk_sources} ${ramdisk_headers})
target_include_directories(ramdisk_objects PUBLIC include)
target_link_libraries(ramdisk_objects PUBLIC erebus::blk_server)
erebus_code_quality(ramdisk_objects)

add_initrd_elf(ramdisk "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
target_link_libraries(ramdisk PRIVATE ramdisk_objects)
