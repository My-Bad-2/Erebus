file(GLOB_RECURSE acpi_sources CONFIGURE_DEPENDS "src/*.cpp")
list(REMOVE_ITEM acpi_sources "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")

add_library(acpi_objects OBJECT)
target_sources(
  acpi_objects
  PRIVATE ${acpi_sources}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES interface/acpi.cppm
)
target_link_libraries(acpi_objects PUBLIC erebus::rt uacpi::user)
erebus_code_quality(acpi_objects)

add_initrd_elf(acpi "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
target_link_libraries(acpi PRIVATE acpi_objects)
