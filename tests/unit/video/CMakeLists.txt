# SPDX-License-Identifier: GPL-2.0-or-later
add_executable(uml_virtio_video_tests virtio_video_tests.cpp)
target_link_libraries(uml_virtio_video_tests PRIVATE UML::VideoDevice)
uml_add_unit_test(NAME virtio-video-protocol COMMAND uml_virtio_video_tests LABELS video)

# The decoder behind the real transport, across the ring disable and enable of
# a guest's suspend. The front end it needs is the GPU tests', so their support
# header and the GPU protocol header it includes are on the path.
add_executable(uml_virtio_video_suspend_tests virtio_video_suspend_tests.cpp)
target_include_directories(
    uml_virtio_video_suspend_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/tests/unit/gpu ${PROJECT_SOURCE_DIR}/darwin/device/gpu
)
target_link_libraries(
    uml_virtio_video_suspend_tests
    PRIVATE UML::VideoDevice UML::VhostUserTransport
)
uml_add_unit_test(NAME virtio-video-suspend COMMAND uml_virtio_video_suspend_tests LABELS video)

add_executable(uml_video_encoder_capabilities_tests video_encoder_capabilities_tests.cpp)
target_link_libraries(
    uml_video_encoder_capabilities_tests
    PRIVATE
        uml_video_encoder_test_variant
        UML::VideoDevice
        UML::TestDiscoverySettle
        UML::TestVideoHardwareLock
)
uml_add_unit_test(NAME video-encoder-capabilities COMMAND uml_video_encoder_capabilities_tests LABELS video)

# The end of a process settles the encoder's capability discovery: through the
# exit drain and at a clean stop. The encoder is its unit-test variant, ahead of
# the device library, so no hardware session is opened.
add_executable(uml_video_encoder_discovery_exit_tests encoder_discovery_exit_tests.cpp)
target_include_directories(
    uml_video_encoder_discovery_exit_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/darwin/platform
)
target_link_libraries(
    uml_video_encoder_discovery_exit_tests
    PRIVATE uml_video_encoder_test_variant UML::VideoDevice UML::DeviceGuestEnd
)
uml_add_unit_test(NAME video-encoder-discovery-exit COMMAND uml_video_encoder_discovery_exit_tests LABELS video)

# The end of a process closes the services' open streams through the exit
# drain. The service is the request gate alone, so no hardware session is
# opened.
add_executable(uml_video_streams_exit_tests streams_exit_tests.cpp)
target_link_libraries(
    uml_video_streams_exit_tests
    PRIVATE UML::VideoDevice UML::DeviceGuestEnd UML::VhostUserTransport
)
uml_add_unit_test(NAME video-streams-exit COMMAND uml_video_streams_exit_tests LABELS video)

add_executable(uml_virtio_video_encoder_tests virtio_video_encoder_tests.cpp)
target_link_libraries(
    uml_virtio_video_encoder_tests
    PRIVATE
        uml_video_encoder_test_variant
        UML::VideoDevice
        UML::TestSyntheticEncoder
        UML::TestDiscoverySettle
        UML::TestVideoHardwareLock
)
uml_add_unit_test(NAME virtio-video-encoder-protocol COMMAND uml_virtio_video_encoder_tests LABELS video TIMEOUT 300)

# These two also run the host's own hardware encoder, and the system limits
# hardware encoder sessions across every process, so they take turns with the
# platform encoder tests. They link the encoder's unit-test variant themselves.
# The device library brings the product's encoder in as a dependency, and CMake
# places a library after every library that needs it, so the linker meets the
# variant first and takes each symbol from the first archive that has it. The
# variant's DiscoverySettledAtExit (tests/support/video/discovery_settle.hpp) is
# the only way to end the discovery thread of the process before the process exits.
uml_video_hardware_tests(video-encoder-capabilities virtio-video-encoder-protocol)
