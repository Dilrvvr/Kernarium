# SPDX-License-Identifier: GPL-2.0-or-later

uml_add_tooling_test(
    NAME arm64-jit-zero-gate
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/performance/test_jit_zero_gate.py
    LABELS performance
    TIMEOUT 30
)

uml_add_tooling_test(
    NAME performance-runner-cli
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/performance/test_cli.py
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
    LABELS performance
    TIMEOUT 30
)

uml_add_tooling_test(
    NAME geekbench-guest-script
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/performance/test_geekbench_script.py
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
    LABELS performance
    TIMEOUT 60
)

uml_add_tooling_test(
    NAME geekbench-image-tool
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/performance/test_geekbench_images.py
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
    LABELS performance
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME guest-sample-symbolization
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/performance/symbolize_guest_samples_tests.py
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
    LABELS performance
    TIMEOUT 30
)

uml_add_tooling_test(
    NAME x86-guest-sample-symbolization
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/performance/symbolize_x86_guest_samples_tests.py
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
    LABELS performance
    TIMEOUT 60
)

uml_add_tooling_test(
    NAME gadget-cache-census-analysis
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/performance/gadget_cache_census_tests.py
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
    LABELS performance
    TIMEOUT 30
)

uml_add_tooling_test(
    NAME steam-boot-bench-contract
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/performance/steam_boot_bench_tests.py
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
    LABELS performance;steam
    TIMEOUT 300
)

uml_add_tooling_test(
    NAME android-launch-suite-contract
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/performance/android_launch_suite_tests.py
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
    LABELS performance;android
    TIMEOUT 90
)

uml_add_tooling_test(
    NAME x86-dispatch-inspector
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/performance/test_x86_dispatch_inspector.py
    LABELS performance;x86-64
    TIMEOUT 60
)

uml_add_tooling_test(
    NAME release-qualification-judge
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/performance/test_qualification_judge.py
    LABELS performance
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME release-qualification-receipt
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/performance/test_qualification_receipt.py
    LABELS performance
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME release-qualification-memory
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/performance/test_qualification_memory.py
    LABELS performance
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME x86-phone-pairs
    COMMAND ${CMAKE_COMMAND} -E env UML_CXX=${CMAKE_CXX_COMPILER}
        ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/performance/test_x86_phone_pairs.py
    LABELS performance;x86-64
    TIMEOUT 60
)

uml_add_tooling_shards(
    NAME x86-phone-pairs-device
    SCRIPT ${PROJECT_SOURCE_DIR}/tests/tooling/performance/test_x86_phone_pairs_device.py
    COUNT 3
    LABELS performance;x86-64
    TIMEOUT 90
)
