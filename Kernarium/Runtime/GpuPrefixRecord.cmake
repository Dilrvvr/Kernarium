# SPDX-License-Identifier: GPL-2.0-or-later

# The record of the Apple GPU prefix a runtime framework was linked with.
#
# Packaging (Kernarium/scripts/package-ios-frameworks.sh) puts the GPU
# frameworks of one prefix beside the runtimes, so it has to know which prefix
# a runtime really linked, not which one its tree is configured with now: a
# configure that switches the prefix relinks nothing. The record is a file
# beside the framework, outside the bundle, that holds the canonical prefix.
# The step after a successful link writes it and the step before the next link
# removes it, so a runtime whose link did not finish has none, and packaging
# refuses a runtime without one.
#
# Included by Kernarium/Runtime/CMakeLists.txt, and run as `cmake -P` by the
# step that writes the record.

if(CMAKE_SCRIPT_MODE_FILE STREQUAL CMAKE_CURRENT_LIST_FILE)
    if(NOT DEFINED PREFIX OR NOT DEFINED RECORD)
        message(FATAL_ERROR "PREFIX and RECORD are required to record the GPU prefix")
    endif()
    file(REAL_PATH "${PREFIX}" _canonical_prefix)
    file(WRITE "${RECORD}.partial" "${_canonical_prefix}\n")
    file(RENAME "${RECORD}.partial" "${RECORD}")
    return()
endif()

# kernarium_record_gpu_prefix(TARGET PREFIX RECORD): PREFIX is the prefix the
# configured TARGET links, RECORD the file beside its framework.
function(kernarium_record_gpu_prefix target prefix record)
    add_custom_command(
        TARGET ${target}
        PRE_LINK
        COMMAND "${CMAKE_COMMAND}" -E rm -f "${record}"
        COMMENT "Removing the record of the GPU prefix before ${target} links"
        VERBATIM
    )
    add_custom_command(
        TARGET ${target}
        POST_BUILD
        COMMAND
            "${CMAKE_COMMAND}" "-DPREFIX=${prefix}" "-DRECORD=${record}" -P
            "${CMAKE_CURRENT_FUNCTION_LIST_FILE}"
        BYPRODUCTS "${record}"
        COMMENT "Recording the GPU prefix ${target} was linked with"
        VERBATIM
    )
endfunction()
