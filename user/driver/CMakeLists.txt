file(GLOB_RECURSE driver_sources CONFIGURE_DEPENDS "src/*.cpp" "src/*.hpp")
add_initrd_elf(driver ${driver_sources})