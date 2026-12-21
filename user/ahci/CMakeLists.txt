file(GLOB_RECURSE ahci_sources CONFIGURE_DEPENDS "src/*.cpp")
list(REMOVE_ITEM ahci_sources "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")

add_library(ahci_objects OBJECT)
target_sources(
  ahci_objects
  PRIVATE ${ahci_sources}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES interface/ahci.cppm
)
target_link_libraries(ahci_objects PUBLIC erebus::blk_server erebus::dma)
erebus_code_quality(ahci_objects)

add_initrd_elf(ahci "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
target_link_libraries(ahci PRIVATE ahci_objects)
