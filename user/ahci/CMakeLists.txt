file(GLOB_RECURSE ahci_sources CONFIGURE_DEPENDS "src/*.cpp")
list(REMOVE_ITEM ahci_sources "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
file(GLOB_RECURSE ahci_headers CONFIGURE_DEPENDS "include/*.hpp")

add_library(ahci_objects OBJECT ${ahci_sources} ${ahci_headers})
target_include_directories(ahci_objects PUBLIC include)
target_link_libraries(ahci_objects PUBLIC erebus::blk_server erebus::dma)
erebus_code_quality(ahci_objects)

add_initrd_elf(ahci "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
target_link_libraries(ahci PRIVATE ahci_objects)
