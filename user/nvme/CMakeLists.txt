file(GLOB_RECURSE nvme_sources CONFIGURE_DEPENDS "src/*.cpp")
list(REMOVE_ITEM nvme_sources "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")

add_library(nvme_objects OBJECT)
target_sources(
  nvme_objects
  PRIVATE ${nvme_sources}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES interface/nvme.cppm
)
target_link_libraries(nvme_objects PUBLIC erebus::blk_server erebus::dma)
erebus_code_quality(nvme_objects)

add_initrd_elf(nvme "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
target_link_libraries(nvme PRIVATE nvme_objects)
