# ==============================================================================
# Limine: prebuilt bootloader binaries, downloaded and checked at configure time.
# ==============================================================================

include(FetchContent)

set(
  EREBUS_LIMINE_URL
  "https://github.com/Limine-Bootloader/Limine/releases/download/v12.11.3/limine-binary.tar.gz"
  CACHE STRING
  "Archive of prebuilt Limine binaries"
)
set(
  EREBUS_LIMINE_SHA256
  "1bd3116e73f58024abd4b288e6045aa5b2b74a3be5326820c7b06a0a9a6d30e6"
  CACHE STRING
  "SHA-256 of that archive"
)

FetchContent_Declare(
  limine
  URL "${EREBUS_LIMINE_URL}"
  URL_HASH "SHA256=${EREBUS_LIMINE_SHA256}"
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  DOWNLOAD_NO_PROGRESS TRUE
)
FetchContent_MakeAvailable(limine)

set(LIMINE_DIR "${limine_SOURCE_DIR}" PARENT_SCOPE)
message(STATUS "Limine: ${limine_SOURCE_DIR}")
