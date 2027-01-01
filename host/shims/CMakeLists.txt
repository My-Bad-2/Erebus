include("${CMAKE_CURRENT_SOURCE_DIR}/HostLibs.cmake")

erebus_add_host_libs(
  EREBUS_ROOT "${EREBUS_ROOT}"
  SHIMS_DIR "${CMAKE_CURRENT_SOURCE_DIR}"
  EXTRA_LIBS host_compile_flags
)

if(HOST_BUILD_TOOLS)
  add_library(host_file_disk STATIC)
  target_sources(
    host_file_disk
    PUBLIC
      FILE_SET CXX_MODULES
        BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}"
        FILES "${CMAKE_CURRENT_SOURCE_DIR}/host_file_disk.cppm"
  )
  target_link_libraries(
    host_file_disk
    PRIVATE host_compile_flags host_strict_warnings
    PUBLIC host_liborbis
  )
  erebus_code_quality(host_file_disk)
endif()
