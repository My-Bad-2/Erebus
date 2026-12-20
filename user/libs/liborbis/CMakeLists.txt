file(GLOB_RECURSE orbis_headers CONFIGURE_DEPENDS "include/*.hpp")

add_library(liborbis INTERFACE)
add_library(erebus::liborbis ALIAS liborbis)

target_sources(liborbis INTERFACE FILE_SET HEADERS BASE_DIRS include FILES ${orbis_headers})
set_target_properties(liborbis PROPERTIES CXX_MODULE_STD OFF)
target_link_libraries(liborbis INTERFACE erebus::base erebus::containers erebus::ucrypto)

erebus_code_quality(liborbis)
