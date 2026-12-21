file(GLOB_RECURSE ramdisk_sources CONFIGURE_DEPENDS "src/*.cpp")
list(REMOVE_ITEM ramdisk_sources "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")

add_library(ramdisk_objects OBJECT)
target_sources(
  ramdisk_objects
  PRIVATE ${ramdisk_sources}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES interface/ramdisk.cppm
)
target_link_libraries(ramdisk_objects PUBLIC erebus::blk_server)
erebus_code_quality(ramdisk_objects)

add_initrd_elf(ramdisk "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
target_link_libraries(ramdisk PRIVATE ramdisk_objects)
