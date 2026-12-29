include("${CMAKE_CURRENT_SOURCE_DIR}/HostLibs.cmake")

erebus_add_host_libs(
  EREBUS_ROOT "${EREBUS_ROOT}"
  SHIMS_DIR "${CMAKE_CURRENT_SOURCE_DIR}"
  EXTRA_LIBS host_compile_flags
)
