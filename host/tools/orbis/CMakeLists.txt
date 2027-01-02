add_library(host_orbis_cli_core STATIC)
target_sources(
  host_orbis_cli_core
  PUBLIC
    FILE_SET CXX_MODULES
      BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}"
      FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/session.cppm"
        "${CMAKE_CURRENT_SOURCE_DIR}/commands.cppm"
)
target_link_libraries(
  host_orbis_cli_core
  PRIVATE host_compile_flags host_strict_warnings
  PUBLIC host_cli host_file_disk host_liborbis host_crypto
)
erebus_code_quality(host_orbis_cli_core)

add_executable(
  orbis
  "${CMAKE_CURRENT_SOURCE_DIR}/main.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/cmd_volume.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/cmd_tree.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/cmd_snap.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/cmd_pool.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/cmd_meta.cpp"
)
target_link_libraries(
  orbis
  PRIVATE host_compile_flags host_strict_warnings host_orbis_cli_core
)
erebus_code_quality(orbis)

add_custom_command(
  TARGET orbis POST_BUILD
  COMMAND "${CMAKE_COMMAND}" -E create_symlink "$<TARGET_FILE_NAME:orbis>" "$<TARGET_FILE_DIR:orbis>/mkfs.orbis"
  COMMAND "${CMAKE_COMMAND}" -E create_symlink "$<TARGET_FILE_NAME:orbis>" "$<TARGET_FILE_DIR:orbis>/fsck.orbis"
  COMMENT "Creating mkfs.orbis and fsck.orbis aliases"
  VERBATIM
)

if(BUILD_TESTING)
  add_executable(host_crypto_tests "${CMAKE_CURRENT_SOURCE_DIR}/test_crypto.cpp")
  target_link_libraries(
    host_crypto_tests
    PRIVATE host_compile_flags host_strict_warnings host_crypto host_simd
  )
  erebus_code_quality(host_crypto_tests)
  add_test(NAME host_crypto_tests COMMAND host_crypto_tests)

  add_executable(host_hash_tests "${CMAKE_CURRENT_SOURCE_DIR}/test_hash.cpp")
  target_link_libraries(
    host_hash_tests
    PRIVATE host_compile_flags host_strict_warnings host_hash host_simd
  )
  erebus_code_quality(host_hash_tests)
  add_test(NAME host_hash_tests COMMAND host_hash_tests)

  add_executable(host_entropy_tests "${CMAKE_CURRENT_SOURCE_DIR}/test_entropy.cpp")
  target_link_libraries(
    host_entropy_tests
    PRIVATE host_compile_flags host_strict_warnings host_entropy host_simd
  )
  erebus_code_quality(host_entropy_tests)
  add_test(NAME host_entropy_tests COMMAND host_entropy_tests)

  add_executable(host_zstd_tests "${CMAKE_CURRENT_SOURCE_DIR}/test_zstd.cpp")
  target_link_libraries(
    host_zstd_tests
    PRIVATE host_compile_flags host_strict_warnings host_shims host_liborbis
  )
  erebus_code_quality(host_zstd_tests)
  add_test(NAME host_zstd_tests COMMAND host_zstd_tests)

  add_test(
    NAME orbis_cli_tests
    COMMAND
      "${CMAKE_CURRENT_SOURCE_DIR}/test_cli.sh"
      "$<TARGET_FILE:orbis>"
      "${CMAKE_CURRENT_SOURCE_DIR}/golden"
      "${EREBUS_ROOT}/cmake/scripts/make_orbis_image.py"
  )
endif()