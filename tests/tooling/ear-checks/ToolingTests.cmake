# SPDX-License-Identifier: GPL-2.0-or-later

# The ear checks by automation (tools/ear-checks). Every test runs on
# synthetic sound and stand-ins: no speech is played, no model, device or
# recorder is reached.
foreach(
    _ear_check_test
    IN
    ITEMS
        audio-controls:test_ear_audio_controls.py
        files:test_ear_files.py
        compare:test_ear_compare.py
        judge:test_ear_judge.py
        clock:test_ear_clock.py
        driver:test_ear_driver.py
        drive-b1:test_drive_b1.py
)
    string(REPLACE ":" ";" _ear_check_parts "${_ear_check_test}")
    list(GET _ear_check_parts 0 _ear_check_name)
    list(GET _ear_check_parts 1 _ear_check_script)
    uml_add_tooling_test(
        NAME ear-checks-${_ear_check_name}
        COMMAND ${Python3_EXECUTABLE} -B
            ${PROJECT_SOURCE_DIR}/tests/tooling/ear-checks/${_ear_check_script}
        LABELS ear-checks
        TIMEOUT 180
    )
endforeach()
