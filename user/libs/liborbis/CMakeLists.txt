add_library(orbis INTERFACE)
add_library(erebus::orbis ALIAS orbis)

target_include_directories(orbis INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(orbis INTERFACE cxx_std_26)
