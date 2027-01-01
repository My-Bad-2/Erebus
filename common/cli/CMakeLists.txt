add_library(erebus_kcli STATIC)
add_library(erebus::kcli ALIAS erebus_kcli)
target_sources(
  erebus_kcli
  PUBLIC
    FILE_SET CXX_MODULES
      BASE_DIRS interface
      FILES interface/cli.cppm
)
target_link_libraries(
  erebus_kcli
  PRIVATE erebus::kernel_abi erebus::warnings
  PUBLIC erebus::cxx_headers
)
set_target_properties(erebus_kcli PROPERTIES SYSTEM TRUE)

add_library(erebus_ucli STATIC)
add_library(erebus::ucli ALIAS erebus_ucli)
target_sources(
  erebus_ucli
  PUBLIC
    FILE_SET CXX_MODULES
      BASE_DIRS interface
      FILES interface/cli.cppm
)
target_compile_definitions(erebus_ucli PUBLIC KLIB_USER)
target_link_libraries(
  erebus_ucli
  PRIVATE erebus::user_abi erebus::warnings
  PUBLIC erebus::cxx_headers
)
set_target_properties(erebus_ucli PROPERTIES SYSTEM TRUE)

erebus_code_quality(erebus_kcli)
