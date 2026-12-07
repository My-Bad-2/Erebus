# ==============================================================================
# Common userspace runtime & syscall library (user_objects)
# ==============================================================================
find_package(Git QUIET)
set(BUILD_INFO_GIT_COMMIT "unknown")
if (GIT_FOUND AND EXISTS "${PROJECT_SOURCE_DIR}/.git")
    execute_process(
            COMMAND "${GIT_EXECUTABLE}" rev-parse --short HEAD
            WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
            OUTPUT_VARIABLE BUILD_INFO_GIT_COMMIT
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
    )
endif ()

string(TOLOWER "${PROJECT_NAME}" BUILD_INFO_NAMESPACE)
set(generated_dir "${CMAKE_CURRENT_BINARY_DIR}/include/generated")
configure_file("${PROJECT_SOURCE_DIR}/cmake/templates/build_info.hpp.in"
        "${generated_dir}/build_info.hpp" @ONLY)

file(GLOB_RECURSE user_lib_sources CONFIGURE_DEPENDS "src/*.cpp" "src/*.c" "src/*.S")
file(GLOB_RECURSE user_lib_headers CONFIGURE_DEPENDS "include/*.h" "include/*.hpp")
file(GLOB_RECURSE user_lib_private_headers CONFIGURE_DEPENDS "src/*.h" "src/*.hpp")

add_library(user_objects OBJECT)
target_sources(user_objects
        PRIVATE ${user_lib_sources} ${user_lib_private_headers}
        PUBLIC FILE_SET HEADERS BASE_DIRS include FILES ${user_lib_headers}
        PUBLIC FILE_SET generated TYPE HEADERS BASE_DIRS "${generated_dir}"
        FILES "${generated_dir}/build_info.hpp"
)

# The C++ headers come before ulib's so #include_next reaches ulib's C headers.
target_link_libraries(user_objects PUBLIC
        erebus::user_abi
        erebus::warnings
        erebus::cxx_headers
        erebus::ulib
        user_lgrt
)

erebus_code_quality(user_objects)