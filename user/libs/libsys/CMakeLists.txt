file(GLOB_RECURSE sys_sources CONFIGURE_DEPENDS "src/*.cpp" "src/*.c" "src/*.S")
file(GLOB_RECURSE sys_headers CONFIGURE_DEPENDS "include/*.h" "include/*.hpp")

add_library(libsys STATIC)
target_sources(
  libsys
  PRIVATE ${sys_sources}
  PUBLIC FILE_SET HEADERS BASE_DIRS include FILES ${sys_headers}
)
set_target_properties(libsys PROPERTIES OUTPUT_NAME sys)
add_library(erebus::sys ALIAS libsys)

# erebus::ulibc transitively links erebus::base and erebus::cxx_headers after its
# own include/ directory so #include_next <cstdlib> reaches freestanding-cxx-hdrs-gnu.
target_link_libraries(
  libsys
  PUBLIC erebus::user_abi erebus::warnings erebus::ulibc erebus::api erebus::format user_lgrt
)

erebus_code_quality(libsys)
