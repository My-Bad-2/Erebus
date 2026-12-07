# ==============================================================================
# Userland: shared runtime (libs/), root task (root/), and initrd drivers
# ==============================================================================
set(EREBUS_USER_LINKER_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/linker/linker.ld" CACHE INTERNAL "")
define_property(GLOBAL PROPERTY EREBUS_INITRD_ENTRIES
        BRIEF_DOCS "Pairs of <target>:<arcname> to pack into initrd.tar"
)
set_property(GLOBAL PROPERTY EREBUS_INITRD_ENTRIES "")

# Builds a standalone ring-3 ELF linked against user_objects and user/linker/linker.ld.
function(add_user_image target)
    add_executable(${target} ${ARGN})
    target_link_libraries(${target} PRIVATE user_objects)
    target_link_options(${target} PRIVATE "LINKER:--script=${EREBUS_USER_LINKER_SCRIPT}")
    set_target_properties(${target} PROPERTIES
            LINK_DEPENDS "${EREBUS_USER_LINKER_SCRIPT}"
            SUFFIX ".elf"
    )
endfunction()

# Builds a ring-3 driver/server ELF and registers it for packing into initrd.tar.
# Usage: add_initrd_elf(<target> <sources...>)
function(add_initrd_elf target)
    add_user_image(${target} ${ARGN})
    erebus_code_quality(${target})
    set_property(GLOBAL APPEND PROPERTY EREBUS_INITRD_ENTRIES "${target}:${target}.elf")
endfunction()

add_subdirectory(libs)
add_subdirectory(root)

# Auto-discover driver/service subdirectories (excluding libs/, root/, linker/).
file(GLOB user_subdirs RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}" LIST_DIRECTORIES true "*")
list(SORT user_subdirs)
foreach (dir IN LISTS user_subdirs)
    if (dir STREQUAL "libs" OR dir STREQUAL "root" OR dir STREQUAL "linker")
        continue()
    endif ()
    if (IS_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/${dir}"
            AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${dir}/CMakeLists.txt")
        add_subdirectory("${dir}")
    endif ()
endforeach ()

# ------------------------------------------------------------------------------
# Pack all registered driver ELFs into initrd.tar (works even when empty)
# ------------------------------------------------------------------------------
find_package(Python3 REQUIRED COMPONENTS Interpreter)

get_property(_initrd_entries GLOBAL PROPERTY EREBUS_INITRD_ENTRIES)
set(_initrd_args "")
set(_initrd_deps "${PROJECT_SOURCE_DIR}/cmake/scripts/make_initrd.py")
foreach (entry IN LISTS _initrd_entries)
    string(REPLACE ":" ";" _pair "${entry}")
    list(GET _pair 0 _tgt)
    list(GET _pair 1 _arcname)
    list(APPEND _initrd_args "$<TARGET_FILE:${_tgt}>=${_arcname}")
    list(APPEND _initrd_deps ${_tgt})
endforeach ()

set(EREBUS_INITRD_FILE "${CMAKE_BINARY_DIR}/initrd.tar" CACHE INTERNAL "Path to generated initrd.tar")

add_custom_command(
        OUTPUT "${EREBUS_INITRD_FILE}"
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/cmake/scripts/make_initrd.py"
        "${EREBUS_INITRD_FILE}" ${_initrd_args}
        DEPENDS ${_initrd_deps}
        COMMENT "Packing initrd.tar"
        VERBATIM
)

add_custom_target(initrd DEPENDS "${EREBUS_INITRD_FILE}")