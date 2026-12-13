file(GLOB_RECURSE blk_mgr_sources CONFIGURE_DEPENDS "src/*.cpp")
list(REMOVE_ITEM blk_mgr_sources "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
file(GLOB_RECURSE blk_mgr_headers CONFIGURE_DEPENDS "include/*.hpp")

add_library(blk_mgr_objects OBJECT ${blk_mgr_sources} ${blk_mgr_headers})
target_include_directories(blk_mgr_objects PUBLIC include)
target_link_libraries(blk_mgr_objects PUBLIC erebus::rt)
erebus_code_quality(blk_mgr_objects)

add_initrd_elf(blk_mgr "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
target_link_libraries(blk_mgr PRIVATE blk_mgr_objects)
