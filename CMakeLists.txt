cmake_minimum_required(VERSION 3.28...4.4)

project(Erebus VERSION 0.2.0 DESCRIPTION "An x86-64 kernel" LANGUAGES C CXX ASM)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
  set_property(
    CACHE CMAKE_BUILD_TYPE
    PROPERTY STRINGS Debug Release MinSizeRel RelWithDebInfo
  )
endif()

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")

include(CompilerFlags)
include(CodeQuality)
include(IsoBuilder)
include(DocsBuilder)
include(QemuEmulator)

option(EREBUS_BUILD_TESTS "Build the test images, and the targets that boot them" ON)

enable_testing()

add_subdirectory(third_party)
add_subdirectory(common)
add_subdirectory(kernel)
add_subdirectory(user)
if(EREBUS_BUILD_TESTS)
  add_subdirectory(tests)
endif()

# ------------------------------------------------------------------------------
# The bootable image, and ways to run it
# ------------------------------------------------------------------------------
# With the README, the license, and the licenses of the third-party code in it: Limine's binaries
# (and what they bundle), and what the kernel is built and linked with.
set(_third_party "${PROJECT_SOURCE_DIR}/third_party")
add_uefi_iso(
  os_iso
  OUTPUT erebus.iso
  EFI_IMAGE boot/limine/limine-uefi-cd.bin
  FILES
    "${LIMINE_DIR}/limine-uefi-cd.bin"
    boot/limine/limine-uefi-cd.bin
    "${LIMINE_DIR}/BOOTX64.EFI"
    EFI/BOOT/BOOTX64.EFI
    "${PROJECT_SOURCE_DIR}/misc/limine.conf"
    boot/limine/limine.conf
    "$<TARGET_FILE:kernel>"
    boot/kernel.elf
    "$<TARGET_FILE:user>"
    boot/user.elf
    "${PROJECT_SOURCE_DIR}/README.md"
    README.md
    "${PROJECT_SOURCE_DIR}/LICENSE.md"
    LICENSE.md
    "${LIMINE_DIR}/LICENSE"
    license/limine/LICENSE
    "${LIMINE_DIR}/3RDPARTY.md"
    license/limine/3RDPARTY.md
    "${_third_party}/uacpi/LICENSE"
    license/uacpi/LICENSE
    "${_third_party}/zydis/LICENSE"
    license/zydis/LICENSE
    "${_third_party}/zydis/dependencies/zycore/LICENSE"
    license/zycore/LICENSE
    "${_third_party}/freestanding-lgrt/LICENSE.TXT"
    license/freestanding-lgrt/LICENSE
    "${_third_party}/freestanding-cxx-hdrs-gnu/COPYING3"
    license/freestanding-cxx-hdrs-gnu/LICENSE
    "${_third_party}/freestanding-cxx-hdrs-gnu/COPYING.RUNTIME"
    license/freestanding-cxx-hdrs-gnu/COPYING.RUNTIME
    "${EREBUS_INITRD_FILE}"
    boot/initrd.tar
)
add_dependencies(os_iso initrd)

add_qemu_targets(
  qemu
  ISO_TARGET os_iso
  ISO_FILE "${CMAKE_CURRENT_BINARY_DIR}/erebus.iso"
  OVMF_CODE "${OVMF_DIR}/ovmf-code-x86_64.fd"
  OVMF_VARS "${OVMF_DIR}/ovmf-vars-x86_64.fd"
)

# The same image around the test kernel, with the user test image as its root task, and the
# targets that run it.
if(EREBUS_BUILD_TESTS)
  add_uefi_iso(
    test_iso
    OUTPUT erebus-test.iso
    EFI_IMAGE boot/limine/limine-uefi-cd.bin
    FILES
      "${LIMINE_DIR}/limine-uefi-cd.bin"
      boot/limine/limine-uefi-cd.bin
      "${LIMINE_DIR}/BOOTX64.EFI"
      EFI/BOOT/BOOTX64.EFI
      "${PROJECT_SOURCE_DIR}/misc/limine.conf"
      boot/limine/limine.conf
      "$<TARGET_FILE:kernel_test>"
      boot/kernel.elf
      "$<TARGET_FILE:user_test>"
      boot/user.elf
      "${EREBUS_INITRD_FILE}"
      boot/initrd.tar
  )
  add_dependencies(test_iso initrd)

  add_kernel_test_targets(
    ISO_TARGET test_iso
    ISO_FILE "${CMAKE_CURRENT_BINARY_DIR}/erebus-test.iso"
    OVMF_CODE "${OVMF_DIR}/ovmf-code-x86_64.fd"
    OVMF_VARS "${OVMF_DIR}/ovmf-vars-x86_64.fd"
  )
endif()

# ------------------------------------------------------------------------------
# Documentation: the pages in docs/ and the API, as HTML, and the API as JSON for tools
# ------------------------------------------------------------------------------
add_doxygen_docs(
  docs
  BRIEF "${PROJECT_DESCRIPTION}"
  MAINPAGE "${PROJECT_SOURCE_DIR}/docs/README.md"
  INPUTS
    "${PROJECT_SOURCE_DIR}/docs"
    "${PROJECT_SOURCE_DIR}/kernel/include"
    "${PROJECT_SOURCE_DIR}/kernel/src"
    "${PROJECT_SOURCE_DIR}/common/api/include"
    "${PROJECT_SOURCE_DIR}/common/base/include"
    "${PROJECT_SOURCE_DIR}/common/simd/include"
    "${PROJECT_SOURCE_DIR}/common/libc/include"
    "${PROJECT_SOURCE_DIR}/common/libc/src"
    "${PROJECT_SOURCE_DIR}/common/containers/include"
    "${PROJECT_SOURCE_DIR}/common/crypto/include"
    "${PROJECT_SOURCE_DIR}/common/crypto/src"
    "${PROJECT_SOURCE_DIR}/common/format/include"
    "${PROJECT_SOURCE_DIR}/tests/framework"
  EXCLUDE
    "${PROJECT_SOURCE_DIR}/kernel/include/boot/limine.h"
    "${PROJECT_SOURCE_DIR}/common/libc/include/elf.h"
  INCLUDE_PATH
    "${PROJECT_SOURCE_DIR}/kernel/include"
    "${PROJECT_SOURCE_DIR}/common/api/include"
    "${PROJECT_SOURCE_DIR}/common/base/include"
    "${PROJECT_SOURCE_DIR}/common/simd/include"
    "${PROJECT_SOURCE_DIR}/common/libc/include"
    "${PROJECT_SOURCE_DIR}/common/containers/include"
    "${PROJECT_SOURCE_DIR}/common/crypto/include"
    "${PROJECT_SOURCE_DIR}/common/format/include"
    "${PROJECT_SOURCE_DIR}/user/libs/libsys/include"
    "${PROJECT_SOURCE_DIR}/user/libs/librt/include"
    "${PROJECT_SOURCE_DIR}/user/libs/libproc/include"
    "${PROJECT_SOURCE_DIR}/user/libs/libdma/include"
    "${PROJECT_SOURCE_DIR}/user/libs/libblk-server/include"
    "${PROJECT_SOURCE_DIR}/user/libs/libvfs-server/include"
    "${PROJECT_SOURCE_DIR}/user/vfs/include"
    "${PROJECT_SOURCE_DIR}/user/root/include"
    "${PROJECT_SOURCE_DIR}/user/root/src"
)
