find_package(Git QUIET)
set(BUILD_INFO_GIT_COMMIT "unknown")
if(GIT_FOUND AND EXISTS "${PROJECT_SOURCE_DIR}/.git")
  execute_process(
    COMMAND "${GIT_EXECUTABLE}" rev-parse --short HEAD
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    OUTPUT_VARIABLE BUILD_INFO_GIT_COMMIT
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
  )
endif()

string(TOLOWER "${PROJECT_NAME}" BUILD_INFO_NAMESPACE)
set(BUILD_INFO_MODULE "erebus.rt.build_info")
set(generated_dir "${CMAKE_CURRENT_BINARY_DIR}/modules/generated")
configure_file(
  "${PROJECT_SOURCE_DIR}/cmake/templates/build_info.cppm.in"
  "${generated_dir}/build_info.cppm"
  @ONLY
)

file(GLOB_RECURSE rt_sources CONFIGURE_DEPENDS "src/*.cpp")
file(GLOB_RECURSE rt_modules CONFIGURE_DEPENDS "interface/*.cppm")

add_library(librt STATIC)
target_sources(
  librt
  PRIVATE ${rt_sources}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES ${rt_modules}
  PUBLIC
    FILE_SET generated_modules
      TYPE CXX_MODULES
      BASE_DIRS "${generated_dir}"
      FILES "${generated_dir}/build_info.cppm"
)
set_target_properties(librt PROPERTIES OUTPUT_NAME rt)
add_library(erebus::rt ALIAS librt)

target_link_libraries(librt PUBLIC erebus::sys erebus::ucontainers)
target_link_options(librt INTERFACE "LINKER:-u,_start")

erebus_code_quality(librt)
