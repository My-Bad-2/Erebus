file(GLOB_RECURSE acpi_sources CONFIGURE_DEPENDS "src/*.cpp" "src/*.hpp" "include/*.hpp")
add_initrd_elf(acpi ${acpi_sources})
target_include_directories(acpi PRIVATE include)
target_link_libraries(acpi PRIVATE uacpi::user)
