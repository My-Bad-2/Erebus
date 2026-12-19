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
set(generated_dir "${CMAKE_CURRENT_BINARY_DIR}/include/generated")
configure_file(
  "${PROJECT_SOURCE_DIR}/cmake/templates/build_info.hpp.in"
  "${generated_dir}/build_info.hpp"
  @ONLY
)

file(GLOB_RECURSE rt_sources CONFIGURE_DEPENDS "src/*.cpp" "src/*.c" "src/*.S")
file(GLOB_RECURSE rt_headers CONFIGURE_DEPENDS "include/*.h" "include/*.hpp")
file(GLOB_RECURSE rt_private_headers CONFIGURE_DEPENDS "src/*.h" "src/*.hpp")

add_library(librt STATIC)
target_sources(
  librt
  PRIVATE ${rt_sources} ${rt_private_headers}
  PUBLIC FILE_SET HEADERS BASE_DIRS include FILES ${rt_headers}
  PUBLIC
    FILE_SET generated
      TYPE HEADERS
      BASE_DIRS "${generated_dir}"
      FILES "${generated_dir}/build_info.hpp"
)
set_target_properties(librt PROPERTIES OUTPUT_NAME rt)
add_library(erebus::rt ALIAS librt)

target_link_libraries(librt PUBLIC erebus::sys erebus::containers)
target_link_options(librt INTERFACE "LINKER:-u,_start")

erebus_code_quality(librt)
