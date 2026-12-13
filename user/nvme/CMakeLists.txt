file(GLOB_RECURSE nvme_sources CONFIGURE_DEPENDS "src/*.cpp")
list(REMOVE_ITEM nvme_sources "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
file(GLOB_RECURSE nvme_headers CONFIGURE_DEPENDS "include/*.hpp")

add_library(nvme_objects OBJECT ${nvme_sources} ${nvme_headers})
target_include_directories(nvme_objects PUBLIC include)
target_link_libraries(nvme_objects PUBLIC erebus::blk_server erebus::dma)
erebus_code_quality(nvme_objects)

add_initrd_elf(nvme "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
target_link_libraries(nvme PRIVATE nvme_objects)
