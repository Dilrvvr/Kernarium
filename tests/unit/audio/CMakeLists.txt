# SPDX-License-Identifier: GPL-2.0-or-later

# The mute clock is a header, so its test needs no audio device.
add_executable(uml_audio_mute_clock_tests mute_clock_tests.cpp)
target_include_directories(
    uml_audio_mute_clock_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/darwin/device/audio
)
uml_add_unit_test(NAME audio-mute-clock COMMAND uml_audio_mute_clock_tests
    LABELS audio
)

# So is the guest's timeout for the device's control messages.
add_executable(uml_audio_message_timeout_tests message_timeout_tests.cpp)
target_include_directories(
    uml_audio_message_timeout_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/darwin/device/audio
)
uml_add_unit_test(NAME audio-message-timeout
    COMMAND uml_audio_message_timeout_tests LABELS audio
)

# So is the output's IO cycle for a guest stream.
add_executable(uml_audio_output_cycle_tests output_cycle_tests.cpp)
target_include_directories(
    uml_audio_output_cycle_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/darwin/device/audio
)
uml_add_unit_test(NAME audio-output-cycle COMMAND uml_audio_output_cycle_tests
    LABELS audio
)

# So is what the audio session's interruptions leave for an output that is made
# while one stands.
add_executable(uml_audio_interruption_record_tests interruption_record_tests.cpp)
target_include_directories(
    uml_audio_interruption_record_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/darwin/device/audio
)
uml_add_unit_test(NAME audio-interruption-record
    COMMAND uml_audio_interruption_record_tests LABELS audio
)

# So are the block ring a real-time microphone thread fills and the gate that
# makes a stop of the microphone final.
add_executable(uml_audio_capture_block_ring_tests capture_block_ring_tests.cpp)
target_include_directories(
    uml_audio_capture_block_ring_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/darwin/device/audio
)
uml_add_unit_test(NAME audio-capture-block-ring
    COMMAND uml_audio_capture_block_ring_tests LABELS audio
)

# So is the microphone's actor, over a fake system whose queue the test runs.
add_executable(uml_audio_microphone_actor_tests microphone_actor_tests.cpp)
target_include_directories(
    uml_audio_microphone_actor_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/darwin/device/audio
)
uml_add_unit_test(NAME audio-microphone-actor
    COMMAND uml_audio_microphone_actor_tests LABELS audio
)

# So is when the host output has run out of the guest's sound.
add_executable(uml_audio_underrun_tests underrun_tests.cpp)
target_include_directories(
    uml_audio_underrun_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/darwin/device/audio
)
uml_add_unit_test(NAME audio-underrun COMMAND uml_audio_underrun_tests
    LABELS audio
)

# So is when the output rests its engine for a paused media session, and the
# hub's word about the session.
add_executable(uml_audio_output_rest_tests output_rest_tests.cpp)
target_include_directories(
    uml_audio_output_rest_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/darwin/device/audio
)
uml_add_unit_test(NAME audio-output-rest COMMAND uml_audio_output_rest_tests
    LABELS audio
)

# So is the media cushion's account: which completions the device owes the
# guest before the output has consumed a period, the hold-back and the drain.
add_executable(uml_audio_media_cushion_tests media_cushion_tests.cpp)
target_include_directories(
    uml_audio_media_cushion_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/darwin/device/audio ${CMAKE_CURRENT_SOURCE_DIR}
)
uml_add_unit_test(NAME audio-media-cushion
    COMMAND uml_audio_media_cushion_tests LABELS audio
)

# So is when the Apple output replaces its engine, how long it waits for a
# route that is not there, and what it does with a paused media's engine.
add_executable(uml_audio_output_recovery_tests output_recovery_tests.cpp)
target_include_directories(
    uml_audio_output_recovery_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/darwin/device/audio
)
uml_add_unit_test(NAME audio-output-recovery
    COMMAND uml_audio_output_recovery_tests LABELS audio
)

# So is the audio session's category and options for the clients that need it.
add_executable(uml_audio_session_category_tests session_category_tests.cpp)
target_include_directories(
    uml_audio_session_category_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/darwin/device/audio
)
uml_add_unit_test(NAME audio-session-category
    COMMAND uml_audio_session_category_tests LABELS audio
)

# So are the background mode, the host's hold, the activity channel and what
# the output's plan does with the audio session, over a fake session, and the
# real fence against the hub's settled condition.
add_executable(uml_audio_background_hold_tests background_hold_tests.cpp)
target_include_directories(
    uml_audio_background_hold_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/darwin/device/audio ${PROJECT_SOURCE_DIR}/tests/unit/runtime
)
target_link_libraries(uml_audio_background_hold_tests PRIVATE UML::RuntimeThreadFence)
uml_add_unit_test(NAME audio-background-hold
    COMMAND uml_audio_background_hold_tests LABELS audio
)

if(TARGET uml_audio_device)
    add_executable(uml_virtio_sound_tests virtio_sound_tests.cpp)
    target_include_directories(uml_virtio_sound_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(uml_virtio_sound_tests PRIVATE UML::AudioDevice)
    uml_add_unit_test(NAME virtio-sound-protocol COMMAND uml_virtio_sound_tests
        LABELS audio
    )

    # The media cushion in the device: the completions it owes, the sound it
    # reports, the hold-back, the drain, the pause, the flush and the play-out,
    # over a player model on a test clock.
    add_executable(uml_audio_media_cushion_device_tests media_cushion_device_tests.cpp)
    target_include_directories(
        uml_audio_media_cushion_device_tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
    )
    target_link_libraries(uml_audio_media_cushion_device_tests PRIVATE UML::AudioDevice)
    uml_add_unit_test(NAME audio-media-cushion-device
        COMMAND uml_audio_media_cushion_device_tests LABELS audio
    )

    # The periods a stream that continues behind the held sound offers before
    # its START, behind the real transport: the START and an abandoning
    # RELEASE wake it to ask for them.
    add_executable(uml_audio_media_cushion_transport_tests media_cushion_transport_tests.cpp)
    target_include_directories(
        uml_audio_media_cushion_transport_tests
        BEFORE
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}
            ${PROJECT_SOURCE_DIR}/tests/unit/gpu
            ${PROJECT_SOURCE_DIR}/tests/unit/vhost_user
            ${PROJECT_SOURCE_DIR}/darwin/device/gpu
    )
    target_link_libraries(uml_audio_media_cushion_transport_tests PRIVATE UML::AudioDevice)
    uml_add_unit_test(NAME audio-media-cushion-transport
        COMMAND uml_audio_media_cushion_transport_tests LABELS audio
    )

    # The thread that serves the guest's sound runs above the default quality
    # of service: the production factory over the null output.
    add_executable(uml_audio_service_thread_tests service_thread_tests.cpp)
    target_link_libraries(uml_audio_service_thread_tests PRIVATE UML::AudioDevice)
    uml_add_unit_test(NAME audio-service-thread
        COMMAND uml_audio_service_thread_tests LABELS audio
    )

    # The host's hold against the real device: the production fence over the
    # production factory's idle device, and a device that is inside its
    # construction, a call or its teardown. The binary stops threads of its own
    # process, so it runs alone.
    add_executable(uml_audio_background_hold_device_tests background_hold_device_tests.cpp)
    target_include_directories(
        uml_audio_background_hold_device_tests
        PRIVATE ${PROJECT_SOURCE_DIR}/tests/unit/runtime
    )
    target_link_libraries(
        uml_audio_background_hold_device_tests
        PRIVATE UML::AudioDevice UML::RuntimeThreadFence
    )
    uml_add_unit_test(NAME audio-background-hold-device
        COMMAND uml_audio_background_hold_device_tests LABELS audio
        TIMEOUT 240
    )

    # The Microphone setting, the capture source behind it and the ring
    # between the audio thread and the device, all over fakes: nothing here
    # opens the microphone or can show a permission prompt.
    add_executable(uml_virtio_sound_microphone_tests microphone_tests.cpp)
    target_include_directories(
        uml_virtio_sound_microphone_tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
    )
    target_link_libraries(uml_virtio_sound_microphone_tests PRIVATE UML::AudioDevice)
    uml_add_unit_test(NAME virtio-sound-microphone
        COMMAND uml_virtio_sound_microphone_tests LABELS audio
    )

    # The microphone's relay from the sink node to the ring on the real
    # converter, over blocks the test makes: no engine, session or microphone
    # is opened.
    add_executable(uml_virtio_sound_microphone_relay_tests microphone_relay_tests.mm)
    target_include_directories(
        uml_virtio_sound_microphone_relay_tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
    )
    target_link_libraries(uml_virtio_sound_microphone_relay_tests PRIVATE UML::AudioDevice)
    uml_add_unit_test(NAME virtio-sound-microphone-relay
        COMMAND uml_virtio_sound_microphone_relay_tests LABELS audio
    )

    # The microphone's input tap on the real converter, over buffers the test
    # makes: no engine, session or microphone is opened.
    add_executable(uml_virtio_sound_microphone_tap_tests microphone_tap_tests.mm)
    target_include_directories(
        uml_virtio_sound_microphone_tap_tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
    )
    target_link_libraries(uml_virtio_sound_microphone_tap_tests PRIVATE UML::AudioDevice)
    uml_add_unit_test(NAME virtio-sound-microphone-tap
        COMMAND uml_virtio_sound_microphone_tap_tests LABELS audio
    )
endif()
