# SPDX-License-Identifier: GPL-2.0-or-later

# Kernarium's runtime is an iOS framework, but its console input, the file
# handling of the automation boot payload, the key wake policy and the
# automation launch's ADB authorization decision are plain POSIX and C++ and
# are exercised here on the host.
add_executable(uml_kernarium_console_input_tests console_input_tests.cpp)
target_include_directories(
    uml_kernarium_console_input_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/Kernarium/Runtime
)
uml_add_unit_test(NAME kernarium-console-input
    COMMAND uml_kernarium_console_input_tests
    LABELS kernarium
)

add_executable(uml_kernarium_console_output_tests console_output_tests.cpp)
target_include_directories(
    uml_kernarium_console_output_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/Kernarium/Runtime
)
uml_add_unit_test(NAME kernarium-console-output
    COMMAND uml_kernarium_console_output_tests
    LABELS kernarium
)

add_executable(uml_kernarium_payload_file_tests payload_file_tests.cpp)
target_include_directories(
    uml_kernarium_payload_file_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/Kernarium/Runtime
)
uml_add_unit_test(NAME kernarium-payload-file
    COMMAND uml_kernarium_payload_file_tests
    LABELS kernarium
)

# Which key events wake a guest that suspended itself (a touch never does).
add_executable(uml_kernarium_key_wake_tests key_wake_tests.cpp)
target_include_directories(
    uml_kernarium_key_wake_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/Kernarium/Runtime
)
uml_add_unit_test(NAME kernarium-key-wake
    COMMAND uml_kernarium_key_wake_tests
    LABELS kernarium
)

# The raise of the vCPU carriers' quality of service while a sound plays behind
# the screen: which threads it takes, that the system reads it back, and that
# nothing is left held by an end, a restart or a destroyed raise.
add_executable(uml_kernarium_vcpu_qos_tests vcpu_qos_tests.cpp)
target_include_directories(
    uml_kernarium_vcpu_qos_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/Kernarium/Runtime ${PROJECT_SOURCE_DIR}/darwin
)
target_link_libraries(uml_kernarium_vcpu_qos_tests PRIVATE UML::DeviceGuestEnd)
uml_add_unit_test(NAME kernarium-vcpu-qos
    COMMAND uml_kernarium_vcpu_qos_tests
    LABELS kernarium
)

# Which engine a boot request starts from: an application that states its
# engine owns the choice, and the environment's selection is the fallback of a
# request that states none.
add_executable(uml_kernarium_engine_tests engine_tests.cpp)
target_include_directories(
    uml_kernarium_engine_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/Kernarium/Runtime
)
uml_add_unit_test(NAME kernarium-engine
    COMMAND uml_kernarium_engine_tests
    LABELS kernarium
)

# The run loop of a launch that boots a restarting guest again, with a
# recording machine in place of the guest.
add_executable(uml_kernarium_restart_loop_tests restart_loop_tests.cpp)
target_include_directories(
    uml_kernarium_restart_loop_tests
    PRIVATE
        ${PROJECT_SOURCE_DIR}/Kernarium/Runtime
        ${PROJECT_SOURCE_DIR}/darwin/api/include
        ${PROJECT_SOURCE_DIR}/darwin/emulator/src
)
uml_add_unit_test(NAME kernarium-restart-loop
    COMMAND uml_kernarium_restart_loop_tests
    LABELS kernarium
)

# Which result a run whose Android disks or boot could not be prepared gives.
if(TARGET UML::AndroidBoot)
    add_executable(uml_kernarium_start_failure_tests start_failure_tests.cpp)
    target_include_directories(
        uml_kernarium_start_failure_tests
        PRIVATE
            ${PROJECT_SOURCE_DIR}/Kernarium/Runtime
            ${PROJECT_SOURCE_DIR}/darwin/api/include
            ${PROJECT_SOURCE_DIR}/darwin/device
    )
    target_link_libraries(uml_kernarium_start_failure_tests PRIVATE UML::AndroidBoot)
    uml_add_unit_test(NAME kernarium-start-failure
        COMMAND uml_kernarium_start_failure_tests
        LABELS kernarium
    )

    # The same results from the runtime's preparation of the disks and camera
    # budget, on the release the block tests assemble.
    add_executable(uml_kernarium_android_preparation_tests android_preparation_tests.cpp)
    target_include_directories(
        uml_kernarium_android_preparation_tests
        PRIVATE
            ${PROJECT_SOURCE_DIR}/Kernarium/Runtime
            ${PROJECT_SOURCE_DIR}/darwin
            ${PROJECT_SOURCE_DIR}/darwin/api/include
            ${PROJECT_SOURCE_DIR}/darwin/device
    )
    target_link_libraries(uml_kernarium_android_preparation_tests PRIVATE UML::AndroidBoot)
    add_dependencies(uml_kernarium_android_preparation_tests uml_android_release_fixture)
    uml_add_unit_test(NAME kernarium-android-preparation
        COMMAND
            uml_kernarium_android_preparation_tests
            ${PROJECT_BINARY_DIR}/tests/unit/block/android-release-fixture
        LABELS kernarium
    )
endif()

# The application's hold of the guest's GPU requests as the runtime runs it, over
# the real request gate, camera control and run loop: the camera's wait within
# what the edge leaves, the edge's bound meeting the hold that waits, and a
# guest that restarts while the hold is pending.
if(TARGET UML::CameraDevice)
    add_executable(uml_kernarium_gpu_hold_tests gpu_hold_tests.cpp)
    target_include_directories(
        uml_kernarium_gpu_hold_tests
        PRIVATE
            ${PROJECT_SOURCE_DIR}/Kernarium/Runtime
            ${PROJECT_SOURCE_DIR}/darwin/api/include
            ${PROJECT_SOURCE_DIR}/darwin/device
            ${PROJECT_SOURCE_DIR}/darwin/emulator/src
    )
    target_link_libraries(uml_kernarium_gpu_hold_tests PRIVATE UML::CameraDevice)
    uml_add_unit_test(NAME kernarium-gpu-hold
        COMMAND uml_kernarium_gpu_hold_tests
        LABELS "kernarium;camera"
    )
endif()

# How a Simulator launch asks for the null audio output, so that a test run
# makes no sound on the Mac that hosts it.
add_executable(uml_kernarium_audio_output_tests audio_output_tests.cpp)
target_include_directories(
    uml_kernarium_audio_output_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/Kernarium/Runtime
)
uml_add_unit_test(NAME kernarium-audio-output
    COMMAND uml_kernarium_audio_output_tests
    LABELS kernarium
)

add_executable(uml_kernarium_adb_authorization_tests adb_authorization_tests.cpp)
target_include_directories(
    uml_kernarium_adb_authorization_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/Kernarium/Runtime
)
uml_add_unit_test(NAME kernarium-adb-authorization
    COMMAND uml_kernarium_adb_authorization_tests
    LABELS kernarium
)

add_executable(uml_kernarium_port_forward_gate_tests port_forward_gate_tests.cpp)
target_include_directories(
    uml_kernarium_port_forward_gate_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/Kernarium/Runtime
)
uml_add_unit_test(NAME kernarium-port-forward-gate
    COMMAND uml_kernarium_port_forward_gate_tests
    LABELS kernarium
)

# The kernel arguments that carry an Android guest's adb key and the request
# that adbd not listen on TCP, and the limit on the whole kernel command line.
add_executable(uml_kernarium_adb_channel_tests adb_channel_tests.cpp)
target_include_directories(
    uml_kernarium_adb_channel_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/Kernarium/Runtime
)
uml_add_unit_test(NAME kernarium-adb-channel
    COMMAND uml_kernarium_adb_channel_tests
    LABELS kernarium
)

# The host's time zone an Android guest is given, and which names the runtime
# lets onto the kernel command line.
add_executable(uml_kernarium_guest_time_zone_tests guest_time_zone_tests.cpp)
target_include_directories(
    uml_kernarium_guest_time_zone_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/Kernarium/Runtime
)
uml_add_unit_test(NAME kernarium-guest-time-zone
    COMMAND uml_kernarium_guest_time_zone_tests
    LABELS kernarium
)

# The features of the host an Android guest is told at boot: the table of bits
# and the kernel arguments they become, and the launcher prefixes it adds. The
# orientation row is checked against the property the guest's motion sub-HAL
# reads.
add_executable(uml_kernarium_host_features_tests host_features_tests.cpp)
target_include_directories(
    uml_kernarium_host_features_tests
    PRIVATE
        ${PROJECT_SOURCE_DIR}/Kernarium/Runtime
        ${PROJECT_SOURCE_DIR}/android/lineage-24/overlay/sensors
)
target_link_libraries(uml_kernarium_host_features_tests PRIVATE UML::AndroidBoot)
uml_add_unit_test(NAME kernarium-host-features
    COMMAND uml_kernarium_host_features_tests
    LABELS kernarium
)

# Whether an Android launch states its release to the emulator, which the
# ahead-of-time component needs: the boot request's word that keeps it out, and
# the argument the runtime then gives (or does not give) the emulator.
add_executable(uml_kernarium_aot_release_tests aot_release_tests.cpp)
target_link_libraries(uml_kernarium_aot_release_tests PRIVATE UML::Emulator)
target_include_directories(
    uml_kernarium_aot_release_tests
    PRIVATE
        ${PROJECT_SOURCE_DIR}/Kernarium/Runtime
        ${PROJECT_SOURCE_DIR}/darwin
        ${PROJECT_SOURCE_DIR}/darwin/device
        ${PROJECT_SOURCE_DIR}/darwin/emulator/src
)
uml_add_unit_test(NAME kernarium-aot-release
    COMMAND uml_kernarium_aot_release_tests
    LABELS kernarium
)

# Whether an Android launch asks for the root boot, the release's Magisk-patched
# ramdisk: the boot request's word, which older requests never state.
add_executable(uml_kernarium_android_root_tests android_root_tests.cpp)
target_include_directories(
    uml_kernarium_android_root_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/Kernarium/Runtime ${PROJECT_SOURCE_DIR}/darwin/device
)
target_link_libraries(uml_kernarium_android_root_tests PRIVATE UML::AndroidBoot)
uml_add_unit_test(NAME kernarium-android-root
    COMMAND uml_kernarium_android_root_tests
    LABELS kernarium
)

# The guest-frame capture (runtime API 66): what the entry refuses, how a
# display's result becomes the application's callback, once and never on the
# calling thread, that the entry waits for nothing the source waits for, and
# the failure of a capture nothing completes.
add_executable(uml_kernarium_capture_tests capture_tests.cpp)
target_include_directories(
    uml_kernarium_capture_tests
    PRIVATE
        ${PROJECT_SOURCE_DIR}/Kernarium/Runtime
        ${PROJECT_SOURCE_DIR}/darwin/device
        ${PROJECT_SOURCE_DIR}/darwin/device/vhost_user
)
uml_add_unit_test(NAME kernarium-capture
    COMMAND uml_kernarium_capture_tests
    LABELS kernarium
)

# The guest's stylus (runtime API 58): whether a boot request asks for the
# device, and how a caller's sample becomes the encoder's and the guest's report.
add_executable(uml_kernarium_stylus_tests stylus_tests.cpp)
target_include_directories(
    uml_kernarium_stylus_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/Kernarium/Runtime ${PROJECT_SOURCE_DIR}/darwin/device
)
target_link_libraries(uml_kernarium_stylus_tests PRIVATE UML::VirtioInput)
uml_add_unit_test(NAME kernarium-stylus
    COMMAND uml_kernarium_stylus_tests
    LABELS kernarium
)

# The shape of the screen's edges an Android guest is told at boot: the boot
# form's grammar, size and length against the golden vectors that the host's and
# the guest helper's own tests read too (the fixture's path is the test's
# argument, so the file has one copy), the argument and its prefix, the boot
# request's field and the value the application keeps for the boots after the
# first.
add_executable(uml_kernarium_display_edges_tests display_edges_tests.cpp)
target_include_directories(
    uml_kernarium_display_edges_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/Kernarium/Runtime ${PROJECT_SOURCE_DIR}/darwin/device
)
uml_add_unit_test(NAME kernarium-display-edges
    COMMAND uml_kernarium_display_edges_tests
        ${PROJECT_SOURCE_DIR}/tests/unit/andarium/fixtures/edges-golden.txt
    LABELS kernarium
)

# The language an Android guest's Setup Wizard starts in: the tag's form and
# length against the golden tags that Andarium's mapping and the guest script's
# own test read too (the fixture's path is the test's argument, so the file has
# one copy), the argument and its prefix, and the boot request's field.
add_executable(uml_kernarium_guest_language_tests guest_language_tests.cpp)
target_include_directories(
    uml_kernarium_guest_language_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/Kernarium/Runtime ${PROJECT_SOURCE_DIR}/darwin/device
)
uml_add_unit_test(NAME kernarium-guest-language
    COMMAND uml_kernarium_guest_language_tests
        ${PROJECT_SOURCE_DIR}/tests/unit/andarium/fixtures/language-tags.txt
    LABELS kernarium
)

# The folder and key an x86-64 JIT run keeps its translations with across app
# starts (runtime API 72): what a request states, what is dropped, and the
# descriptor the emulator reads the key from.
add_executable(uml_kernarium_translations_tests translations_tests.cpp)
target_include_directories(
    uml_kernarium_translations_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/Kernarium/Runtime ${PROJECT_SOURCE_DIR}/darwin
)
uml_add_unit_test(NAME kernarium-translations
    COMMAND uml_kernarium_translations_tests
    LABELS kernarium
)

# The installation identity an Android guest is given: the boot request's
# statements and the file beside the data disk.
add_executable(uml_kernarium_identity_tests identity_tests.cpp)
target_include_directories(
    uml_kernarium_identity_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/Kernarium/Runtime ${PROJECT_SOURCE_DIR}/darwin/device
)
target_link_libraries(uml_kernarium_identity_tests PRIVATE UML::AndroidBoot)
uml_add_unit_test(NAME kernarium-identity
    COMMAND uml_kernarium_identity_tests
    LABELS kernarium
)

# How a statistics reading is composed from the emulator's and the display's
# figures, and when the guest's memory may be asked for.
add_executable(uml_kernarium_statistics_tests statistics_tests.cpp)
target_include_directories(
    uml_kernarium_statistics_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/Kernarium/Runtime ${PROJECT_SOURCE_DIR}/darwin/api/include
)
uml_add_unit_test(NAME kernarium-statistics
    COMMAND uml_kernarium_statistics_tests
    LABELS kernarium
)

# How the application's location fix becomes the GNSS device's.
add_executable(uml_kernarium_location_fix_tests location_fix_tests.cpp)
target_include_directories(
    uml_kernarium_location_fix_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/Kernarium/Runtime ${PROJECT_SOURCE_DIR}/darwin/device
)
uml_add_unit_test(NAME kernarium-location-fix
    COMMAND uml_kernarium_location_fix_tests
    LABELS kernarium
)

# How the host's response to the system's memory pressure reaches the
# application: the runtime's words for a report and the one receiver of them.
add_executable(uml_kernarium_memory_pressure_tests memory_pressure_tests.cpp)
target_include_directories(
    uml_kernarium_memory_pressure_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/Kernarium/Runtime ${PROJECT_SOURCE_DIR}/darwin
)
uml_add_unit_test(NAME kernarium-memory-pressure
    COMMAND uml_kernarium_memory_pressure_tests
    LABELS kernarium
)

# What the application's loader does with the reports: delivery on the main queue
# in order, one queued block per report that a replaced handler does not cancel,
# a report forwarded after exit() has destroyed ordinary statics, which
# runtime tables the loader takes, the audio activity events and the background
# mode, and the settling calls' plumbing. The
# loader's forwarders and its table check
# are file-local, so the test compiles the loader's source in one unit with the
# test's head and tail.
set(_loader_memory_pressure_source
    ${CMAKE_CURRENT_BINARY_DIR}/loader_memory_pressure_tests_generated.mm
)
set(_loader_memory_pressure_parts
    ${CMAKE_CURRENT_SOURCE_DIR}/loader_memory_pressure_head.mm
    ${PROJECT_SOURCE_DIR}/GuestHost/Sources/KernariumRuntimeLoader.mm
    ${CMAKE_CURRENT_SOURCE_DIR}/loader_memory_pressure_tests.mm
)
add_custom_command(
    OUTPUT ${_loader_memory_pressure_source}
    COMMAND
        ${CMAKE_COMMAND} -DOUTPUT=${_loader_memory_pressure_source}
        "-DINPUTS=${_loader_memory_pressure_parts}" -P
        ${PROJECT_SOURCE_DIR}/cmake/concatenate_sources.cmake
    DEPENDS ${_loader_memory_pressure_parts} ${PROJECT_SOURCE_DIR}/cmake/concatenate_sources.cmake
    VERBATIM
)
add_executable(uml_kernarium_loader_memory_pressure_tests ${_loader_memory_pressure_source})
target_include_directories(
    uml_kernarium_loader_memory_pressure_tests
    PRIVATE
        ${PROJECT_SOURCE_DIR}/GuestHost/Sources
        ${PROJECT_SOURCE_DIR}/Kernarium/Runtime
        ${PROJECT_SOURCE_DIR}/darwin
        ${PROJECT_SOURCE_DIR}/darwin/api/include
)
target_link_libraries(
    uml_kernarium_loader_memory_pressure_tests
    PRIVATE "-framework Foundation" "-framework MetalKit"
)
uml_add_unit_test(NAME kernarium-loader-memory-pressure
    COMMAND uml_kernarium_loader_memory_pressure_tests
    TIMEOUT 60
    LABELS kernarium
)
uml_add_unit_test(NAME kernarium-loader-memory-pressure-exit
    COMMAND uml_kernarium_loader_memory_pressure_tests --exit
    TIMEOUT 60
    LABELS kernarium
)
uml_add_unit_test(NAME kernarium-loader-audio-activity
    COMMAND uml_kernarium_loader_memory_pressure_tests --audio
    TIMEOUT 60
    LABELS kernarium
)
uml_add_unit_test(NAME kernarium-loader-publish
    COMMAND uml_kernarium_loader_memory_pressure_tests --publish
    TIMEOUT 60
    LABELS kernarium
)
uml_add_unit_test(NAME kernarium-loader-console
    COMMAND uml_kernarium_loader_memory_pressure_tests --console
    TIMEOUT 60
    LABELS kernarium
)

add_executable(uml_kernarium_console_output_relay_tests console_output_relay_tests.mm)
target_include_directories(
    uml_kernarium_console_output_relay_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/GuestHost/Sources ${PROJECT_SOURCE_DIR}/darwin/api/include
)
target_link_libraries(
    uml_kernarium_console_output_relay_tests
    PRIVATE "-framework Foundation" "-framework MetalKit"
)
uml_add_unit_test(NAME kernarium-console-output-relay
    COMMAND uml_kernarium_console_output_relay_tests
    TIMEOUT 60
    LABELS kernarium
)

# The two runtimes the loader refuses once it has opened them.
add_library(uml_kernarium_loader_stub_no_entry MODULE loader_runtime_stub.cpp)
add_library(uml_kernarium_loader_stub_no_table MODULE loader_runtime_stub.cpp)
target_compile_definitions(uml_kernarium_loader_stub_no_table PRIVATE KERNARIUM_STUB_ENTRY)
# Without the test support every test target links: its initializers need the
# program's own, and these are dynamic libraries the program opens.
set_target_properties(
    uml_kernarium_loader_stub_no_entry
    uml_kernarium_loader_stub_no_table
    PROPERTIES LINK_LIBRARIES ""
)
add_dependencies(
    uml_kernarium_loader_memory_pressure_tests
    uml_kernarium_loader_stub_no_entry
    uml_kernarium_loader_stub_no_table
)
uml_add_unit_test(NAME kernarium-loader-load-failure
    COMMAND
        uml_kernarium_loader_memory_pressure_tests --load
        $<TARGET_FILE:uml_kernarium_loader_stub_no_entry>
        $<TARGET_FILE:uml_kernarium_loader_stub_no_table>
    TIMEOUT 60
    LABELS kernarium
)

uml_add_unit_test(NAME kernarium-loader-api-table
    COMMAND uml_kernarium_loader_memory_pressure_tests --table
    TIMEOUT 60
    LABELS kernarium
)
# The calls that write the guest's storage back: the runtime's report envelope
# and the handle a sync pins (KernariumSettle.hpp, which the runtime compiles),
# and what the loader forwards of them, with a runtime and without.
uml_add_unit_test(NAME kernarium-settle-plumbing
    COMMAND uml_kernarium_loader_memory_pressure_tests --settle
    TIMEOUT 60
    LABELS kernarium
)

# What an Android guest is told about the host's cameras: the camera fields of
# the boot request, the layout composed from the host's cameras, the lens cover,
# and the camera state and rotation the application and the device exchange.
add_executable(uml_kernarium_camera_tests camera_tests.cpp)
target_include_directories(
    uml_kernarium_camera_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/Kernarium/Runtime ${PROJECT_SOURCE_DIR}/darwin/device
)
target_link_libraries(uml_kernarium_camera_tests PRIVATE UML::CameraSource)
uml_add_unit_test(NAME kernarium-camera
    COMMAND uml_kernarium_camera_tests
    LABELS "kernarium;camera"
)

# The three shapes of a boot request and the reading of the image boot: which
# fields fill in which shape, every wrong combination and its message, the
# paths, init and capacity the request may state, and the kernel arguments of
# the guest's three disks.
add_executable(uml_kernarium_image_boot_tests image_boot_tests.cpp)
target_include_directories(
    uml_kernarium_image_boot_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/Kernarium/Runtime ${PROJECT_SOURCE_DIR}/darwin/device
)
target_link_libraries(
    uml_kernarium_image_boot_tests
    PRIVATE UML::ApiContract UML::ImageBoot "-framework CoreFoundation"
)
uml_add_unit_test(NAME kernarium-image-boot
    COMMAND uml_kernarium_image_boot_tests
    LABELS kernarium
)

add_executable(uml_kernarium_restart_endpoint_tests restart_endpoint_tests.cpp)
target_include_directories(
    uml_kernarium_restart_endpoint_tests
    PRIVATE
        ${PROJECT_SOURCE_DIR}/Kernarium/Runtime
        ${PROJECT_SOURCE_DIR}/darwin
        ${PROJECT_SOURCE_DIR}/darwin/runtime
        ${PROJECT_SOURCE_DIR}/tests/unit/emulator
)
target_link_libraries(
    uml_kernarium_restart_endpoint_tests
    PRIVATE UML::ConsoleDevice UML::MemorySharedBacking uml_emulator_test_variant
)
uml_add_unit_test(NAME kernarium-restart-endpoints
    COMMAND uml_kernarium_restart_endpoint_tests
    LABELS kernarium
)
