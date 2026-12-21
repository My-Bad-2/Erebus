set(erebus_simd_modules
    interface/isa.cppm
    interface/arch_x86.cppm
    interface/simd.cppm
)

add_library(erebus_ksimd STATIC)
add_library(erebus::ksimd ALIAS erebus_ksimd)
target_sources(erebus_ksimd PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES ${erebus_simd_modules})
target_link_libraries(
  erebus_ksimd
  PRIVATE erebus::kernel_abi erebus::warnings
  PUBLIC erebus::kbase
)
set_target_properties(erebus_ksimd PROPERTIES SYSTEM TRUE)

add_library(erebus_usimd STATIC)
add_library(erebus::usimd ALIAS erebus_usimd)
target_sources(erebus_usimd PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES ${erebus_simd_modules})
target_link_libraries(
  erebus_usimd
  PRIVATE erebus::user_abi erebus::warnings
  PUBLIC erebus::ubase
)
set_target_properties(erebus_usimd PROPERTIES SYSTEM TRUE)

erebus_code_quality(erebus_ksimd)
