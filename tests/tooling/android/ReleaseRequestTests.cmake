# SPDX-License-Identifier: GPL-2.0-or-later

uml_add_tooling_test(
    NAME android-release-request-l21
    COMMAND
        ${CMAKE_COMMAND} -E env "TMPDIR=${CMAKE_CURRENT_BINARY_DIR}"
        ${Python3_EXECUTABLE} -I -B
        ${PROJECT_SOURCE_DIR}/tools/android-release-request/fixtures/test-live-harness.py
        ${PROJECT_SOURCE_DIR}/tools/android-release-request --l21-only
    LABELS android;audit
    TIMEOUT 120
)
