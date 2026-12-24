# SPDX-License-Identifier: GPL-2.0-or-later

function(uml_configure_gpu_component target)
    cmake_parse_arguments(PARSE_ARGV 1 _gpu_component "" "SOFTWARE_RENDERER" "")
    if(NOT DEFINED _gpu_component_SOFTWARE_RENDERER)
        set(_gpu_component_SOFTWARE_RENDERER $<BOOL:${UML_GPU_SOFTWARE_RENDERER}>)
    endif()
    uml_declare_architecture_target(${target} device)
    target_include_directories(
        ${target}
        PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}
            ${PROJECT_SOURCE_DIR}/darwin/device/vhost_user
            ${PROJECT_SOURCE_DIR}/kernel/common/gpu
    )
    # Whether the host GL provider is a CPU rasterizer: the iOS Simulator's,
    # whose Vulkan driver is lavapipe. The product's prefix decides it, so
    # every component of one configuration agrees, except the one software
    # test variant below.
    target_compile_definitions(
        ${target}
        PRIVATE UML_GPU_SOFTWARE_RENDERER=${_gpu_component_SOFTWARE_RENDERER}
    )
    # The header-only figures the device publishes for the runtime to read.
    target_link_libraries(${target} PRIVATE UML::PublishedFigures)
endfunction()

# Keep the renderer, display, protocol device, transport, and in-process
# service as independently owned units. Their dependency direction follows
# the data path and contains no reverse service callbacks.
# Where the system keeps this process's caches; see process_cache_location.hpp.
add_library(uml_gpu_process_cache_location STATIC process_cache_location.cpp)
add_library(UML::GpuProcessCacheLocation ALIAS uml_gpu_process_cache_location)
uml_configure_gpu_component(uml_gpu_process_cache_location)
target_link_libraries(uml_gpu_process_cache_location PRIVATE "-framework CoreFoundation")

# Bounds the process's own Metal shader cache; see metal_shader_cache.hpp.
add_library(uml_gpu_metal_shader_cache STATIC metal_shader_cache.cpp)
add_library(UML::GpuMetalShaderCache ALIAS uml_gpu_metal_shader_cache)
uml_configure_gpu_component(uml_gpu_metal_shader_cache)
target_link_libraries(uml_gpu_metal_shader_cache PRIVATE UML::GpuProcessCacheLocation)

# Places and bounds the process's own Mesa disk shader cache; see
# mesa_shader_cache.hpp.
add_library(uml_gpu_mesa_shader_cache STATIC mesa_shader_cache.cpp)
add_library(UML::GpuMesaShaderCache ALIAS uml_gpu_mesa_shader_cache)
uml_configure_gpu_component(uml_gpu_mesa_shader_cache)
target_link_libraries(uml_gpu_mesa_shader_cache PRIVATE UML::GpuProcessCacheLocation)

# Gives a macOS test launcher an empty Metal shader cache of its own; see
# cold_metal_shader_cache.hpp. No product links it.
if(UML_TARGET_MACOS)
    add_library(uml_gpu_cold_metal_shader_cache STATIC cold_metal_shader_cache.cpp)
    add_library(UML::GpuColdMetalShaderCache ALIAS uml_gpu_cold_metal_shader_cache)
    uml_configure_gpu_component(uml_gpu_cold_metal_shader_cache)
    target_link_libraries(
        uml_gpu_cold_metal_shader_cache
        PRIVATE UML::GpuProcessCacheLocation "-framework CoreFoundation" "-framework Metal"
    )
endif()

add_library(uml_gpu_device_memory_pool STATIC device_memory_pool.cpp)
add_library(UML::GpuDeviceMemoryPool ALIAS uml_gpu_device_memory_pool)
uml_configure_gpu_component(uml_gpu_device_memory_pool)

# Whether the pool's reclaim hook has a free to wait for; see
# freed_memory_watch.hpp.
add_library(uml_gpu_freed_memory_watch STATIC freed_memory_watch.cpp)
add_library(UML::GpuFreedMemoryWatch ALIAS uml_gpu_freed_memory_watch)
uml_configure_gpu_component(uml_gpu_freed_memory_watch)

# What the guest's contexts hold of the host GPU's memory, by process; see
# context_memory_ledger.hpp. The display keeps one for the device and the
# service.
add_library(uml_gpu_context_memory_ledger STATIC context_memory_ledger.cpp)
add_library(UML::GpuContextMemoryLedger ALIAS uml_gpu_context_memory_ledger)
uml_configure_gpu_component(uml_gpu_context_memory_ledger)

# When the guest's graphics memory counts as under pressure, for a guest that
# subscribed to hear of it; see memory_pressure.hpp.
add_library(uml_gpu_memory_pressure STATIC memory_pressure.cpp)
add_library(UML::GpuMemoryPressure ALIAS uml_gpu_memory_pressure)
uml_configure_gpu_component(uml_gpu_memory_pressure)

# Whether a refused Venus allocation waits for the guest's reclaimer; see
# reclaim_wait.hpp. The display keeps one for the device.
add_library(uml_gpu_reclaim_wait STATIC reclaim_wait.cpp)
add_library(UML::GpuReclaimWait ALIAS uml_gpu_reclaim_wait)
uml_configure_gpu_component(uml_gpu_reclaim_wait)

# The one frame a presentation has on the host GPU, and the wait for it at the
# presentation's end; see frame_flight.hpp.
add_library(uml_gpu_frame_flight STATIC frame_flight.cpp)
add_library(UML::GpuFrameFlight ALIAS uml_gpu_frame_flight)
uml_configure_gpu_component(uml_gpu_frame_flight)

# Finds the guest contexts that have gone quiet, for the renderer to trim.
add_library(uml_gpu_context_idle_tracker STATIC context_idle_tracker.cpp)
add_library(UML::GpuContextIdleTracker ALIAS uml_gpu_context_idle_tracker)
uml_configure_gpu_component(uml_gpu_context_idle_tracker)

add_library(uml_gpu_renderer STATIC host_gl_provider.cpp virgl_renderer.cpp)
uml_configure_gpu_component(uml_gpu_renderer)
target_link_libraries(uml_gpu_renderer PUBLIC UML::GpuContextIdleTracker)
target_compile_definitions(uml_gpu_renderer PRIVATE VIRGL_RENDERER_UNSTABLE_APIS)
target_link_libraries(
    uml_gpu_renderer
    PRIVATE
        UML::GpuDeviceMemoryPool
        UML::GpuFreedMemoryWatch
        UML::ThirdPartyVirglrenderer
        UML::HostGpuMemory
)
target_link_libraries(
    uml_gpu_renderer
    PRIVATE
        "-framework CoreFoundation"
        "-framework Foundation"
        "-framework Metal"
        "-framework QuartzCore"
)
add_dependencies(uml_gpu_renderer uml_dependency_prefix_verify)

# Replays a release's recorded pipelines on the renderer's GL display before the
# guest draws them; see pipeline_prewarm.hpp.
add_library(uml_gpu_pipeline_prewarm STATIC pipeline_recording.mm pipeline_prewarm.mm)
add_library(UML::GpuPipelinePrewarm ALIAS uml_gpu_pipeline_prewarm)
uml_configure_gpu_component(uml_gpu_pipeline_prewarm)
target_link_libraries(
    uml_gpu_pipeline_prewarm
    PRIVATE
        uml_gpu_renderer
        UML::ThirdPartyVirglrenderer
        UML::ThirdPartyEpoxy
        "-framework Foundation"
)
if(NOT UML_TARGET_MACOS)
    target_link_libraries(uml_gpu_pipeline_prewarm PRIVATE "-framework UIKit")
endif()
add_dependencies(uml_gpu_pipeline_prewarm uml_dependency_prefix_verify)

# Checks a release's recording on this host: tools/graphics-recording/record.py
# accepts one only when this replays all of it.
if(UML_TARGET_MACOS)
    add_executable(uml-pipeline-replay EXCLUDE_FROM_ALL pipeline_replay_main.cpp)
    uml_configure_gpu_component(uml-pipeline-replay)
    target_link_libraries(uml-pipeline-replay PRIVATE uml_gpu_pipeline_prewarm uml_gpu_renderer)
    set_target_properties(
        uml-pipeline-replay
        PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR}/bin
    )
endif()

# Test support: the renderer of a host that cannot render to the 10-bit and
# half-float formats, for the boot that checks a guest then offers neither.
# virgl_renderer.cpp is compiled again with its capability query renamed to the
# hook beside it; linked as objects, it takes the place of the archive's copy.
# The product launchers link uml_gpu_renderer alone.
if(
    UML_TARGET_MACOS
    AND (UML_BUILD_UNIT_TESTS OR UML_BUILD_INTEGRATION_TESTS OR UML_ANDROID_WIDE_RENDER_TARGETS_RELEASE)
)
    add_library(uml_gpu_withheld_render_caps_test OBJECT withheld_render_caps_test.cpp)
    uml_configure_gpu_component(uml_gpu_withheld_render_caps_test)
    target_link_libraries(uml_gpu_withheld_render_caps_test PUBLIC UML::ThirdPartyVirglrenderer)
    add_dependencies(uml_gpu_withheld_render_caps_test uml_dependency_prefix_verify)

    add_library(uml_gpu_renderer_withheld_caps_test OBJECT virgl_renderer.cpp)
    uml_configure_gpu_component(uml_gpu_renderer_withheld_caps_test)
    target_compile_definitions(
        uml_gpu_renderer_withheld_caps_test
        PRIVATE
            VIRGL_RENDERER_UNSTABLE_APIS
            virgl_renderer_fill_caps=uml_testing_virgl_renderer_fill_caps
    )
    target_link_libraries(uml_gpu_renderer_withheld_caps_test PUBLIC UML::GpuContextIdleTracker)
    target_link_libraries(
        uml_gpu_renderer_withheld_caps_test
        PRIVATE
            UML::GpuDeviceMemoryPool
            UML::GpuFreedMemoryWatch
            UML::ThirdPartyVirglrenderer
            UML::HostGpuMemory
    )
    add_dependencies(uml_gpu_renderer_withheld_caps_test uml_dependency_prefix_verify)
endif()

set(_uml_gpu_display_sources
    capture_writer.mm
    display_geometry.cpp
    display_resize_notifier.cpp
    display.cpp
    frame_tap.cpp
    metal_presentation.mm
    metal_readback.mm
    metal_scanout_shader.mm
    native_display_common.cpp
    present_pacer.cpp
    scanout_framebuffer.cpp
)
if(UML_TARGET_MACOS)
    list(APPEND _uml_gpu_display_sources native_display.mm offscreen_display.mm vnc_display.cpp)
else()
    list(APPEND _uml_gpu_display_sources native_display_ios.mm)
endif()
add_library(uml_gpu_display STATIC ${_uml_gpu_display_sources})
uml_configure_gpu_component(uml_gpu_display)
target_compile_definitions(
    uml_gpu_display
    PRIVATE
        UML_GPU_HAS_OFFSCREEN=$<BOOL:${UML_TARGET_MACOS}>
        UML_GPU_HAS_VNC=$<BOOL:${UML_TARGET_MACOS}>
        UML_GPU_VNC_STARTUP_TESTING=0
)
target_include_directories(uml_gpu_display PRIVATE ${PROJECT_SOURCE_DIR}/darwin/device/input/vnc)
target_link_libraries(
    uml_gpu_display
    PUBLIC
        UML::Descriptor
        UML::VncInput
        UML::GpuContextMemoryLedger
        UML::GpuFrameFlight
        UML::GpuReclaimWait
)
target_link_libraries(uml_gpu_display PRIVATE UML::GuestTimerMask)
if(UML_TARGET_MACOS)
    target_link_libraries(
        uml_gpu_display
        PRIVATE
            UML::ThirdPartyVncServer
            "-framework Accelerate"
            "-framework AppKit"
            "-framework CoreGraphics"
            "-framework CoreVideo"
            "-framework ImageIO"
            "-framework Metal"
            "-framework MetalKit"
            "-framework QuartzCore"
    )
else()
    target_link_libraries(
        uml_gpu_display
        PRIVATE
            "-framework Accelerate"
            "-framework CoreGraphics"
            "-framework CoreVideo"
            "-framework ImageIO"
            "-framework Metal"
            "-framework MetalKit"
            "-framework QuartzCore"
            "-framework UIKit"
    )
endif()
add_dependencies(uml_gpu_display uml_dependency_prefix_verify)

if(UML_BUILD_UNIT_TESTS AND UML_TARGET_MACOS)
    # The VNC display with its testing accessors, for the VNC lifetime tests.
    add_library(
        uml_gpu_display_test_variant
        STATIC
        capture_writer.mm
        display_geometry.cpp
        frame_tap.cpp
        metal_presentation.mm
        metal_readback.mm
        metal_scanout_shader.mm
        scanout_framebuffer.cpp
        vnc_display.cpp
    )
    uml_configure_gpu_component(uml_gpu_display_test_variant)
    target_compile_definitions(uml_gpu_display_test_variant PUBLIC UML_GPU_VNC_STARTUP_TESTING=1)
    target_include_directories(
        uml_gpu_display_test_variant
        PUBLIC ${PROJECT_SOURCE_DIR}/darwin/device/input/vnc
    )
    target_link_libraries(
        uml_gpu_display_test_variant
        PUBLIC UML::VncInput UML::GpuContextMemoryLedger UML::GpuFrameFlight UML::GpuReclaimWait
    )
    target_link_libraries(
        uml_gpu_display_test_variant
        PRIVATE
            UML::ThirdPartyVncServer
            "-framework Accelerate"
            "-framework CoreGraphics"
            "-framework CoreVideo"
            "-framework Foundation"
            "-framework ImageIO"
            "-framework Metal"
            "-framework MetalKit"
            "-framework QuartzCore"
    )
    add_dependencies(uml_gpu_display_test_variant uml_dependency_prefix_verify)
endif()

# The colour blocks the display's EDID carries when it has a wide-colour or HDR
# capability; see edid_colour.hpp.
add_library(uml_gpu_edid_colour STATIC edid_colour.cpp)
add_library(UML::GpuEdidColour ALIAS uml_gpu_edid_colour)
uml_configure_gpu_component(uml_gpu_edid_colour)

# What only the test launcher `uml-darwin-android17-colour-test` adds: the
# display colour it states with `--display-colour=`. No product links it.
add_library(uml_gpu_colour_test_options STATIC colour_test_options.cpp)
add_library(UML::GpuColourTestOptions ALIAS uml_gpu_colour_test_options)
uml_configure_gpu_component(uml_gpu_colour_test_options)

add_library(uml_gpu_protocol_device STATIC virtio_gpu_device.cpp)
uml_configure_gpu_component(uml_gpu_protocol_device)
target_link_libraries(
    uml_gpu_protocol_device
    PUBLIC uml_gpu_renderer uml_gpu_display UML::GpuEdidColour UML::GpuMemoryPressure
)

# The Virtio-GPU device on the vhost-user transport, with its display.
add_library(uml_gpu_vhost_user_device STATIC deferred_fences.cpp gpu_vhost_user_server.cpp)
uml_configure_gpu_component(uml_gpu_vhost_user_device)
target_link_libraries(
    uml_gpu_vhost_user_device
    PUBLIC UML::VhostUserTransport uml_gpu_protocol_device UML::VncInput
)

add_library(uml_gpu_service STATIC in_process_service.cpp)
uml_configure_gpu_component(uml_gpu_service)
target_compile_definitions(uml_gpu_service PRIVATE UML_GPU_STARTUP_TESTING=0)
target_link_libraries(uml_gpu_service PRIVATE uml_gpu_vhost_user_device UML::DeviceGuestEnd)

if(UML_BUILD_UNIT_TESTS)
    # Test variants for the GPU service and device tests. Each recompiles the
    # production sources under a test-only policy; the hooks those policies
    # call are implemented beside the tests.
    add_library(
        uml_gpu_service_test_variant
        STATIC
        deferred_fences.cpp
        gpu_vhost_user_server.cpp
        in_process_service.cpp
    )
    uml_configure_gpu_component(uml_gpu_service_test_variant)
    target_compile_definitions(uml_gpu_service_test_variant PRIVATE UML_GPU_STARTUP_TESTING=1)
    target_link_libraries(
        uml_gpu_service_test_variant
        PUBLIC
            uml_gpu_transport_startup_test_variant
            uml_gpu_protocol_device
            UML::DeviceGuestEnd
            UML::VncInput
    )

    add_library(uml_gpu_service_slow_stop_test_variant STATIC in_process_service.cpp)
    uml_configure_gpu_component(uml_gpu_service_slow_stop_test_variant)
    target_compile_definitions(
        uml_gpu_service_slow_stop_test_variant
        PRIVATE UML_GPU_STARTUP_TESTING=0 UML_GPU_SERVICE_TRANSPORT_TESTING=1
    )
    target_link_libraries(
        uml_gpu_service_slow_stop_test_variant
        PRIVATE uml_gpu_transport_slow_stop_test_variant uml_gpu_protocol_device UML::DeviceGuestEnd
    )

    # The device with its command-atomicity probes, and the fence queue it
    # completes into.
    add_library(
        uml_gpu_protocol_device_test_variant
        STATIC
        deferred_fences.cpp
        virtio_gpu_device.cpp
    )
    uml_configure_gpu_component(uml_gpu_protocol_device_test_variant)
    target_compile_definitions(uml_gpu_protocol_device_test_variant PUBLIC UML_GPU_DEVICE_TESTING=1)
    target_link_libraries(
        uml_gpu_protocol_device_test_variant
        PUBLIC
            UML::GpuEdidColour
            UML::GpuContextMemoryLedger
            UML::GpuMemoryPressure
            UML::GpuReclaimWait
    )
    target_link_libraries(uml_gpu_protocol_device_test_variant PRIVATE UML::PublishedFigures)

    # The same device as the iOS Simulator compiles it, on a CPU renderer.
    # Only uml_gpu_device_software_variant_tests links it.
    add_library(
        uml_gpu_protocol_device_software_test_variant
        STATIC
        deferred_fences.cpp
        virtio_gpu_device.cpp
    )
    uml_configure_gpu_component(uml_gpu_protocol_device_software_test_variant SOFTWARE_RENDERER 1)
    target_compile_definitions(
        uml_gpu_protocol_device_software_test_variant
        PUBLIC UML_GPU_DEVICE_TESTING=1
    )
    target_link_libraries(
        uml_gpu_protocol_device_software_test_variant
        PUBLIC
            UML::GpuEdidColour
            UML::GpuContextMemoryLedger
            UML::GpuMemoryPressure
            UML::GpuReclaimWait
    )
    target_link_libraries(
        uml_gpu_protocol_device_software_test_variant
        PRIVATE UML::PublishedFigures
    )

    # The Virtio-GPU backend on the vhost-user transport with the device
    # running on a renderer the test provides, for the tests of what the
    # transport and the device do together while a command is on the host.
    add_library(
        uml_gpu_server_device_test_variant
        STATIC
        deferred_fences.cpp
        gpu_vhost_user_server.cpp
        virtio_gpu_device.cpp
    )
    uml_configure_gpu_component(uml_gpu_server_device_test_variant)
    target_compile_definitions(uml_gpu_server_device_test_variant PUBLIC UML_GPU_DEVICE_TESTING=1)
    target_link_libraries(
        uml_gpu_server_device_test_variant
        PUBLIC
            UML::GpuContextIdleTracker
            UML::GpuEdidColour
            UML::GpuContextMemoryLedger
            UML::GpuMemoryPressure
            UML::GpuReclaimWait
            UML::VhostUserTransport
            UML::VncInput
            uml_gpu_display
    )
    target_link_libraries(uml_gpu_server_device_test_variant PRIVATE UML::PublishedFigures)
endif()

add_library(uml_gpu_device INTERFACE)
add_library(UML::GpuDevice ALIAS uml_gpu_device)
uml_declare_architecture_target(uml_gpu_device device)
target_link_libraries(uml_gpu_device INTERFACE uml_gpu_service)
