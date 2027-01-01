file(GLOB_RECURSE erebus_crypto_sources CONFIGURE_DEPENDS "src/*.cpp")
set(erebus_crypto_internal_modules
    src/internal/wipe.cppm
    src/internal/aes_gcm_siv.cppm
    src/internal/blake2b.cppm
    src/internal/blake3.cppm
    src/internal/chacha20.cppm
    src/internal/poly1305.cppm
)
set(erebus_crypto_modules
    interface/bytes.cppm
    interface/blake2b.cppm
    interface/blake3.cppm
    interface/chacha20.cppm
    interface/siphash.cppm
    interface/crypto.cppm
    interface/aead.cppm
    interface/aes_gcm_siv.cppm
)

add_library(kcrypto STATIC)
add_library(erebus::kcrypto ALIAS kcrypto)
target_sources(
  kcrypto
  PRIVATE ${erebus_crypto_sources}
  PRIVATE
    FILE_SET internal_modules
      TYPE CXX_MODULES
      BASE_DIRS src
      FILES ${erebus_crypto_internal_modules}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES ${erebus_crypto_modules}
)
target_link_libraries(
  kcrypto
  PRIVATE erebus::kernel_abi erebus::ksimd erebus::warnings
  PUBLIC erebus::klibc
)
set_target_properties(kcrypto PROPERTIES SYSTEM TRUE)

add_library(ucrypto STATIC)
add_library(erebus::ucrypto ALIAS ucrypto)
target_sources(
  ucrypto
  PRIVATE ${erebus_crypto_sources}
  PRIVATE
    FILE_SET internal_modules
      TYPE CXX_MODULES
      BASE_DIRS src
      FILES ${erebus_crypto_internal_modules}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES ${erebus_crypto_modules}
)
target_link_libraries(
  ucrypto
  PRIVATE erebus::user_abi erebus::usimd erebus::warnings
  PUBLIC erebus::ulibc
)
set_target_properties(ucrypto PROPERTIES SYSTEM TRUE)

erebus_code_quality(kcrypto)
