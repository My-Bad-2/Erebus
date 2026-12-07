file(GLOB_RECURSE root_sources CONFIGURE_DEPENDS "src/*.cpp" "src/*.c" "src/*.S" "src/*.hpp" "include/*.hpp")

add_user_image(user ${root_sources})
if (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_include_directories(user PRIVATE include)
endif ()
erebus_code_quality(user)