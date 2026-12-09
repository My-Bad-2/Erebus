file(GLOB_RECURSE pci_sources CONFIGURE_DEPENDS "src/*.cpp" "src/*.hpp" "include/*.hpp")
add_initrd_elf(pci ${pci_sources})

if (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_include_directories(pci PRIVATE include)
endif ()
