file(GLOB_RECURSE root_sources CONFIGURE_DEPENDS "src/*.cpp")
list(REMOVE_ITEM root_sources "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
file(GLOB_RECURSE root_headers CONFIGURE_DEPENDS "include/*.hpp")

add_library(root_objects OBJECT ${root_sources} ${root_headers})
target_include_directories(root_objects PUBLIC include)
target_link_libraries(root_objects PUBLIC erebus::rt erebus::proc)
erebus_code_quality(root_objects)

add_user_image(user "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
target_link_libraries(user PRIVATE root_objects)
erebus_code_quality(user)
