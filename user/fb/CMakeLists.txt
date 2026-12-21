file(GLOB_RECURSE fb_sources CONFIGURE_DEPENDS "src/*.cpp")
list(REMOVE_ITEM fb_sources "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")

add_library(fb_objects OBJECT)
target_sources(
  fb_objects
  PRIVATE ${fb_sources}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES interface/fb.cppm
)
target_link_libraries(fb_objects PUBLIC erebus::rt erebus::usimd)
erebus_code_quality(fb_objects)

add_initrd_elf(fb "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
target_link_libraries(fb PRIVATE fb_objects)
