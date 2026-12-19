file(GLOB_RECURSE erebus_crypto_sources CONFIGURE_DEPENDS "src/*.c" "src/*.cpp" "src/*.S")
file(GLOB_RECURSE erebus_crypto_headers CONFIGURE_DEPENDS "include/*.h" "include/*.hpp")

add_library(kcrypto STATIC)
add_library(erebus::kcrypto ALIAS kcrypto)

add_library(ucrypto STATIC)
add_library(erebus::ucrypto ALIAS ucrypto)

target_sources(
  kcrypto
  PRIVATE ${erebus_crypto_sources}
  PUBLIC FILE_SET HEADERS BASE_DIRS include FILES ${erebus_crypto_headers}
)
set_target_properties(kcrypto PROPERTIES SYSTEM TRUE)

target_sources(
  ucrypto
  PRIVATE ${erebus_crypto_sources}
  PUBLIC FILE_SET HEADERS BASE_DIRS include FILES ${erebus_crypto_headers}
)
set_target_properties(ucrypto PROPERTIES SYSTEM TRUE)

target_link_libraries(
  kcrypto
  PRIVATE erebus::kernel_abi erebus::simd erebus::warnings
  PUBLIC erebus::klibc
)

target_link_libraries(
  ucrypto
  PRIVATE erebus::user_abi erebus::simd erebus::warnings
  PUBLIC erebus::ulibc
)

erebus_code_quality(kcrypto)