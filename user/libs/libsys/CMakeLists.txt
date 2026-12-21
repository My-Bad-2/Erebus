file(GLOB_RECURSE sys_sources CONFIGURE_DEPENDS "src/*.cpp")
set(sys_modules
    interface/abi.cppm
    interface/invoker.cppm
    interface/syscalls.cppm
    interface/sys.cppm
)

add_library(libsys STATIC)
target_sources(
  libsys
  PRIVATE ${sys_sources}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES ${sys_modules}
)
set_target_properties(libsys PROPERTIES OUTPUT_NAME sys)
add_library(erebus::sys ALIAS libsys)

target_link_libraries(
  libsys
  PUBLIC erebus::user_abi erebus::warnings erebus::ulibc erebus::uapi erebus::uformat user_lgrt
)

# Kernel-ABI build of the pure ABI definitions so kernel tests can compare user vs kernel ABI
# without mixing user/kernel BMIs.
add_library(sys_abi_kernel STATIC)
target_sources(sys_abi_kernel PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES interface/abi.cppm)
target_link_libraries(
  sys_abi_kernel
  PUBLIC erebus::kernel_abi erebus::warnings erebus::kapi
)

erebus_code_quality(libsys)
