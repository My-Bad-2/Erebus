set(erebus_api_modules
    interface/errors.cppm
    interface/abi.cppm
    interface/pci_regs.cppm
    interface/api.cppm
)

add_library(erebus_kapi STATIC)
add_library(erebus::kapi ALIAS erebus_kapi)
target_sources(erebus_kapi PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES ${erebus_api_modules})
target_link_libraries(
  erebus_kapi
  PRIVATE erebus::kernel_abi erebus::warnings
  PUBLIC erebus::kbase
)
set_target_properties(erebus_kapi PROPERTIES SYSTEM TRUE)

add_library(erebus_uapi STATIC)
add_library(erebus::uapi ALIAS erebus_uapi)
target_sources(erebus_uapi PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES ${erebus_api_modules})
target_link_libraries(
  erebus_uapi
  PRIVATE erebus::user_abi erebus::warnings
  PUBLIC erebus::ubase
)
set_target_properties(erebus_uapi PROPERTIES SYSTEM TRUE)

erebus_code_quality(erebus_kapi)
