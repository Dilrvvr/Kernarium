# SPDX-License-Identifier: GPL-2.0-or-later

# Each family switches from changed to all after its formatting sweep.
set(_style_scope_cpp changed)
set(_style_scope_swift changed)
set(_style_scope_python all)
set(_style_scope_cmake all)
set(_style_scope_shell all)
foreach(
    _family
    IN
    ITEMS cpp swift python cmake shell
)
    set(_scope "${_style_scope_${_family}}")
    set(_delta_args)
    # A whole-tree check reads every file of its family.
    set(_timeout 300)
    if(_scope STREQUAL "changed")
        set(_delta_args --base HEAD --allow-empty-diff)
        set(_timeout 30)
    endif()
    uml_add_tooling_test(NAME style-format-${_family}
        COMMAND "${Python3_EXECUTABLE}"
            "${PROJECT_SOURCE_DIR}/scripts/check-formatting.py"
            --language "${_family}" --scope "${_scope}" ${_delta_args}
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT ${_timeout}
    )
endforeach()

foreach(_family IN ITEMS swift python shell markdown)
    uml_add_tooling_test(NAME style-lint-${_family}
        COMMAND "${Python3_EXECUTABLE}"
            "${PROJECT_SOURCE_DIR}/scripts/check-lint.py" --language "${_family}"
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 30
    )
endforeach()

set(_apple_metadata_check "${CMAKE_CURRENT_LIST_DIR}/test_apple_metadata_checks.py")
uml_add_tooling_test(NAME style-format-apple-metadata
    COMMAND "${Python3_EXECUTABLE}" "${_apple_metadata_check}" check
        "${PROJECT_SOURCE_DIR}"
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 30
)
uml_add_tooling_test(NAME style-apple-metadata-fixtures
    COMMAND "${Python3_EXECUTABLE}" "${_apple_metadata_check}" fixtures
        "${CMAKE_BINARY_DIR}"
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 30
)

uml_add_tooling_shards(
    NAME style-runner-formatting-fixtures
    SCRIPT "${CMAKE_CURRENT_LIST_DIR}/test_style_formatting.py"
    COUNT 3
    ARGS --build-dir "${CMAKE_BINARY_DIR}"
    TIMEOUT 120
)

foreach(
    _fixture
    IN
    ITEMS
        runner-lint-fixtures
        runner-lint-rekey-fixtures
        runner-lint-sweep-fixtures
        runner-lint-batch-fixtures
        reformat-branch-fixture
        workflow-isolation
)
    uml_add_tooling_test(NAME style-${_fixture}
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_LIST_DIR}/test_style.py" "${_fixture}"
            "${CMAKE_BINARY_DIR}"
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 55
    )
endforeach()
