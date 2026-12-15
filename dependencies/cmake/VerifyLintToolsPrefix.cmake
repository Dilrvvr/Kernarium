# SPDX-License-Identifier: GPL-2.0-or-later
# Verify a lint-tools prefix without executing its contents.
if(NOT DEFINED PREFIX OR "${PREFIX}" STREQUAL "")
    message(FATAL_ERROR "PREFIX is required for lint-tools prefix verification")
endif()

get_filename_component(_dependencies "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
foreach(_manifest IN ITEMS MANIFEST LLVM_MANIFEST)
    if(_manifest MATCHES "^MANIFEST$")
        set(_tracked "${_dependencies}/lint-tools/archives.tsv")
    else()
        set(_tracked "${_dependencies}/llvm/archives.tsv")
    endif()
    if(DEFINED ${_manifest})
        get_filename_component(_requested "${${_manifest}}" ABSOLUTE)
        if(NOT "${_requested}" STREQUAL "${_tracked}")
            message(FATAL_ERROR "${_manifest} must refer to the tracked manifest")
        endif()
    endif()
endforeach()

execute_process(
    COMMAND /bin/sh "${_dependencies}/build-lint-tools.sh" --verify-only --prefix "${PREFIX}"
    RESULT_VARIABLE _result
    ERROR_VARIABLE _error
    OUTPUT_QUIET
)
if(NOT "${_result}" STREQUAL "0")
    message(
        FATAL_ERROR
        "Lint-tools prefix verification failed. See dependencies/README.md.\n${_error}"
    )
endif()
