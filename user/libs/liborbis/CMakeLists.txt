file(GLOB_RECURSE orbis_headers CONFIGURE_DEPENDS "include/*.hpp")

add_library(orbis INTERFACE)
add_library(erebus::orbis ALIAS orbis)

target_sources(orbis INTERFACE FILE_SET HEADERS BASE_DIRS include FILES ${orbis_headers})
set_target_properties(orbis PROPERTIES CXX_MODULE_STD OFF)
target_link_libraries(orbis INTERFACE erebus::base erebus::containers erebus::ucrypto)

erebus_code_quality(orbis)
