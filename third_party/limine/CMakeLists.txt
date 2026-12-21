# ==============================================================================
# Limine: prebuilt bootloader binaries, downloaded and checked at configure time.
# ==============================================================================

include(FetchContent)

set(
  EREBUS_LIMINE_URL
  "https://github.com/Limine-Bootloader/Limine/releases/download/v12.12.0/limine-binary.tar.gz"
  CACHE STRING
  "Archive of prebuilt Limine binaries"
)
set(
  EREBUS_LIMINE_SHA256
  "c79f417dbda8f431c6907f1306da83205fe4200130d7d5011786d290e860ff40"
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
