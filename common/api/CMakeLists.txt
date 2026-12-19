file(GLOB_RECURSE erebus_api_headers CONFIGURE_DEPENDS "include/*.h" "include/*.hpp")

add_library(erebus_api INTERFACE)
add_library(erebus::api ALIAS erebus_api)

target_sources(
  erebus_api
  INTERFACE FILE_SET HEADERS BASE_DIRS include FILES ${erebus_api_headers}
)
set_target_properties(erebus_api PROPERTIES SYSTEM TRUE)
target_link_libraries(erebus_api INTERFACE erebus::base)

erebus_code_quality(erebus_api)