file(GLOB_RECURSE dma_sources CONFIGURE_DEPENDS "src/*.cpp")
file(GLOB_RECURSE dma_modules CONFIGURE_DEPENDS "interface/*.cppm")

add_library(libdma STATIC)
target_sources(
  libdma
  PRIVATE ${dma_sources}
  PUBLIC FILE_SET CXX_MODULES BASE_DIRS interface FILES ${dma_modules}
)
set_target_properties(libdma PROPERTIES OUTPUT_NAME dma)
add_library(erebus::dma ALIAS libdma)

target_link_libraries(libdma PUBLIC erebus::rt)

erebus_code_quality(libdma)
