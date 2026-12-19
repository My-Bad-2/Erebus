file(GLOB_RECURSE erebus_containers_headers CONFIGURE_DEPENDS "include/*.h" "include/*.hpp")

add_library(erebus_containers INTERFACE)
add_library(erebus::containers ALIAS erebus_containers)

target_sources(
  erebus_containers
  INTERFACE FILE_SET HEADERS BASE_DIRS include FILES ${erebus_containers_headers}
)
set_target_properties(erebus_containers PROPERTIES SYSTEM TRUE)
target_link_libraries(erebus_containers INTERFACE erebus::base)

erebus_code_quality(erebus_containers)