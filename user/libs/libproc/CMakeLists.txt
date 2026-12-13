file(GLOB_RECURSE proc_sources CONFIGURE_DEPENDS "src/*.cpp")
file(GLOB_RECURSE proc_headers CONFIGURE_DEPENDS "include/*.hpp")

add_library(libproc STATIC)
target_sources(
  libproc
  PRIVATE ${proc_sources}
  PUBLIC FILE_SET HEADERS BASE_DIRS include FILES ${proc_headers}
)
set_target_properties(libproc PROPERTIES OUTPUT_NAME proc)
add_library(erebus::proc ALIAS libproc)

target_link_libraries(libproc PUBLIC erebus::rt)

erebus_code_quality(libproc)
