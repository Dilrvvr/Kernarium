# SPDX-License-Identifier: GPL-2.0-or-later

uml_add_tooling_test(
    NAME kernarium-device-framework-symbols
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/kernarium/test_device_framework_symbols.py
    LABELS kernarium;package
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME kernarium-kernel-dsym-symbols
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/kernarium/test_kernel_dsym_symbols.py
    LABELS kernarium;package
    TIMEOUT 180
)

uml_add_tooling_test(
    NAME kernarium-device-framework-embed
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/kernarium/test_device_framework_embed.py
    LABELS kernarium;package
    TIMEOUT 120
)

# The packaged frameworks keep a valid signature through the strip: the
# fixture is a checkout of tiny iOS frameworks that the real script packages.
uml_add_tooling_shards(
    NAME kernarium-package-framework-signatures
    SCRIPT ${PROJECT_SOURCE_DIR}/tests/tooling/kernarium/test_package_framework_signatures.py
    ARGS PackageFrameworkSignatureTests
    COUNT 4
    LABELS kernarium;package
    TIMEOUT 240
)

# Packaging refuses a runtime that was not linked with the selected GPU prefix,
# from the record the runtime's build left; the same fixture, in a test of its own.
uml_add_tooling_shards(
    NAME kernarium-package-linked-gpu-prefix
    SCRIPT ${PROJECT_SOURCE_DIR}/tests/tooling/kernarium/test_package_framework_signatures.py
    ARGS RuntimeGpuPrefixRecordPackagingTests
    COUNT 4
    LABELS kernarium;package
    TIMEOUT 240
)

# The runtime's build records the GPU prefix it linked, for packaging: a real
# CMake and Ninja build of a small library with the same steps.
uml_add_tooling_test(
    NAME kernarium-runtime-gpu-prefix-record
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/kernarium/test_runtime_gpu_prefix_record.py
    LABELS kernarium;package
    TIMEOUT 120
)

# A device build of Andarium or Deckarium refuses a runtime that is not what the
# inputs of the commit it builds make: the record the packaging script writes
# into each framework, the check that reads it back from the built application,
# the override, the list of inputs, and Andarium's build phase run from its own
# text. The packaging script itself runs over tiny frameworks, with the phase run
# from the application's folder below the checkout, in tests of their own.
set(_packaged_runtime_tests ${PROJECT_SOURCE_DIR}/tests/tooling/kernarium/test_packaged_runtime.py)

uml_add_tooling_test(
    NAME kernarium-packaged-runtime-record
    COMMAND ${Python3_EXECUTABLE} -B ${_packaged_runtime_tests}
        StampTests PathDigestTests MachOTests InputListTests SourceTests OutputFolderTests
    LABELS kernarium;package
    TIMEOUT 240
)

uml_add_tooling_test(
    NAME kernarium-packaged-runtime-check
    COMMAND ${Python3_EXECUTABLE} -B ${_packaged_runtime_tests} CheckTests
    LABELS kernarium;package
    TIMEOUT 240
)

uml_add_tooling_test(
    NAME kernarium-packaged-runtime-override
    COMMAND ${Python3_EXECUTABLE} -B ${_packaged_runtime_tests}
        OverrideTests SystemPythonTests AndariumBuildPhaseTests
    LABELS kernarium;package
    TIMEOUT 240
)

uml_add_tooling_shards(
    NAME kernarium-package-runtime-record
    SCRIPT ${_packaged_runtime_tests}
    ARGS PackagingRecordTests
    COUNT 6
    LABELS kernarium;package
    TIMEOUT 240
)

# The same script over a small real CMake and Ninja project: the checkout's own
# incremental tree holds bytes that a fresh build of the commit would not make,
# and the published runtime holds the commit's.
uml_add_tooling_shards(
    NAME kernarium-package-real-build
    SCRIPT ${PROJECT_SOURCE_DIR}/tests/tooling/kernarium/test_package_real_build.py
    COUNT 4
    LABELS kernarium;package
    TIMEOUT 240
)

uml_add_tooling_test(
    NAME kernarium-package-runtime-nested
    COMMAND ${Python3_EXECUTABLE} -B ${_packaged_runtime_tests} AndariumNestedPathTests
    LABELS kernarium;package
    TIMEOUT 240
)

uml_add_tooling_test(
    NAME kernarium-ipad-automation-keys
    COMMAND ${Python3_EXECUTABLE}
        ${PROJECT_SOURCE_DIR}/tests/tooling/kernarium/test_ipad_automation_keys.py
    LABELS kernarium
    TIMEOUT 30
)

uml_add_tooling_test(
    NAME kernarium-ipad-automation-policy
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/kernarium/test_ipad_automation_policy.py
    LABELS kernarium
    TIMEOUT 300
)

uml_add_tooling_test(
    NAME kernarium-bluetooth-keyboard-report
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/kernarium/test_bluetooth_keyboard_report.py
    LABELS kernarium
    TIMEOUT 30
)

uml_add_tooling_test(
    NAME kernarium-ipad-automation-gestures
    COMMAND ${Python3_EXECUTABLE}
        ${PROJECT_SOURCE_DIR}/tests/tooling/kernarium/test_ipad_automation_gestures.py
    LABELS kernarium
    TIMEOUT 30
)

# A launch of Andarium keeps the phone silent unless the run tests haptics, and
# a command that would start a stopped Andarium without a guest is refused.
uml_add_tooling_test(
    NAME kernarium-ipad-automation-launch
    COMMAND ${Python3_EXECUTABLE}
        ${PROJECT_SOURCE_DIR}/tests/tooling/kernarium/test_ipad_automation_launch.py
    LABELS kernarium
    TIMEOUT 30
)

uml_add_tooling_test(
    NAME kernarium-ipad-automation-supervisor
    COMMAND ${Python3_EXECUTABLE}
        ${PROJECT_SOURCE_DIR}/tests/tooling/kernarium/test_ipad_automation_supervisor.py
    LABELS kernarium
    TIMEOUT 120
)

# The host's test run records no screen video and keeps no attachments: the
# scheme says so, `start` refuses a run file that does not, and the result
# bundle goes under the state directory.
uml_add_tooling_test(
    NAME kernarium-ipad-automation-recording
    COMMAND ${Python3_EXECUTABLE}
        ${PROJECT_SOURCE_DIR}/tests/tooling/kernarium/test_ipad_automation_recording.py
    LABELS kernarium
    TIMEOUT 30
)

# `watch` keeps the host serving: it adopts a serving host and replaces one that
# is shown to be dead. It waits for a serving host after an approval failure
# and ends if it cannot observe the host or establish that it is gone.
# The tests run the script and its supervisor against fake `xcrun`, `xcodebuild` and
# `caffeinate` executables in a scratch folder.
#
# Both are pinned by real waits, so each file runs as several shards that CTest
# runs side by side (`--shard INDEX/COUNT`, automation_shards.py): together
# the shards run every test once. A shard's bound is sized from its share at
# gate concurrency on a loaded host.
function(_uml_add_watch_shards PREFIX SCRIPT COUNT)
    math(EXPR _last "${COUNT} - 1")
    foreach(_index RANGE ${_last})
        math(EXPR _number "${_index} + 1")
        uml_add_tooling_test(
            NAME ${PREFIX}-shard${_number}
            COMMAND ${Python3_EXECUTABLE}
                ${PROJECT_SOURCE_DIR}/tests/tooling/kernarium/${SCRIPT}
                --shard ${_index}/${COUNT}
            LABELS kernarium
            TIMEOUT 300
        )
    endforeach()
endfunction()

_uml_add_watch_shards(kernarium-ipad-automation-watch
    test_ipad_automation_watch.py 6
)
_uml_add_watch_shards(kernarium-ipad-automation-watch-process
    test_ipad_automation_watch_process.py 4
)

uml_add_tooling_test(
    NAME kernarium-automation-shards
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/kernarium/test_automation_shards.py
    LABELS kernarium
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME kernarium-audio-interrupter
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/kernarium/test_audio_interrupter.py
    LABELS kernarium
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME kernarium-payload-removal
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/kernarium/test_payload_removal.py
    LABELS kernarium
    TIMEOUT 60
)

if(TARGET uml-initramfs)
    uml_add_tooling_test(
        NAME kernarium-automation-payload
        COMMAND ${Python3_EXECUTABLE} -B
            ${PROJECT_SOURCE_DIR}/tests/tooling/kernarium/test_automation_payload.py
            --tool $<TARGET_FILE:uml-initramfs>
        LABELS kernarium;boot
        TIMEOUT 60
    )
endif()

# Every host-side end of a running guest goes through the launcher's stop, which
# has the guest write back first.
uml_add_tooling_test(
    NAME kernarium-host-stop-paths
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/kernarium/test_host_stop_paths.py
    LABELS kernarium
    TIMEOUT 30
)
