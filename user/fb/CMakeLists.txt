file(GLOB_RECURSE fb_sources CONFIGURE_DEPENDS "src/*.cpp")
list(REMOVE_ITEM fb_sources "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
file(GLOB_RECURSE fb_headers CONFIGURE_DEPENDS "include/*.hpp")

add_library(fb_objects OBJECT ${fb_sources} ${fb_headers})
target_include_directories(fb_objects PUBLIC include)
target_link_libraries(fb_objects PUBLIC erebus::rt erebus::simd)
erebus_code_quality(fb_objects)

add_initrd_elf(fb "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
target_link_libraries(fb PRIVATE fb_objects)
