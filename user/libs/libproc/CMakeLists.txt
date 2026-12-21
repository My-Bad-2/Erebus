file(GLOB_RECURSE proc_sources CONFIGURE_DEPENDS "src/*.cpp")
file(GLOB_RECURSE proc_modules CONFIGURE_DEPENDS "interface/*.cppm")

add_library(libproc STATIC)
target_sources(
  libproc
  PRIVATE ${proc_sources}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES ${proc_modules}
)
set_target_properties(libproc PROPERTIES OUTPUT_NAME proc)
add_library(erebus::proc ALIAS libproc)

target_link_libraries(libproc PUBLIC erebus::rt)

erebus_code_quality(libproc)
