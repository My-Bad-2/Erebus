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

# The C++ headers come before ulib's so #include_next reaches ulib's C headers.
target_link_libraries(
  libsys
  PUBLIC erebus::user_abi erebus::warnings erebus::cxx_headers erebus::ulib user_lgrt
)

erebus_code_quality(libsys)
