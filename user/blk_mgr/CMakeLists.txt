file(GLOB_RECURSE blk_mgr_sources CONFIGURE_DEPENDS "src/*.cpp")
list(REMOVE_ITEM blk_mgr_sources "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")

add_library(blk_mgr_objects OBJECT)
target_sources(
  blk_mgr_objects
  PRIVATE ${blk_mgr_sources}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES interface/blk_mgr.cppm
)
target_link_libraries(blk_mgr_objects PUBLIC erebus::rt)
erebus_code_quality(blk_mgr_objects)

add_initrd_elf(blk_mgr "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
target_link_libraries(blk_mgr PRIVATE blk_mgr_objects)
