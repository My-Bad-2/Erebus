file(GLOB_RECURSE pci_sources CONFIGURE_DEPENDS "src/*.cpp")
list(REMOVE_ITEM pci_sources "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")

add_library(pci_objects OBJECT)
target_sources(
  pci_objects
  PRIVATE ${pci_sources}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES interface/pci.cppm
)
target_link_libraries(pci_objects PUBLIC erebus::rt)
erebus_code_quality(pci_objects)

add_initrd_elf(pci "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
target_link_libraries(pci PRIVATE pci_objects)
