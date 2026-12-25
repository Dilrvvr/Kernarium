# SPDX-License-Identifier: GPL-2.0-or-later

add_executable(uml_apple_audio_playback_tests apple_playback_tests.cpp silent_output.mm)
target_link_libraries(uml_apple_audio_playback_tests PRIVATE UML::AudioDevice)
uml_add_integration_test(NAME apple-audio-playback
    COMMAND uml_apple_audio_playback_tests LABELS audio TIMEOUT 20
)

# The interruption test builds the sink for the iOS Simulator itself, so it
# needs no target of this tree. It runs in a simulator device it creates and
# deletes, and ends its own steps before the timeout.
# It runs twice: on iOS 27, where the system posts the session becoming inactive
# and the resumption recommendation, and on iOS 26, the iOS floor, where it
# posts the interruption notification and the sink and the microphone fall back
# to the earlier engine calls.
# Each run is several rows, so that none takes long: the runner deals the
# test's cases over them by name, and a new case joins a row on its own. The
# rows run one at a time.
set(_interruption_shards 3)
math(EXPR _last "${_interruption_shards} - 1")
foreach(_index RANGE ${_last})
    math(EXPR _number "${_index} + 1")
    set(_command
        ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/run_ios_interruption.py
        --sink-directory
        ${PROJECT_SOURCE_DIR}/darwin/device/audio
        --include-directory
        ${PROJECT_SOURCE_DIR}/darwin
        --shard
        ${_index}/${_interruption_shards}
    )
    uml_add_integration_test(NAME apple-audio-interruption-shard${_number}
        COMMAND ${_command} --deployment-target 27.0
        LABELS audio TIMEOUT 1560
    )
    uml_add_integration_test(NAME apple-audio-interruption-ios26-shard${_number}
        COMMAND ${_command} --deployment-target 26.0 --runtime-major 26
            --legacy-session-notifications
        LABELS audio TIMEOUT 1560
    )
    set_tests_properties(
        apple-audio-interruption-shard${_number}
        apple-audio-interruption-ios26-shard${_number}
        PROPERTIES SKIP_RETURN_CODE 77 RESOURCE_LOCK apple-audio-interruption
    )
endforeach()
