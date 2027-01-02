# ==============================================================================
# The test images
#
# kernel_test is the kernel with its tests built in: the same objects as the
# kernel, its own build of main.cpp, and the tests under kernel/ and klib/.
# user_test is the root task with its tests built in: the same objects as the
# user image, its own build of user/root/src/main.cpp, and the tests under
# user/ and klib/. Both run on framework/ (erebus.ktest), each with its own
# half of the runner (erebus.ktest.kernel / erebus.ktest.user).
#
# The test ISO boots kernel_test with user_test as its root task. The kernel
# runs its own tests, then the user image's, and reports on the serial console.
#
#     cmake --build <build> --target check         # boot it once in QEMU
#     ctest --test-dir <build>                     # the same, through CTest
#     cmake --build <build> --target qemu_stress   # boot it on many machines
# ==============================================================================

# Options of the host-side unit tests these replace.
unset(EREBUS_BUILD_HOST_TESTS CACHE)
unset(EREBUS_TEST_SANITIZERS CACHE)

set(
  EREBUS_KTEST_EXIT_PORT
  "0xf4"
  CACHE STRING
  "I/O port of QEMU's isa-debug-exit device, where the test kernel reports its result; empty for none"
)

file(GLOB_RECURSE kernel_tests CONFIGURE_DEPENDS "kernel/*.cpp")
file(GLOB_RECURSE user_tests CONFIGURE_DEPENDS "user/*.cpp")
# klib is in both images, built for each one's ABI, so its tests run in both.
file(GLOB_RECURSE klib_tests CONFIGURE_DEPENDS "klib/*.cpp")

# ------------------------------------------------------------------------------
# kernel_test
# ------------------------------------------------------------------------------
add_kernel_image(
  kernel_test
  "${PROJECT_SOURCE_DIR}/kernel/src/main.cpp"
  framework/ktest.cpp
  framework/kernel_platform.cpp
  framework/kernel.cpp
  ${kernel_tests}
  ${klib_tests}
)
target_sources(
  kernel_test
  PRIVATE
    FILE_SET CXX_MODULES
      BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/framework/interface"
      FILES
        framework/interface/ktest.cppm
        framework/interface/kernel_runner.cppm
)
target_include_directories(kernel_test PRIVATE framework)
target_link_libraries(kernel_test PRIVATE sys_abi_kernel erebus::kcli)
target_compile_definitions(
  kernel_test
  PRIVATE
    EREBUS_KERNEL_TESTS
    "$<$<BOOL:${EREBUS_KTEST_EXIT_PORT}>:EREBUS_KTEST_EXIT_PORT=${EREBUS_KTEST_EXIT_PORT}>"
)
if(EREBUS_ARCH_LEVEL MATCHES "^(x86-64-v4|znver4|znver5)$")
  target_compile_definitions(
    kernel_test
    PRIVATE EREBUS_USER_REQUIRES_AVX EREBUS_USER_REQUIRES_AVX512
  )
elseif(NOT EREBUS_ARCH_LEVEL MATCHES "^x86-64(-v2)?$")
  target_compile_definitions(kernel_test PRIVATE EREBUS_USER_REQUIRES_AVX)
endif()

erebus_code_quality(kernel_test)

# ------------------------------------------------------------------------------
# user_test
# ------------------------------------------------------------------------------
add_user_image(
  user_test
  "${PROJECT_SOURCE_DIR}/user/root/src/main.cpp"
  framework/ktest.cpp
  framework/user_platform.cpp
  framework/user.cpp
  ${user_tests}
  ${klib_tests}
)
target_sources(
  user_test
  PRIVATE
    FILE_SET CXX_MODULES
      BASE_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/framework/interface"
        "${CMAKE_CURRENT_SOURCE_DIR}/user/interface"
      FILES
        framework/interface/ktest.cppm
        framework/interface/user_runner.cppm
        user/interface/support.cppm
)
target_include_directories(user_test PRIVATE framework user)
target_link_libraries(
  user_test
  PRIVATE
    root_objects
    fb_objects
    blk_mgr_objects
    ramdisk_objects
    ahci_objects
    nvme_objects
    vfs_objects
    orbis_srv_objects
    erebus::blk_server
    erebus::vfs_server
    erebus::dma
    erebus::liborbis
    erebus::ucrypto
    erebus::uhash
    erebus::uentropy
    erebus::ucli
)
target_compile_definitions(user_test PRIVATE EREBUS_USER_TESTS)

erebus_code_quality(user_test)
