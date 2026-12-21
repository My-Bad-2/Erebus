set(erebus_containers_modules
    interface/allocator.cppm
    interface/lock_policy.cppm
    interface/linked_list.cppm
    interface/avl_tree.cppm
    interface/ring_buffer.cppm
    interface/vector.cppm
    interface/hashmap.cppm
    interface/bplus_tree.cppm
    interface/containers.cppm
)

add_library(erebus_kcontainers STATIC)
add_library(erebus::kcontainers ALIAS erebus_kcontainers)
target_sources(
  erebus_kcontainers
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES ${erebus_containers_modules}
)
target_link_libraries(
  erebus_kcontainers
  PRIVATE erebus::kernel_abi erebus::warnings
  PUBLIC erebus::klibc
)
set_target_properties(erebus_kcontainers PROPERTIES SYSTEM TRUE)

add_library(erebus_ucontainers STATIC)
add_library(erebus::ucontainers ALIAS erebus_ucontainers)
target_sources(
  erebus_ucontainers
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES ${erebus_containers_modules}
)
target_link_libraries(
  erebus_ucontainers
  PRIVATE erebus::user_abi erebus::warnings
  PUBLIC erebus::ulibc
)
set_target_properties(erebus_ucontainers PROPERTIES SYSTEM TRUE)

erebus_code_quality(erebus_kcontainers)
