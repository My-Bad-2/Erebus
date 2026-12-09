file(GLOB_RECURSE acpi_sources CONFIGURE_DEPENDS "src/*.cpp" "src/*.hpp" "include/*.hpp")
add_initrd_elf(acpi ${acpi_sources})

if (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_include_directories(acpi PRIVATE include)
endif ()

target_link_libraries(acpi PRIVATE uacpi::user)
