set(orbis_headers
    include/orbis/block_cache.hpp
    include/orbis/bplus_tree.hpp
    include/orbis/concepts.hpp
    include/orbis/extent_map.hpp
    include/orbis/format.hpp
    include/orbis/volume.hpp
    include/orbis/volume_types.hpp
    include/orbis/detail/volume_extents.hpp
    include/orbis/detail/volume_meta.hpp
    include/orbis/detail/volume_snapshots.hpp
    include/orbis/detail/volume_wal.hpp
)

add_library(liborbis INTERFACE)
add_library(erebus::liborbis ALIAS liborbis)

target_sources(liborbis INTERFACE FILE_SET HEADERS BASE_DIRS include FILES ${orbis_headers})
set_target_properties(liborbis PROPERTIES CXX_MODULE_STD OFF)
target_link_libraries(liborbis INTERFACE erebus::base erebus::containers erebus::ucrypto)

erebus_code_quality(liborbis)
