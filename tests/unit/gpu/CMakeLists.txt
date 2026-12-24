# SPDX-License-Identifier: GPL-2.0-or-later

cmake_path(GET CMAKE_CURRENT_BINARY_DIR PARENT_PATH _uml_unit_binary_directory)

include("${CMAKE_CURRENT_LIST_DIR}/../UnitTestDispatcher.cmake")

find_package(Threads REQUIRED)
set(_uml_gpu_device_directory ${PROJECT_SOURCE_DIR}/darwin/device/gpu)
set(_uml_host_gl_libraries uml_gpu_renderer UML::ThirdPartyVirglrenderer UML::ThirdPartyEpoxy)

# Every GPU unit test process places Metal's shader cache in its scratch
# directory instead of opening the host's shared one.
add_library(uml_gpu_test_metal_shader_cache OBJECT metal_shader_cache_isolation.cpp)
target_link_libraries(uml_gpu_test_metal_shader_cache PUBLIC "-framework CoreFoundation")

# uml_add_gpu_unit_test(<test> <target> <source>... [LIBRARIES <library>...]
#     [INCLUDES <directory>...] [VULKAN] [UNIT_DIRECTORY] [TIMEOUT <seconds>]
#      [DISPATCH])
#
# Builds <target> from the sources and registers it as the unit test <test>,
# labelled gpu, and vulkan for VULKAN. UNIT_DIRECTORY runs it in the unit-test
# binary directory. DISPATCH adds a single source to an existing runner.
# Every target takes its own Metal shader cache. The unit-gpu
# test preset selects every test named gpu-*, so <test> must be.
function(uml_add_gpu_unit_test TEST TARGET)
    cmake_parse_arguments(
        PARSE_ARGV 2
        _gpu_test
        "VULKAN;UNIT_DIRECTORY;DISPATCH"
        "TIMEOUT"
        "LIBRARIES;INCLUDES"
    )
    if(_gpu_test_KEYWORDS_MISSING_VALUES)
        message(FATAL_ERROR "${TEST}: missing values for ${_gpu_test_KEYWORDS_MISSING_VALUES}")
    endif()
    if(NOT "${TEST}" MATCHES "^gpu-")
        message(
            FATAL_ERROR
            "${TEST}: a GPU unit test is named gpu-*, which is how the "
            "unit-gpu test preset selects it"
        )
    endif()
    set(_args)
    if(_gpu_test_DISPATCH)
        if(DEFINED _gpu_test_LIBRARIES OR DEFINED _gpu_test_INCLUDES)
            message(FATAL_ERROR "${TEST}: DISPATCH uses the runner's LIBRARIES and INCLUDES")
        endif()
        list(LENGTH _gpu_test_UNPARSED_ARGUMENTS _source_count)
        if(NOT _source_count EQUAL 1)
            message(FATAL_ERROR "${TEST}: DISPATCH requires exactly one source")
        endif()
        uml_add_unit_dispatch_case(${TARGET} ${TEST}
            "${_gpu_test_UNPARSED_ARGUMENTS}"
        )
        set(_args ${TEST})
    else()
        add_executable(${TARGET} ${_gpu_test_UNPARSED_ARGUMENTS})
        target_link_libraries(
            ${TARGET}
            PRIVATE ${_gpu_test_LIBRARIES} uml_gpu_test_metal_shader_cache
        )
        if(_gpu_test_INCLUDES)
            target_include_directories(${TARGET} PRIVATE ${_gpu_test_INCLUDES})
        endif()
    endif()
    set(_options LABELS gpu)
    if(_gpu_test_VULKAN)
        list(APPEND _options vulkan)
    endif()
    if(_gpu_test_UNIT_DIRECTORY)
        list(APPEND _options WORKING_DIRECTORY "${_uml_unit_binary_directory}")
    endif()
    if(_gpu_test_TIMEOUT)
        list(APPEND _options TIMEOUT ${_gpu_test_TIMEOUT})
    endif()
    uml_add_unit_test(NAME ${TEST} COMMAND ${TARGET} ${_args} ${_options})
endfunction()

# The renderer trims a guest context once it has been quiet for a while; the
# tracker that decides when needs no GPU device, only the GPU component.
if(TARGET uml_gpu_context_idle_tracker)
    uml_add_gpu_unit_test(
        gpu-context-idle-tracker
        uml_gpu_context_idle_tracker_tests
        context_idle_tracker_tests.cpp
        LIBRARIES UML::GpuContextIdleTracker Threads::Threads
    )
endif()

# The one frame a presentation has on the host GPU, and the wait for it at the
# presentation's end: the flight needs no GPU device either.
if(TARGET uml_gpu_frame_flight)
    uml_add_gpu_unit_test(
        gpu-frame-flight
        uml_gpu_frame_flight_tests
        frame_flight_tests.cpp
        LIBRARIES UML::GpuFrameFlight Threads::Threads
    )
endif()

# Whose bytes the budget's bytes are: the ledger needs no GPU device either.
if(TARGET uml_gpu_context_memory_ledger)
    uml_add_gpu_unit_test(
        gpu-context-memory-ledger
        uml_gpu_context_memory_ledger_tests
        context_memory_ledger_tests.cpp
        LIBRARIES UML::GpuContextMemoryLedger Threads::Threads
    )
endif()

# When the guest is told its graphics memory is under pressure: the evaluator
# needs no GPU device either.
if(TARGET uml_gpu_memory_pressure)
    uml_add_gpu_unit_test(
        gpu-memory-pressure
        uml_gpu_memory_pressure_tests
        memory_pressure_tests.cpp
        LIBRARIES UML::GpuMemoryPressure
    )
endif()

# Whether a refused Venus allocation waits for the guest's reclaimer: the
# policy needs no GPU device either.
if(TARGET uml_gpu_reclaim_wait)
    uml_add_gpu_unit_test(
        gpu-reclaim-wait
        uml_gpu_reclaim_wait_tests
        reclaim_wait_tests.cpp
        LIBRARIES UML::GpuReclaimWait Threads::Threads
    )
endif()

uml_add_gpu_unit_test(
    gpu-metal-submit-timing-collector
    uml_gpu_metal_submit_timing_tests
    metal_submit_timing_tests.cpp
    LIBRARIES Threads::Threads
    VULKAN
)

# The emulator bounds its own Metal shader cache by its index; the test needs
# no Metal device.
if(TARGET uml_gpu_metal_shader_cache)
    add_executable(uml_gpu_metal_shader_cache_tests metal_shader_cache_tests.cpp)
    target_link_libraries(uml_gpu_metal_shader_cache_tests PRIVATE UML::GpuMetalShaderCache)
    uml_add_unit_test(NAME gpu-metal-shader-cache
        COMMAND uml_gpu_metal_shader_cache_tests
        LABELS gpu
    )
endif()

# A test launcher's empty Metal shader cache, without a Metal device.
if(TARGET uml_gpu_cold_metal_shader_cache)
    add_executable(uml_gpu_cold_metal_shader_cache_tests cold_metal_shader_cache_tests.cpp)
    target_link_libraries(
        uml_gpu_cold_metal_shader_cache_tests
        PRIVATE UML::GpuColdMetalShaderCache
    )
    uml_add_unit_test(NAME gpu-cold-metal-shader-cache
        COMMAND uml_gpu_cold_metal_shader_cache_tests
        LABELS gpu
    )
endif()

# The emulator places and bounds Mesa's disk shader cache through the process
# environment; the test needs no Mesa and no Metal device.
if(TARGET uml_gpu_mesa_shader_cache)
    add_executable(uml_gpu_mesa_shader_cache_tests mesa_shader_cache_tests.cpp)
    target_link_libraries(uml_gpu_mesa_shader_cache_tests PRIVATE UML::GpuMesaShaderCache)
    uml_add_unit_test(NAME gpu-mesa-shader-cache
        COMMAND uml_gpu_mesa_shader_cache_tests
        LABELS gpu
    )
endif()

# The replay of a release's pipeline recording before the guest draws.
if(TARGET uml_gpu_pipeline_prewarm)
    uml_add_gpu_unit_test(
        gpu-pipeline-prewarm
        uml_gpu_pipeline_prewarm_tests
        pipeline_prewarm_tests.cpp
        LIBRARIES UML::GpuPipelinePrewarm ${_uml_host_gl_libraries} Threads::Threads
        INCLUDES ${_uml_gpu_device_directory}
        TIMEOUT 120
    )
endif()

# A reclaim of cached GPU memory and the hold of a backgrounded application.
uml_add_gpu_unit_test(
    gpu-reclaim-gate
    uml_gpu_reclaim_gate_tests
    reclaim_gate_tests.cpp
    LIBRARIES Threads::Threads
    INCLUDES ${_uml_gpu_device_directory}
    TIMEOUT 60
)

# Guest allocations and the host GPU driver's own share one reserving pool.
if(TARGET uml_gpu_device_memory_pool)
    uml_add_gpu_unit_test(
        gpu-device-memory-pool
        uml_gpu_device_memory_pool_tests
        device_memory_pool_tests.cpp
        LIBRARIES UML::GpuDeviceMemoryPool Threads::Threads
        TIMEOUT 60
    )
endif()

# Whether the pool's reclaim hook has a free to wait for.
if(TARGET uml_gpu_freed_memory_watch)
    uml_add_gpu_unit_test(
        gpu-freed-memory-watch
        uml_gpu_freed_memory_watch_tests
        freed_memory_watch_tests.cpp
        LIBRARIES UML::GpuFreedMemoryWatch Threads::Threads
    )
endif()

# The graphics footprint counts host GPU memory that Metal's allocated size
# omits.
uml_add_gpu_unit_test(
    gpu-host-graphics-footprint
    uml_gpu_host_graphics_footprint_tests
    host_graphics_footprint_tests.mm
    LIBRARIES UML::HostGpuMemory "-framework Metal"
    TIMEOUT 60
)
set_tests_properties(gpu-host-graphics-footprint PROPERTIES SKIP_RETURN_CODE 77)

if(TARGET uml_third_party_kosmickrisp)
    uml_add_gpu_unit_test(
        gpu-kosmickrisp-external-image-alias
        uml_gpu_kosmickrisp_external_image_alias_tests
        kosmickrisp_external_image_alias_tests.cpp
        LIBRARIES UML::ThirdPartyKosmicKrisp
        VULKAN
        TIMEOUT 120
    )
    uml_add_gpu_unit_test(
        gpu-kosmickrisp-timestamp-availability
        uml_gpu_kosmickrisp_timestamp_availability_tests
        kosmickrisp_timestamp_availability_tests.cpp
        LIBRARIES UML::ThirdPartyKosmicKrisp
        VULKAN
        TIMEOUT 120
    )

    # A transfer that names an image or buffer with no Metal object, because it
    # was never bound or its bind was refused, is refused by the command, not
    # passed to Metal as nil, which ends the process; a refused bind logs the
    # reason once.
    uml_add_gpu_unit_test(
        gpu-kosmickrisp-unbound-transfers
        uml_gpu_kosmickrisp_unbound_transfer_tests
        kosmickrisp_unbound_transfer_tests.cpp
        LIBRARIES UML::ThirdPartyKosmicKrisp
        VULKAN
        TIMEOUT 120
    )

    # A copy between two images of any types, 1D included, and into the blocks
    # of ASTC at sizes that are no power of two, moves the blocks it names and
    # no others; a copy that reaches outside is refused.
    uml_add_gpu_unit_test(
        gpu-kosmickrisp-image-copies
        uml_gpu_kosmickrisp_image_copy_tests
        kosmickrisp_image_copy_tests.cpp
        LIBRARIES UML::ThirdPartyKosmicKrisp
        VULKAN
        TIMEOUT 120
    )
    # Some copies that Metal does not allow still leave the right bytes on some
    # devices (a row of a buffer longer than the widest texture, samples through
    # a buffer), so Metal's validation layer watches the copies the driver makes.
    uml_add_unit_test(NAME gpu-kosmickrisp-image-copies-validated
        COMMAND uml_gpu_kosmickrisp_image_copy_tests
        LABELS gpu vulkan
    )
    set_tests_properties(
        gpu-kosmickrisp-image-copies-validated
        PROPERTIES ENVIRONMENT "MTL_DEBUG_LAYER=1" TIMEOUT 120
    )

    # A drawable's texture lies in no memory object, and the driver's Metal
    # swapchain draws each present into one.
    uml_add_gpu_unit_test(
        gpu-kosmickrisp-metal-swapchain
        uml_gpu_kosmickrisp_metal_swapchain_tests
        kosmickrisp_metal_swapchain_tests.mm
        LIBRARIES
            UML::ThirdPartyKosmicKrisp
            "-framework Foundation"
            "-framework Metal"
            "-framework QuartzCore"
        VULKAN
        TIMEOUT 120
    )
    set_tests_properties(gpu-kosmickrisp-metal-swapchain PROPERTIES SKIP_RETURN_CODE 77)

    # A vertex or index range bound by address that leaves memory as zink's
    # legal OpenGL bindings do fetches nothing outside it and fails nothing;
    # every other one is refused.
    uml_add_gpu_unit_test(
        gpu-kosmickrisp-vertex-ranges
        uml_gpu_kosmickrisp_vertex_range_tests
        kosmickrisp_vertex_range_tests.cpp
        LIBRARIES UML::ThirdPartyKosmicKrisp
        VULKAN
        TIMEOUT 120
    )
    # A vertex fetch outside a memory object reads zero either way, so Metal's
    # shader validation watches the loads.
    uml_add_unit_test(NAME gpu-kosmickrisp-vertex-ranges-validated
        COMMAND uml_gpu_kosmickrisp_vertex_range_tests
        LABELS gpu vulkan
    )
    set_tests_properties(
        gpu-kosmickrisp-vertex-ranges-validated
        PROPERTIES
            ENVIRONMENT "MTL_SHADER_VALIDATION=1;MTL_SHADER_VALIDATION_REPORT_TO_STDERR=1"
            FAIL_REGULAR_EXPRESSION "Invalid load"
            TIMEOUT 120
    )

    # What a caller of the pipeline binary commands chooses is checked before
    # it is read, copied or dereferenced: the size of an imported key, the
    # size of its data, and which of the three sources a create request
    # names, and what chain a pipeline key request begins with. Each row runs in
    # a process of its own.
    uml_add_gpu_unit_test(
        gpu-kosmickrisp-pipeline-binary-requests
        uml_gpu_kosmickrisp_pipeline_binary_requests_tests
        kosmickrisp_pipeline_binary_requests_tests.cpp
        LIBRARIES UML::ThirdPartyKosmicKrisp
        VULKAN
        TIMEOUT 300
    )

    add_library(uml_gpu_vulkan_draw_test_support STATIC vulkan_draw_test.cpp)
    target_link_libraries(uml_gpu_vulkan_draw_test_support PUBLIC UML::ThirdPartyKosmicKrisp)
    target_include_directories(uml_gpu_vulkan_draw_test_support PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
    uml_add_gpu_unit_test(
        gpu-kosmickrisp-line-multiview
        uml_gpu_kosmickrisp_line_multiview_tests
        kosmickrisp_line_multiview_tests.cpp
        LIBRARIES uml_gpu_vulkan_draw_test_support
        VULKAN
    )

    # The probe writes a JSON report of what KosmicKrisp advertises and what
    # its verifiers measure. Each capability test runs it and checks one
    # capability in the report.
    add_library(uml_gpu_kosmickrisp_capability_probe STATIC kosmickrisp_capability_probe.mm)
    target_compile_definitions(
        uml_gpu_kosmickrisp_capability_probe
        PRIVATE VK_ENABLE_BETA_EXTENSIONS=1
    )
    target_link_libraries(
        uml_gpu_kosmickrisp_capability_probe
        PRIVATE UML::ThirdPartyKosmicKrisp "-framework Foundation"
    )
    add_dependencies(uml_gpu_kosmickrisp_capability_probe uml_dependency_prefix_verify)
    uml_add_unit_dispatcher(uml_gpu_kosmickrisp_capability_tests)
    target_link_libraries(
        uml_gpu_kosmickrisp_capability_tests
        PRIVATE
            uml_gpu_kosmickrisp_capability_probe
            UML::ThirdPartyKosmicKrisp
            uml_gpu_test_metal_shader_cache
    )
    foreach(
        capability
        dynamic_logic_op
        device_address_commands
        graphics_pipeline_library
        legacy_vertex_attribute
        rgb32_texel
        non_seamless_cube
        incremental_present
        unused_attachments
    )
        string(REPLACE "_" "-" test_name "${capability}")
        uml_add_gpu_unit_test(
            gpu-kosmickrisp-${test_name}-capabilities
            uml_gpu_kosmickrisp_capability_tests
            kosmickrisp_${capability}_capability_tests.cpp
            DISPATCH
            VULKAN
        )
    endforeach()

    uml_add_gpu_unit_test(
        gpu-kosmickrisp-legacy-vertex-input-draws
        uml_gpu_kosmickrisp_legacy_vertex_input_draw_tests
        kosmickrisp_legacy_vertex_input_draw_tests.cpp
        LIBRARIES uml_gpu_vulkan_draw_test_support
        VULKAN
    )
    # The same draws with every render pipeline of a dynamic vertex-input
    # variant built again from the parent's NIR, the way one for a render pass
    # with unbound colour attachments is, because the variant freed its MSL.
    uml_add_unit_test(NAME gpu-kosmickrisp-legacy-vertex-input-regenerated-msl
        COMMAND uml_gpu_kosmickrisp_legacy_vertex_input_draw_tests
        LABELS gpu vulkan
    )
    set_property(
        TEST gpu-kosmickrisp-legacy-vertex-input-regenerated-msl
        APPEND
        PROPERTY ENVIRONMENT MESA_KK_REGENERATE_MSL=1
    )
endif()

if(TARGET uml_gpu_vulkan_draw_test_support)
    # Each <stem> draws through the shared harness: uml_gpu_<stem>_tests,
    # built from <stem>_tests.cpp, registers as gpu-<stem with dashes>.
    foreach(
        stem
        vulkan_device_address_commands
        kosmickrisp_geometry_invocations
        kosmickrisp_partial_position
        kosmickrisp_pipeline_statistics
        kosmickrisp_point_clipping
        kosmickrisp_tessellation_feedback
        kosmickrisp_raster_polygon
        kosmickrisp_raster_line
        kosmickrisp_raster_state
        kosmickrisp_geometry_side_effects
        kosmickrisp_provoking_unroll
        kosmickrisp_typed_alias
        kosmickrisp_multi_draw_unroll
        kosmickrisp_pre_render_heap
        kosmickrisp_guest_state
        kosmickrisp_descriptor_writes
        venus_query
        venus_sync_export
    )
        string(REPLACE "_" "-" test_name "gpu-${stem}")
        uml_add_gpu_unit_test(
            ${test_name}
            uml_gpu_${stem}_tests
            ${stem}_tests.cpp
            LIBRARIES uml_gpu_vulkan_draw_test_support
            VULKAN
        )
    endforeach()
    # A case that cannot run on the device says SKIPPED; a run in which none
    # could is skipped as a whole.
    set_tests_properties(gpu-kosmickrisp-guest-state PROPERTIES SKIP_RETURN_CODE 77)
    # The command storage guard counts Metal command allocators, so it is
    # Objective-C++ and links Metal.
    uml_add_gpu_unit_test(
        gpu-kosmickrisp-command-storage
        uml_gpu_kosmickrisp_command_storage_tests
        kosmickrisp_command_storage_tests.mm
        LIBRARIES uml_gpu_vulkan_draw_test_support "-framework Foundation" "-framework Metal"
        VULKAN
    )
    # The layered storage guard counts Metal command buffers and the storage
    # their allocators hold, which is Objective-C++ too.
    uml_add_gpu_unit_test(
        gpu-kosmickrisp-layered-storage
        uml_gpu_kosmickrisp_layered_storage_tests
        kosmickrisp_layered_storage_tests.mm
        LIBRARIES uml_gpu_vulkan_draw_test_support "-framework Foundation" "-framework Metal"
        VULKAN
    )
    # Acceleration structures: built, updated, compacted, copied and
    # serialized through the Vulkan interface with Metal's validation layer on,
    # then traced from Metal until the driver traces itself. The extension is
    # behind a switch that is off by default, which the test sets; a GPU
    # without ray tracing hardware skips it.
    uml_add_gpu_unit_test(
        gpu-kosmickrisp-acceleration-structures
        uml_gpu_kosmickrisp_acceleration_structure_tests
        kosmickrisp_acceleration_structure_tests.mm
        LIBRARIES uml_gpu_vulkan_draw_test_support "-framework Foundation" "-framework Metal"
        VULKAN
    )
    set_tests_properties(gpu-kosmickrisp-acceleration-structures PROPERTIES SKIP_RETURN_CODE 77)
    # The same device without the switch advertises and allocates what it did
    # before: one memory type, no extension.
    uml_add_unit_test(NAME gpu-kosmickrisp-ray-tracing-off
        COMMAND uml_gpu_kosmickrisp_acceleration_structure_tests off
        LABELS gpu vulkan
    )
    # Ray queries: a compute shader traces a scene of bottom- and top-level
    # structures through two queries at once, and the host compares every
    # point with what the scene holds, again with Metal's validation layer
    # on. Without the switch the device advertises no ray query.
    uml_add_gpu_unit_test(
        gpu-kosmickrisp-ray-query
        uml_gpu_kosmickrisp_ray_query_tests
        kosmickrisp_ray_query_tests.mm
        LIBRARIES uml_gpu_vulkan_draw_test_support "-framework Foundation" "-framework Metal"
        VULKAN
    )
    set_tests_properties(gpu-kosmickrisp-ray-query PROPERTIES SKIP_RETURN_CODE 77)
    uml_add_unit_test(NAME gpu-kosmickrisp-ray-query-off
        COMMAND uml_gpu_kosmickrisp_ray_query_tests off
        LABELS gpu vulkan
    )
    # Ray queries in the shapes the grid test does not reach: descriptors that
    # name no structure or sit in a binding of a mutable type, structures
    # written after a command buffer is recorded, queries that functions take
    # and pass on, a shader of more queries than the driver makes room for,
    # and queries in the vertex and fragment stages, in discarded and helper
    # invocations too. Without the switch the bindings that may hold a
    # structure are written and cost nothing.
    uml_add_gpu_unit_test(
        gpu-kosmickrisp-ray-query-stages
        uml_gpu_kosmickrisp_ray_query_stages_tests
        kosmickrisp_ray_query_stages_tests.mm
        LIBRARIES uml_gpu_vulkan_draw_test_support "-framework Foundation" "-framework Metal"
        VULKAN
        TIMEOUT 300
    )
    set_tests_properties(gpu-kosmickrisp-ray-query-stages PROPERTIES SKIP_RETURN_CODE 77)
    set_property(TEST gpu-kosmickrisp-ray-query-stages APPEND PROPERTY ENVIRONMENT MallocScribble=1)
    uml_add_unit_test(NAME gpu-kosmickrisp-ray-query-stages-off
        COMMAND uml_gpu_kosmickrisp_ray_query_stages_tests off
        LABELS gpu vulkan
    )
    # What ray tracing does when it is used in an order nobody planned or with
    # numbers nobody checked: a table of structures that is replaced while
    # work that reads it runs, a structure that outlives its buffer, calls with
    # null handles and ranges that leave their buffer. Freed memory is
    # scribbled, so that a read of it is not a read of what it held.
    uml_add_gpu_unit_test(
        gpu-kosmickrisp-ray-tracing-robustness
        uml_gpu_kosmickrisp_ray_tracing_robustness_tests
        kosmickrisp_ray_tracing_robustness_tests.mm
        LIBRARIES uml_gpu_vulkan_draw_test_support "-framework Foundation" "-framework Metal"
        VULKAN
        TIMEOUT 300
    )
    set_tests_properties(gpu-kosmickrisp-ray-tracing-robustness PROPERTIES SKIP_RETURN_CODE 77)
    set_property(
        TEST gpu-kosmickrisp-ray-tracing-robustness
        APPEND
        PROPERTY ENVIRONMENT MallocScribble=1
    )
    uml_add_unit_test(NAME gpu-kosmickrisp-ray-tracing-robustness-off
        COMMAND uml_gpu_kosmickrisp_ray_tracing_robustness_tests off
        LABELS gpu vulkan
    )
    # The transform feedback pass guard counts the Metal command buffers and
    # encoders a chain of render passes costs, which is Objective-C++ as well.
    uml_add_gpu_unit_test(
        gpu-kosmickrisp-transform-feedback-passes
        uml_gpu_kosmickrisp_transform_feedback_passes_tests
        kosmickrisp_transform_feedback_passes_tests.mm
        LIBRARIES uml_gpu_vulkan_draw_test_support "-framework Foundation" "-framework Metal"
        VULKAN
    )
    # The restart unroll guard counts the Metal encoders a pass of primitive
    # restart draws costs, which is Objective-C++ as well.
    uml_add_gpu_unit_test(
        gpu-kosmickrisp-restart-unroll
        uml_gpu_kosmickrisp_restart_unroll_tests
        kosmickrisp_restart_unroll_tests.mm
        LIBRARIES uml_gpu_vulkan_draw_test_support "-framework Foundation" "-framework Metal"
        VULKAN
    )
    foreach(stem geometry_invocations raster_line geometry_side_effects)
        target_link_libraries(uml_gpu_kosmickrisp_${stem}_tests PRIVATE Threads::Threads)
    endforeach()
endif()

if(TARGET uml_gpu_service AND UML_TARGET_MACOS)
    # A measurement run takes the iOS memory accounting of the segments that
    # virglrenderer shares with the host GPU stack by asking for container
    # files in place of POSIX shared memory.
    uml_add_gpu_unit_test(
        gpu-virgl-anon-file-backing
        uml_gpu_virgl_anon_file_tests
        virgl_anon_file_tests.cpp
        LIBRARIES UML::ThirdPartyVirglrenderer
        TIMEOUT 60
    )
endif()

if(TARGET uml_gpu_service)
    # These GL cases have the same link requirements within each runner.
    # They all initialize VirglRenderer. Give provider-only and self-spawning
    # cases and those linked to *_test_variant targets their own executables.
    uml_add_unit_dispatcher(uml_gpu_host_gl_tests)
    target_link_libraries(
        uml_gpu_host_gl_tests
        PRIVATE ${_uml_host_gl_libraries} uml_gpu_test_metal_shader_cache
    )
    target_include_directories(uml_gpu_host_gl_tests PRIVATE ${_uml_gpu_device_directory})

    uml_add_unit_dispatcher(uml_gpu_host_gl_memory_tests)
    target_link_libraries(
        uml_gpu_host_gl_memory_tests
        PRIVATE ${_uml_host_gl_libraries} UML::HostGpuMemory uml_gpu_test_metal_shader_cache
    )
    target_include_directories(uml_gpu_host_gl_memory_tests PRIVATE ${_uml_gpu_device_directory})

    # A guest that destroys a framebuffer's attachment image view, or its
    # image, and then begins a render pass on that framebuffer must lose its
    # context, not crash the host in the driver's render-pass setup.
    uml_add_gpu_unit_test(
        gpu-venus-render-pass-lifetime
        uml_gpu_venus_render_pass_lifetime_tests
        venus_render_pass_lifetime_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries}
        VULKAN
        UNIT_DIRECTORY
        TIMEOUT 120
    )

    # A guest's ring asks for its thread's nice value, and on Darwin applying it
    # would set the whole host process's: the ring thread must leave it alone.
    uml_add_gpu_unit_test(
        gpu-venus-ring-priority
        uml_gpu_venus_ring_priority_tests
        venus_ring_priority_tests.cpp
        LIBRARIES UML::ThirdPartyVirglrenderer UML::ThirdPartyEpoxy
        UNIT_DIRECTORY
        TIMEOUT 120
    )
    set_tests_properties(gpu-venus-ring-priority PROPERTIES SKIP_RETURN_CODE 77)

    # The renderer tells the graphics wait record where each ring thread is in
    # its commands, so a long command is told from many short ones.
    uml_add_gpu_unit_test(
        gpu-venus-ring-figures
        uml_gpu_venus_ring_figures_tests
        venus_ring_figures_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries}
        INCLUDES ${_uml_gpu_device_directory} ${PROJECT_SOURCE_DIR}/darwin
        UNIT_DIRECTORY
        TIMEOUT 120
    )

    # The renderer the device makes lets the graphics wait figures read its
    # ring threads for as long as it is up.
    uml_add_gpu_unit_test(
        gpu-venus-ring-figures-host
        uml_gpu_venus_ring_figures_host_tests
        venus_ring_figures_host_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries} UML::HostGpuMemory
        INCLUDES ${_uml_gpu_device_directory} ${PROJECT_SOURCE_DIR}/darwin
        VULKAN
        UNIT_DIRECTORY
        TIMEOUT 120
    )
    set_tests_properties(gpu-venus-ring-figures-host PROPERTIES SKIP_RETURN_CODE 77)

    # A bind the host driver refused is invisible to the guest, whose binds are
    # asynchronous. The guest's context must end there, and a copy that names
    # an image the driver never bound must be refused, not crash the host in
    # Metal's copy encoder.
    uml_add_gpu_unit_test(
        gpu-venus-bind-failure
        uml_gpu_venus_bind_failure_tests
        venus_bind_failure_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries}
        VULKAN
        UNIT_DIRECTORY
        TIMEOUT 120
    )

    # A guest enables the features of a core version newer than the instance it
    # created and sends their commands, so the renderer creates the host instance
    # at the highest version it serves, or the guest's when that is higher, and
    # the device's version bounds the commands served. A guest that enabled
    # synchronization2 through the Vulkan 1.3 features on a 1.1 instance must
    # have vkQueueSubmit2 answered, not end its context, and what a guest reads
    # of the versions must not depend on the instance it created.
    uml_add_gpu_unit_test(
        gpu-venus-core-command-version
        uml_gpu_venus_core_command_version_tests
        venus_core_command_version_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries}
        VULKAN
        UNIT_DIRECTORY
        TIMEOUT 240
    )
    set_tests_properties(gpu-venus-core-command-version PROPERTIES SKIP_RETURN_CODE 77)

    # The renderer serves no VK_KHR_pipeline_binary, which imports a binary under
    # a key and data the guest names and builds a pipeline from it: it does not
    # offer the extension, and every command of it, and every pipeline creation
    # that chains binaries, ends the context of a guest that enabled it by name
    # anyway. The rows of the renderer's object table that the binaries once
    # served as the vehicle of stay. The faults lie past the end of a heap block
    # or in freed memory, so the test runs each row in a child under Guard
    # Malloc, and the rows that name an object the renderer must free again under
    # the leak checker.
    uml_add_gpu_unit_test(
        gpu-venus-pipeline-binary-requests
        uml_gpu_venus_pipeline_binary_requests_tests
        venus_pipeline_binary_requests_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries}
        VULKAN
        UNIT_DIRECTORY
        TIMEOUT 600
    )
    set_tests_properties(gpu-venus-pipeline-binary-requests PROPERTIES SKIP_RETURN_CODE 77)

    # A guest app must not be able to end the emulator by sending a command the
    # host driver lacks. The host runtime forwards a physical-device command of
    # an extension even when the device has no entry for it, so the table entry
    # the renderer calls is never NULL, and a query of an extension the device
    # lacks used to jump to address zero. Each row sends one such command to
    # the renderer beside a second context that must go on answering, in a
    # child process under Guard Malloc.
    uml_add_gpu_unit_test(
        gpu-venus-absent-command
        uml_gpu_venus_absent_command_tests
        venus_absent_command_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries}
        VULKAN
        UNIT_DIRECTORY
        TIMEOUT 600
    )
    set_tests_properties(gpu-venus-absent-command PROPERTIES SKIP_RETURN_CODE 77)

    # A guest chooses the data of a pipeline cache, which the host driver parses
    # as if its own serializer had written it, so the renderer makes every cache
    # empty and answers a read of one with the driver's data for it, which holds
    # no byte the guest sent. The faults lie past the end of a heap block or at
    # address zero, so the test runs each row in a child under Guard Malloc.
    uml_add_gpu_unit_test(
        gpu-venus-pipeline-cache-bytes
        uml_gpu_venus_pipeline_cache_bytes_tests
        venus_pipeline_cache_bytes_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries}
        VULKAN
        UNIT_DIRECTORY
        TIMEOUT 600
    )
    set_tests_properties(gpu-venus-pipeline-cache-bytes PROPERTIES SKIP_RETURN_CODE 77)

    # The renderer adds the sampled usage to a scanout-format image it exports
    # as a Metal texture; a guest sees an image of each kind created and the
    # requirements of its create info equal to the image's own. Each row runs
    # in a child under Guard Malloc.
    uml_add_gpu_unit_test(
        gpu-venus-scanout-usage
        uml_gpu_venus_scanout_usage_tests
        venus_scanout_usage_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries}
        VULKAN
        UNIT_DIRECTORY
        TIMEOUT 600
    )
    set_tests_properties(gpu-venus-scanout-usage PROPERTIES SKIP_RETURN_CODE 77)

    # A guest chooses the first, the count and the index of the commands that
    # fill the fixed-size arrays of a command buffer's state (transform
    # feedback buffers, the blend of colour attachments, viewports and
    # scissors, vertex bindings, descriptor sets, push constants), and the
    # host builds compile the driver's own assertions out, so the driver
    # clips each to its array and a row sends every kind of out-of-range call.
    # The faults lie past the end of a heap block, so the test runs each row
    # in a child under Guard Malloc.
    uml_add_gpu_unit_test(
        gpu-venus-guest-index-bounds
        uml_gpu_venus_guest_index_bounds_tests
        venus_guest_index_bounds_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries}
        VULKAN
        UNIT_DIRECTORY
        TIMEOUT 600
    )
    set_tests_properties(gpu-venus-guest-index-bounds PROPERTIES SKIP_RETURN_CODE 77)

    # A handle the specification does not allow to be VK_NULL_HANDLE reaches its
    # handler as a null pointer when the guest sends object id 0, because the
    # codec refuses id 0 only for the first argument of a command; a shader
    # stage that names no shader or entry point reaches the runtime's hash, and
    # a host image copy names a mip level, aspect, region and row length the
    # image does not have. Each is refused and the host lives on, and a request
    # the specification allows is served. The faults lie past the end of a
    # heap block, so the test runs each row in a child under Guard Malloc.
    uml_add_gpu_unit_test(
        gpu-venus-required-handles
        uml_gpu_venus_required_handles_tests
        venus_required_handles_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries}
        VULKAN
        UNIT_DIRECTORY
        TIMEOUT 900
    )
    set_tests_properties(gpu-venus-required-handles PROPERTIES SKIP_RETURN_CODE 77)
    # The row that needs a device with acceleration structures, which a host
    # offers when it is asked for ray tracing and has the hardware; a host
    # without it skips.
    uml_add_unit_test(NAME gpu-venus-required-handles-ray-tracing
        COMMAND uml_gpu_venus_required_handles_tests --only
            build-acceleration-structures-indirect-without-the-feature
        LABELS gpu vulkan
        TIMEOUT 300
    )
    # The commands of structures that send no info are refused by the decoder.
    uml_add_unit_test(NAME gpu-venus-required-handles-structure-info
        COMMAND uml_gpu_venus_required_handles_tests --only
            acceleration-structure-commands-with-no-info
        LABELS gpu vulkan
        TIMEOUT 300
    )
    set_property(
        TEST gpu-venus-required-handles-structure-info
        APPEND
        PROPERTY ENVIRONMENT MESA_KK_EXPERIMENTAL=ray_tracing
    )
    set_tests_properties(gpu-venus-required-handles-structure-info PROPERTIES SKIP_RETURN_CODE 77)
    set_property(
        TEST gpu-venus-required-handles-ray-tracing
        APPEND
        PROPERTY ENVIRONMENT MESA_KK_EXPERIMENTAL=ray_tracing
    )
    set_tests_properties(gpu-venus-required-handles-ray-tracing PROPERTIES SKIP_RETURN_CODE 77)

    # A command a guest makes by hand that breaks a valid-usage statement of the
    # specification ends the context in the renderer, which names the command
    # and the statement once, and a second context is served as before; the
    # nearest valid call is served. The rows that name an extension the host
    # driver lacks skip. Every row only creates and records, and the test runs
    # each in a child under Guard Malloc.
    uml_add_gpu_unit_test(
        gpu-venus-guest-validation
        uml_gpu_venus_guest_validation_tests
        venus_guest_validation_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries}
        VULKAN
        UNIT_DIRECTORY
        TIMEOUT 1800
    )
    set_tests_properties(gpu-venus-guest-validation PROPERTIES SKIP_RETURN_CODE 77)
    # The rows of ray tracing pipelines, which a host offers when it is asked for
    # ray tracing and has the hardware; a host without it skips.
    foreach(
        _uml_venus_ray_row
        ray-tracing-pipeline-with-an-entry-from-past-the-data
        ray-tracing-pipeline-with-an-entry-that-ends-past-the-data
    )
        uml_add_unit_test(NAME gpu-venus-guest-validation-${_uml_venus_ray_row}
            COMMAND uml_gpu_venus_guest_validation_tests --only ${_uml_venus_ray_row}
            LABELS gpu vulkan
            TIMEOUT 300
        )
        set_property(
            TEST gpu-venus-guest-validation-${_uml_venus_ray_row}
            APPEND
            PROPERTY ENVIRONMENT MESA_KK_EXPERIMENTAL=ray_tracing
        )
        set_tests_properties(
            gpu-venus-guest-validation-${_uml_venus_ray_row}
            PROPERTIES SKIP_RETURN_CODE 77
        )
    endforeach()

    # What the renderer's checks cost a recording command: tight batches of the
    # commands that carry one, timed in the renderer. This run is a smoke test
    # of the program; a measurement links it against two renderers and runs them
    # in alternating blocks (venus_validation_bench.cpp).
    uml_add_gpu_unit_test(
        gpu-venus-validation-bench
        uml_gpu_venus_validation_bench
        venus_validation_bench.cpp
        LIBRARIES ${_uml_host_gl_libraries}
        VULKAN
        UNIT_DIRECTORY
        TIMEOUT 600
    )
    set_tests_properties(gpu-venus-validation-bench PROPERTIES SKIP_RETURN_CODE 77)

    # A host with a device-only memory type, which a GPU with hardware ray
    # tracing has behind its unified one, shows the guest that type, a
    # device-local type and a host-visible type; a host with one type shows
    # two. The memory type bits of buffers and images follow the layout, and a
    # host copy image names the device-local type alone. The second run asks
    # for ray tracing in the environment and the third as a host that allows
    # it, which a host without the hardware skips.
    uml_add_gpu_unit_test(
        gpu-venus-memory-types
        uml_gpu_venus_memory_types_tests
        venus_memory_types_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries}
        VULKAN
        UNIT_DIRECTORY
        TIMEOUT 300
    )
    set_tests_properties(gpu-venus-memory-types PROPERTIES SKIP_RETURN_CODE 77)
    uml_add_unit_test(NAME gpu-venus-memory-types-ray-tracing
        COMMAND uml_gpu_venus_memory_types_tests
        LABELS gpu vulkan
        TIMEOUT 300
    )
    set_property(
        TEST gpu-venus-memory-types-ray-tracing
        APPEND
        PROPERTY ENVIRONMENT MESA_KK_EXPERIMENTAL=ray_tracing
    )
    set_tests_properties(gpu-venus-memory-types-ray-tracing PROPERTIES SKIP_RETURN_CODE 77)
    # The host that allows ray tracing, instead of the environment asking for it.
    uml_add_unit_test(NAME gpu-venus-memory-types-ray-tracing-allowed
        COMMAND uml_gpu_venus_memory_types_tests
        LABELS gpu vulkan
        TIMEOUT 300
    )
    set_property(
        TEST gpu-venus-memory-types-ray-tracing-allowed
        APPEND
        PROPERTY ENVIRONMENT UML_TEST_RAY_TRACING_ALLOWED=1
    )
    set_tests_properties(gpu-venus-memory-types-ray-tracing-allowed PROPERTIES SKIP_RETURN_CODE 77)

    # A blob larger than the shared memory behind it is refused where it is
    # created, for Venus memory (POSIX shared memory and the unlinked files iOS
    # uses) and for a coherent GL buffer. The render server is a thread of the
    # host, so a resource it kept past the end of its file ends the host, and a
    # refused blob leaves no mapping behind.
    uml_add_gpu_unit_test(
        gpu-blob-size-bounds
        uml_gpu_blob_size_bounds_tests
        blob_size_bounds_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries}
        INCLUDES ${_uml_gpu_device_directory}
        VULKAN
        UNIT_DIRECTORY
        TIMEOUT 240
    )
    # The GL case is the same binary's gl-coherent-buffer mode, run by itself:
    # a renderer without pinned host memory skips it with status 77.
    uml_add_unit_test(NAME gpu-blob-size-bounds-gl
        COMMAND uml_gpu_blob_size_bounds_tests gl-coherent-buffer
        LABELS gpu
        WORKING_DIRECTORY "${_uml_unit_binary_directory}"
        TIMEOUT 120
    )
    set_tests_properties(gpu-blob-size-bounds PROPERTIES SKIP_RETURN_CODE 77)
    set_tests_properties(gpu-blob-size-bounds-gl PROPERTIES SKIP_RETURN_CODE 77)

    # The wait for the render server to have ended the Venus contexts that were
    # destroyed (`VirglRenderer::waitContextTeardown`), with the real render
    # server.
    uml_add_gpu_unit_test(
        gpu-venus-context-teardown
        uml_gpu_venus_context_teardown_tests
        venus_context_teardown_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries}
        INCLUDES ${_uml_gpu_device_directory}
        VULKAN
        UNIT_DIRECTORY
        TIMEOUT 240
    )
    set_tests_properties(gpu-venus-context-teardown PROPERTIES SKIP_RETURN_CODE 77)

    uml_add_gpu_unit_test(
        gpu-host-gl-provider-lifetime
        uml_gpu_host_gl_provider_tests
        host_gl_provider_lifetime_tests.cpp
        LIBRARIES uml_gpu_renderer UML::ThirdPartyVirglrenderer
        INCLUDES ${_uml_gpu_device_directory}
        UNIT_DIRECTORY
    )

    # The host GL provider has to be able to alias memory the caller already
    # owns as a sampled texture; the guest scanout import depends on it.
    uml_add_gpu_unit_test(
        gpu-host-pointer-image
        uml_gpu_host_pointer_image_tests
        host_gl_host_pointer_image_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries}
        INCLUDES ${_uml_gpu_device_directory}
        UNIT_DIRECTORY
    )

    # A host GL context queues its work for a driver thread of its own. A call
    # that has to wait for another context's queued work waits for it, whichever
    # way the buffer was last touched, and a host-pointer image leaves the
    # contexts' hand-over to the GPU asynchronous.
    uml_add_gpu_unit_test(
        gpu-context-epoch-waits
        uml_gpu_host_gl_context_epoch_tests
        host_gl_context_epoch_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries}
        INCLUDES ${_uml_gpu_device_directory}
        UNIT_DIRECTORY
        TIMEOUT 180
    )

    # What one context queued behind a compile is not lost to another that
    # touches the same object without drawing with it: a resolve, a view, an
    # export, an unbind, a buffer's replacement and a context's destruction.
    uml_add_gpu_unit_test(
        gpu-context-hazards
        uml_gpu_host_gl_context_hazard_tests
        host_gl_context_hazard_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries}
        INCLUDES ${_uml_gpu_device_directory}
        UNIT_DIRECTORY
        TIMEOUT 240
    )

    # The Metal texture a presenter that waits for about a frame is given is
    # one the GPU has finished writing: a picture that a context always draws
    # into is never shown torn, and the thread that asks is not held for a
    # compile nor for more than a frame.
    uml_add_gpu_unit_test(
        gpu-context-torn-picture
        uml_gpu_host_gl_context_torn_picture_tests
        host_gl_context_torn_picture_tests.mm
        LIBRARIES ${_uml_host_gl_libraries} "-framework Foundation" "-framework Metal"
        INCLUDES ${_uml_gpu_device_directory}
        UNIT_DIRECTORY
        TIMEOUT 180
    )

    # What a caller can have from a context that is compiling without waiting
    # for it: a query that is not ready says so, and one that nothing flushes
    # becomes ready; a run of switches between contexts, each ending in a fence
    # and a flush, queues behind the compile and does not wait; an image
    # uploaded into a texture that is busy behind the compile does not wait.
    uml_add_gpu_unit_test(
        gpu-context-nonblocking-polls
        uml_gpu_host_gl_context_nonblocking_tests
        host_gl_context_nonblocking_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries}
        INCLUDES ${_uml_gpu_device_directory}
        UNIT_DIRECTORY
        TIMEOUT 180
    )

    # A context starts with ten batches and forty buffer lists and takes one
    # more of either, up to 24 and 56, only when the next is still with its
    # driver thread: one that never waits keeps the small rings, and one
    # behind a compile fills them without losing or reordering a round. A
    # flush with nothing queued since the last one is skipped.
    uml_add_gpu_unit_test(
        gpu-context-batch-ring
        uml_gpu_host_gl_context_batch_ring_tests
        host_gl_context_batch_ring_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries}
        INCLUDES ${_uml_gpu_device_directory}
        UNIT_DIRECTORY
        TIMEOUT 400
    )

    # An image uploaded into a texture that another context's queued work writes
    # goes through a staging buffer: a texture rendered into keeps its pixels,
    # the buffer holds the rows the upload reads whatever the layer stride, and
    # a context holds no more than 32 MiB of them for its driver thread.
    uml_add_gpu_unit_test(
        gpu-context-staged-uploads
        uml_gpu_host_gl_context_staged_upload_tests
        host_gl_context_staged_upload_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries}
        INCLUDES ${_uml_gpu_device_directory}
        UNIT_DIRECTORY
        TIMEOUT 400
    )

    # A driver that reads host memory in place says when it is done with it:
    # EGL_MESA_host_memory_release calls the caller's function once, after the
    # driver has destroyed what it made over the memory, and not while a
    # command that reads it is queued behind another draw's compile.
    uml_add_gpu_unit_test(
        gpu-host-memory-releaser
        uml_gpu_host_memory_releaser_tests
        host_gl_memory_releaser_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries}
        INCLUDES ${_uml_gpu_device_directory}
        UNIT_DIRECTORY
        TIMEOUT 180
    )

    # The renderer reports the host memory the drivers hold by import, which
    # Metal counts in full and the device memory pool must not charge.
    uml_add_gpu_unit_test(
        gpu-host-imported-memory
        uml_gpu_host_imported_memory_tests
        host_gl_imported_memory_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries} UML::HostGpuMemory
        INCLUDES ${_uml_gpu_device_directory}
        UNIT_DIRECTORY
        TIMEOUT 120
    )

    # An idle host GL context must give back what its last batches held when
    # the renderer tells the driver it has gone idle (EGL_MESA_context_trim).
    uml_add_gpu_unit_test(
        gpu-host-context-trim
        uml_gpu_host_context_trim_tests
        host_gl_context_trim_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries} UML::HostGpuMemory
        INCLUDES ${_uml_gpu_device_directory}
        UNIT_DIRECTORY
        TIMEOUT 120
    )

    # The renderer's own context (context 0) is trimmed like a guest context:
    # textures a guest made and deleted without naming a context give their
    # memory back within a few idle intervals.
    uml_add_gpu_unit_test(
        gpu-host-context0-trim
        uml_gpu_host_gl_memory_tests
        host_gl_context0_trim_tests.cpp
        DISPATCH
        UNIT_DIRECTORY
        TIMEOUT 120
    )

    # Contexts that draw, flush and trim at once on one driver screen. It is
    # also the program for a ThreadSanitizer pass over the trim and the flush
    # queue's reset of the screen's batch-state lists: build the Zink and EGL
    # stack with -Db_sanitize=thread and compile this test and
    # host_gl_provider.cpp with -fsanitize=thread. Zink's own unsynchronized
    # scalars (the screen's last finished batch, a state's submit count, the
    # context's state count) are reported there with or without a trim; no
    # report involves a state list or a state's link.
    uml_add_gpu_unit_test(
        gpu-host-context-trim-concurrent
        uml_gpu_host_context_trim_concurrent_tests
        host_gl_context_trim_concurrent_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries} Threads::Threads
        INCLUDES ${_uml_gpu_device_directory}
        UNIT_DIRECTORY
        TIMEOUT 180
    )

    # A context the renderer trims right after it flushed, and that another
    # context then replaces on its thread, in a share group that holds an EGL
    # image: the path on which the threaded context's fence check once read the
    # driver thread's stores out of order. It keeps that path exercised under
    # load; Mesa's util test u_queue_fence_order_test discriminates the fix.
    uml_add_gpu_unit_test(
        gpu-host-gl-trim-unbind
        uml_gpu_host_gl_trim_unbind_tests
        host_gl_trim_unbind_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries} Threads::Threads
        INCLUDES ${_uml_gpu_device_directory}
        UNIT_DIRECTORY
        TIMEOUT 120
    )

    # A context that draws a framebuffer-fetch fragment shader another context
    # created, and that the screen's shader cache served, must still have the
    # descriptor binding the shader reads. The read is past the end of a heap
    # block, so the test runs its body in a child under Guard Malloc.
    uml_add_gpu_unit_test(
        gpu-host-gl-fbfetch-shader-cache
        uml_gpu_host_gl_fbfetch_shader_cache_tests
        host_gl_fbfetch_shader_cache_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries}
        INCLUDES ${_uml_gpu_device_directory}
        UNIT_DIRECTORY
        TIMEOUT 120
    )

    # A transfer a context refuses must not leave that context refusing every
    # later transfer: Android's gralloc mapper only ever transfers.
    uml_add_gpu_unit_test(
        gpu-transfer-context-error
        uml_gpu_host_gl_tests
        host_gl_transfer_context_error_tests.cpp
        DISPATCH
        UNIT_DIRECTORY
    )

    # A guest buffer with padded rows is locked and unlocked in one transfer
    # that names the pitch as its stride, rather than one transfer per row,
    # which costs one readback per row: the rows must land at the pitch.
    uml_add_gpu_unit_test(
        gpu-padded-row-transfer
        uml_gpu_host_gl_tests
        host_gl_padded_row_transfer_tests.cpp
        DISPATCH
        UNIT_DIRECTORY
    )

    # A blob texture has no guest pages, so a guest reads and writes it through
    # a staging buffer: the copy transfer must check the staging buffer for
    # guest storage in both directions, not the texture.
    uml_add_gpu_unit_test(
        gpu-blob-copy-transfer
        uml_gpu_host_gl_tests
        host_gl_blob_copy_transfer_tests.cpp
        DISPATCH
        UNIT_DIRECTORY
    )

    # A new texture reads as zeros, not as the pixels of the resource that
    # released its memory: the guest allocated zeroed pages, and the leftover
    # pixels may belong to another process.
    uml_add_gpu_unit_test(
        gpu-texture-zero-fill
        uml_gpu_host_gl_tests
        host_gl_texture_zero_fill_tests.cpp
        DISPATCH
        UNIT_DIRECTORY
    )

    # A new multisampled texture, which the renderer's clear reaches, and a
    # new compressed texture, which no clear reaches, show nothing a released
    # one held.
    uml_add_gpu_unit_test(
        gpu-texture-zero-fill-special
        uml_gpu_host_gl_tests
        host_gl_texture_zero_fill_special_tests.cpp
        DISPATCH
        UNIT_DIRECTORY
    )

    # The zero fill of a new compressed texture has several steps that the
    # host driver can refuse room for. A refused step fails the creation with
    # ENOMEM, which the renderer retries after giving back what it can, and
    # no texture is left partly written.
    uml_add_gpu_unit_test(
        gpu-compressed-zero-refusal
        uml_gpu_host_gl_tests
        host_gl_compressed_zero_refusal_tests.cpp
        DISPATCH
        UNIT_DIRECTORY
    )

    # A gralloc BLOB buffer no GPU unit uses, such as a camera's JPEG output,
    # is created at any size within the renderer's bound without host storage,
    # keeps the bytes the guest wrote through the transfers, and is no resource
    # a command can name.
    uml_add_gpu_unit_test(
        gpu-hostless-buffer
        uml_gpu_hostless_buffer_tests
        host_gl_hostless_buffer_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries}
        INCLUDES ${_uml_gpu_device_directory}
        UNIT_DIRECTORY
    )

    # The OpenGL path stays within the host GPU's fixed budget: a texture past
    # it is refused at creation with ENOMEM, the host never holds more than the
    # budget, and the renderer stores new textures once the guest has released
    # the old ones.
    uml_add_gpu_unit_test(
        gpu-host-gl-device-memory-budget
        uml_gpu_host_gl_memory_tests
        host_gl_device_memory_budget_tests.cpp
        DISPATCH
        UNIT_DIRECTORY
        TIMEOUT 120
    )

    # The budget holds a burst of creations with no work between them while
    # the graphics ledger leads Metal's counter: a heap the driver made
    # counts in both figures before its reservation ends, so the burst is
    # refused at the budget and nothing passes it once work is submitted.
    uml_add_gpu_unit_test(
        gpu-host-gl-allocation-burst
        uml_gpu_host_gl_allocation_burst_tests
        host_gl_allocation_burst_tests.mm
        LIBRARIES
            ${_uml_host_gl_libraries}
            UML::HostGpuMemory
            "-framework Foundation"
            "-framework Metal"
        INCLUDES ${_uml_gpu_device_directory}
        UNIT_DIRECTORY
        TIMEOUT 120
    )

    # The budget counts an IOSurface, which only Metal's counter holds, and
    # the driver's command storage, which only the graphics ledger holds,
    # both, and admits no texture into the room they take.
    uml_add_gpu_unit_test(
        gpu-host-gl-surface-and-command-storage
        uml_gpu_host_gl_surface_and_command_storage_tests
        host_gl_surface_and_command_storage_tests.mm
        LIBRARIES
            ${_uml_host_gl_libraries}
            UML::HostGpuMemory
            "-framework Foundation"
            "-framework Metal"
            "-framework IOSurface"
        INCLUDES ${_uml_gpu_device_directory}
        UNIT_DIRECTORY
        TIMEOUT 120
    )

    # A creation the budget refuses only because a quiet guest context still
    # holds its deleted textures is not refused: the renderer finishes and
    # trims every context, then creates the resource again. A real overcommit
    # still fails with ENOMEM, in bounded time.
    uml_add_gpu_unit_test(
        gpu-host-gl-reclaim-retry
        uml_gpu_host_gl_memory_tests
        host_gl_reclaim_retry_tests.cpp
        DISPATCH
        UNIT_DIRECTORY
        TIMEOUT 240
    )

    # A draw whose upload memory the budget refuses is skipped with
    # GL_OUT_OF_MEMORY; the host does not copy into a buffer it never got.
    uml_add_gpu_unit_test(
        gpu-host-gl-upload-refusal
        uml_gpu_host_gl_tests
        host_gl_upload_refusal_tests.cpp
        DISPATCH
        UNIT_DIRECTORY
        TIMEOUT 240
    )

    # A draw's upload, a texture's staged upload or a buffer's update that the
    # budget refuses is made again once after the host gave back what it
    # could: they are not lost for memory that finished work holds, a refusal
    # leaves nothing behind, and an upload no memory can make room for is
    # dropped without harm.
    add_executable(uml_gpu_host_gl_refusal_retry_tests host_gl_refusal_retry_tests.cpp)
    target_link_libraries(
        uml_gpu_host_gl_refusal_retry_tests
        PRIVATE ${_uml_host_gl_libraries} uml_gpu_test_metal_shader_cache
    )
    target_include_directories(
        uml_gpu_host_gl_refusal_retry_tests
        PRIVATE ${_uml_gpu_device_directory}
    )
    foreach(
        _shape
        draw
        sustained
        upload
        buffer
        persist
        cycle
    )
        uml_add_unit_test(NAME gpu-host-gl-refusal-retry-${_shape}
            COMMAND uml_gpu_host_gl_refusal_retry_tests ${_shape}
            LABELS gpu WORKING_DIRECTORY "${_uml_unit_binary_directory}"
            TIMEOUT 240
        )
    endforeach()

    # A texture shared with another context is written into its segment by a
    # read-back; one the full budget refuses is tried again at the next fence.
    uml_add_gpu_unit_test(
        gpu-host-gl-shm-export-refusal
        uml_gpu_host_gl_memory_tests
        host_gl_shm_export_refusal_tests.cpp
        DISPATCH
        UNIT_DIRECTORY
        TIMEOUT 240
    )

    # glthread's shared upload buffer is refused with the rest of the budget;
    # a glBufferSubData that meets the refusal neither faults the host nor
    # blocks uploads once the memory is back.
    uml_add_gpu_unit_test(
        gpu-host-gl-glthread-upload-refusal
        uml_gpu_host_gl_memory_tests
        host_gl_glthread_upload_refusal_tests.cpp
        DISPATCH
        UNIT_DIRECTORY
        TIMEOUT 240
    )

    # The command storage a destroyed context's batches grew to is released
    # with it, not kept with the batch states the screen holds for later.
    uml_add_gpu_unit_test(
        gpu-host-gl-batch-storage
        uml_gpu_host_gl_batch_storage_tests
        host_gl_batch_storage_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries} UML::HostGpuMemory
        INCLUDES ${_uml_gpu_device_directory}
        UNIT_DIRECTORY
        TIMEOUT 120
    )

    # What the driver caches for a context that is idle or destroyed goes
    # back while other contexts go on drawing.
    uml_add_gpu_unit_test(
        gpu-host-gl-idle-release
        uml_gpu_host_gl_idle_release_tests
        host_gl_idle_release_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries} UML::HostGpuMemory
        INCLUDES ${_uml_gpu_device_directory}
        UNIT_DIRECTORY
        TIMEOUT 120
    )

    # A resource the guest makes inside a command buffer, which the host
    # refuses for want of memory, is told to the guest by the blob that names
    # it: out of memory, once, and not as an id the host never saw.
    uml_add_gpu_unit_test(
        gpu-host-gl-refused-blob
        uml_gpu_host_gl_memory_tests
        host_gl_refused_blob_tests.cpp
        DISPATCH
        UNIT_DIRECTORY
        TIMEOUT 120
    )

    # The device memory pool frees the host GL driver's cache before it
    # refuses a reservation: the driver releases it for any thread, with no
    # context current (EGL_MESA_context_trim).
    uml_add_gpu_unit_test(
        gpu-host-cached-memory-release
        uml_gpu_host_cached_memory_release_tests
        host_gl_cached_memory_release_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries} UML::HostGpuMemory
        INCLUDES ${_uml_gpu_device_directory}
        UNIT_DIRECTORY
        TIMEOUT 120
    )
    # A quiet Venus context's Vulkan command storage is released, and the
    # runtime's reclaim releases it too.
    if(TARGET uml_gpu_vulkan_draw_test_support)
        uml_add_gpu_unit_test(
            gpu-host-vulkan-idle-release
            uml_gpu_host_vulkan_idle_release_tests
            host_gl_vulkan_idle_release_tests.cpp
            LIBRARIES ${_uml_host_gl_libraries} UML::HostGpuMemory uml_gpu_vulkan_draw_test_support
            INCLUDES ${_uml_gpu_device_directory}
            VULKAN
            UNIT_DIRECTORY
            TIMEOUT 120
        )
        set_tests_properties(gpu-host-vulkan-idle-release PROPERTIES SKIP_RETURN_CODE 77)
    endif()

    # A YUV picture a guest keeps in one R8 image samples as its planes: a
    # decoder that plays into a GL or SurfaceView view would show stripes
    # otherwise.
    uml_add_gpu_unit_test(
        gpu-packed-yuv-planes
        uml_gpu_host_gl_tests
        host_gl_packed_yuv_tests.cpp
        DISPATCH
        UNIT_DIRECTORY
    )

    # The R8 storage a packed YUV picture gets back for an export can be
    # refused by the host driver: the export fails, a later one is served, and
    # the picture's texture is released with it.
    uml_add_gpu_unit_test(
        gpu-packed-yuv-refusal
        uml_gpu_host_gl_tests
        host_gl_packed_yuv_refusal_tests.cpp
        DISPATCH
        UNIT_DIRECTORY
    )

    # What one guest context wrote and flushed is what another reads, however
    # it reads it, though the writer's driver thread has not yet run its draw.
    uml_add_gpu_unit_test(
        gpu-cross-context-order
        uml_gpu_host_gl_tests
        host_gl_context_order_tests.cpp
        DISPATCH
        UNIT_DIRECTORY
    )

    # A draw that samples the texture it renders into reads what the guest drew
    # before the texture barrier, a clear included: Skia's blends of a surface it
    # has just cleared were wrong otherwise.
    uml_add_gpu_unit_test(
        gpu-texture-barrier-clear
        uml_gpu_host_gl_tests
        host_gl_texture_barrier_tests.cpp
        DISPATCH
        UNIT_DIRECTORY
    )

    # The scanout mask of the capset names what the display presents: minigbm
    # drops the video uses of a buffer entry that claims a scanout it cannot
    # have.
    uml_add_gpu_unit_test(
        gpu-scanout-caps
        uml_gpu_host_gl_tests
        host_gl_scanout_caps_tests.cpp
        DISPATCH
        UNIT_DIRECTORY
    )

    # The capability sets the test launcher withholds the wide render targets
    # from: those two render bits go, and nothing else.
    if(TARGET uml_gpu_renderer_withheld_caps_test)
        uml_add_gpu_unit_test(
            gpu-withheld-render-caps
            uml_gpu_withheld_render_caps_tests
            withheld_render_caps_tests.cpp
            LIBRARIES
                uml_gpu_renderer_withheld_caps_test
                uml_gpu_withheld_render_caps_test
                ${_uml_host_gl_libraries}
            INCLUDES ${_uml_gpu_device_directory}
            UNIT_DIRECTORY
        )
        set_tests_properties(gpu-withheld-render-caps PROPERTIES SKIP_RETURN_CODE 77)
    endif()

    # A layout the guest names has to fit the host storage behind it.
    uml_add_gpu_unit_test(
        gpu-import-bounds
        uml_gpu_import_bounds_tests
        host_gl_import_bounds_tests.mm
        LIBRARIES ${_uml_host_gl_libraries} "-framework Foundation" "-framework Metal"
        INCLUDES ${_uml_gpu_device_directory}
        UNIT_DIRECTORY
    )

    # The native display samples the Metal texture that stores a Virgl
    # scanout's GL texture, so the renderer must name the right one: its size,
    # format, orientation, device, and fenced contents.
    uml_add_gpu_unit_test(
        gpu-resource-metal-texture
        uml_gpu_resource_metal_texture_tests
        host_gl_resource_metal_texture_tests.mm
        LIBRARIES ${_uml_host_gl_libraries} "-framework Foundation" "-framework Metal"
        INCLUDES ${_uml_gpu_device_directory}
        UNIT_DIRECTORY
    )

    # The host pages under a scanout stay mapped for as long as the Metal
    # texture over them lives, however long the display keeps it.
    uml_add_gpu_unit_test(
        gpu-host-backing-lifetime
        uml_gpu_host_backing_lifetime_tests
        host_gl_host_backing_lifetime_tests.mm
        LIBRARIES ${_uml_host_gl_libraries} "-framework Foundation" "-framework Metal"
        INCLUDES ${_uml_gpu_device_directory}
        UNIT_DIRECTORY
    )

    # A 3D resource in R10G10B10A2 reaches the display as a Metal texture of
    # ten bits a channel that holds every code the guest stored.
    uml_add_gpu_unit_test(
        gpu-ten-bit-renderer-texture
        uml_gpu_ten_bit_renderer_texture_tests
        host_gl_ten_bit_texture_tests.mm
        LIBRARIES ${_uml_host_gl_libraries} "-framework Foundation" "-framework Metal"
        INCLUDES ${_uml_gpu_device_directory}
        UNIT_DIRECTORY
    )

    # One thread drives every host GL context, so a read in one context of a
    # texture another context left unsubmitted has to finish without a second
    # thread. Blocking there parks the GPU thread and wedges the whole guest.
    uml_add_gpu_unit_test(
        gpu-cross-context-readback
        uml_gpu_cross_context_readback_tests
        host_gl_cross_context_readback_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries}
        INCLUDES ${_uml_gpu_device_directory}
        UNIT_DIRECTORY
    )

    # Virglrenderer advertises depth formats the guest turns into default
    # framebuffers. A host that substitutes different storage for a sized depth
    # format leaves an OpenGL ES guest unable to name its own depth buffer.
    uml_add_gpu_unit_test(
        gpu-depth-format-advertisement
        uml_gpu_host_gl_tests
        host_gl_depth_format_advertisement_tests.cpp
        DISPATCH
        UNIT_DIRECTORY
    )

    # A guest that is not offered a compressed format it exposes decodes the
    # texture and stores four or more times its bytes; each format the host
    # samples is offered, decodes right, copies by its class and is stored
    # compressed.
    uml_add_gpu_unit_test(
        gpu-compressed-formats
        uml_gpu_host_gl_memory_tests
        host_gl_compressed_formats_tests.cpp
        DISPATCH
        UNIT_DIRECTORY
        TIMEOUT 120
    )

    # A stencil buffer needs no depth plane beside it: Android's hardware
    # renderer asks for a stencil of eight bits and no depth for every window,
    # and the renderer used to give it a depth-stencil image.
    uml_add_gpu_unit_test(
        gpu-stencil-only-target
        uml_gpu_host_gl_tests
        host_gl_stencil_only_target_tests.cpp
        DISPATCH
        UNIT_DIRECTORY
    )

    # GL_VERTICES_SUBMITTED_ARB counts submitted vertices, not assembled ones.
    # Zink does not advertise LINE_LOOP, so Mesa decomposes every line loop
    # into independent lines before the driver sees it, doubling the count
    # unless the driver subtracts the conversion back out. A clipping query
    # active beside it, which Zink begins as a second Vulkan statistics query,
    # must still count the loop's clipping input primitives.
    uml_add_gpu_unit_test(
        gpu-line-loop-statistics
        uml_gpu_line_loop_statistics_tests
        host_gl_line_loop_statistics_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries}
        INCLUDES ${_uml_gpu_device_directory}
        UNIT_DIRECTORY
    )

    # Zink keeps the first result it reads when a poll finds a statistics
    # query available, so the host driver must not publish availability
    # before the counts.
    uml_add_gpu_unit_test(
        gpu-statistics-availability
        uml_gpu_statistics_availability_tests
        host_gl_statistics_availability_tests.cpp
        LIBRARIES ${_uml_host_gl_libraries}
        INCLUDES ${_uml_gpu_device_directory}
        UNIT_DIRECTORY
    )

    # A host without a usable GL stack or renderer skips these with status 77.
    set_tests_properties(
        gpu-transfer-context-error
        gpu-blob-copy-transfer
        gpu-texture-zero-fill
        gpu-texture-zero-fill-special
        gpu-compressed-zero-refusal
        gpu-hostless-buffer
        gpu-scanout-caps
        gpu-import-bounds
        gpu-resource-metal-texture
        gpu-host-backing-lifetime
        gpu-host-memory-releaser
        gpu-context-batch-ring
        gpu-ten-bit-renderer-texture
        gpu-cross-context-readback
        gpu-cross-context-order
        gpu-context-hazards
        gpu-depth-format-advertisement
        gpu-stencil-only-target
        gpu-line-loop-statistics
        gpu-statistics-availability
        gpu-packed-yuv-planes
        gpu-texture-barrier-clear
        gpu-padded-row-transfer
        gpu-host-context-trim
        gpu-host-context-trim-concurrent
        gpu-host-gl-trim-unbind
        gpu-host-gl-fbfetch-shader-cache
        gpu-host-gl-device-memory-budget
        gpu-host-gl-allocation-burst
        gpu-host-gl-surface-and-command-storage
        gpu-host-gl-reclaim-retry
        gpu-host-imported-memory
        gpu-host-gl-shm-export-refusal
        gpu-host-gl-refused-blob
        gpu-host-gl-refusal-retry-draw
        gpu-host-gl-refusal-retry-sustained
        gpu-host-gl-refusal-retry-upload
        gpu-host-gl-refusal-retry-buffer
        gpu-host-gl-refusal-retry-persist
        gpu-host-gl-refusal-retry-cycle
        PROPERTIES SKIP_RETURN_CODE 77
    )

    # The renderer and the same-process render server share one fence table.
    # Exercise that ownership without a device: it is a pure lifetime
    # contract, and losing it faults the GPU thread.
    uml_add_gpu_unit_test(
        gpu-virgl-fence-table-ownership
        uml_gpu_virgl_fence_table_tests
        virgl_fence_table_ownership_tests.cpp
        LIBRARIES UML::ThirdPartyVirglrenderer
        UNIT_DIRECTORY
    )

    # A context's socket reaches the renderer in a control message, where
    # Darwin's socket garbage collector can break it: the context's first blob
    # resource must still be made.
    uml_add_gpu_unit_test(
        gpu-venus-context-socket-handoff
        uml_gpu_venus_context_socket_tests
        venus_context_socket_tests.cpp
        LIBRARIES UML::ThirdPartyVirglrenderer
        VULKAN
        UNIT_DIRECTORY
        TIMEOUT 120
    )

    # A context that ends while its ring thread is inside a long command holds
    # up no other context, and its number is free at once.  No device.
    uml_add_gpu_unit_test(
        gpu-venus-context-ending
        uml_gpu_venus_context_ending_tests
        venus_context_ending_tests.cpp
        LIBRARIES UML::ThirdPartyVirglrenderer
        VULKAN
        UNIT_DIRECTORY
        TIMEOUT 240
    )

    uml_add_gpu_unit_test(
        gpu-transport-wire-ownership
        uml_gpu_transport_wire_tests
        vhost_user_message_tests.cpp
        LIBRARIES uml_gpu_transport_wire_stop_wait_test_variant uml_test_allocation_failure
        INCLUDES ${_uml_gpu_device_directory} ${CMAKE_CURRENT_SOURCE_DIR}
        UNIT_DIRECTORY
    )

    # Its own executable: the descriptor ceiling is process state, and filling
    # the file table would decide the outcome of anything sharing the process.
    uml_add_gpu_unit_test(
        gpu-transport-descriptor-ceiling
        uml_gpu_transport_ceiling_tests
        vhost_user_descriptor_ceiling_tests.cpp
        LIBRARIES uml_vhost_user_wire
        INCLUDES ${_uml_gpu_device_directory} ${CMAKE_CURRENT_SOURCE_DIR}
        UNIT_DIRECTORY
    )

    uml_add_gpu_unit_test(
        gpu-service-fd-ownership
        uml_gpu_service_fd_tests
        gpu_lifetime_tests.cpp
        in_process_service_testing.cpp
        in_process_service_lifetime_tests.cpp
        vhost_user_protocol_tests.cpp
        vhost_user_server_lifetime_tests.cpp
        LIBRARIES uml_gpu_service_test_variant uml_emulator_test_variant UML::MemorySharedBacking
        INCLUDES
            ${_uml_gpu_device_directory}
            ${CMAKE_CURRENT_SOURCE_DIR}
            ${PROJECT_SOURCE_DIR}/tests/unit/emulator
            ${PROJECT_SOURCE_DIR}/darwin
        UNIT_DIRECTORY
    )

    # The display outlives the guest's GPU connection: a VNC client stays
    # connected, and keeps its input, while the connection is replaced.
    uml_add_gpu_unit_test(
        gpu-display-outlives-connection
        uml_gpu_display_outlives_connection_tests
        display_outlives_connection_tests.cpp
        LIBRARIES uml_gpu_service
        INCLUDES
            ${_uml_gpu_device_directory}
            ${PROJECT_SOURCE_DIR}/darwin/device/vhost_user
            ${PROJECT_SOURCE_DIR}/darwin
            ${CMAKE_CURRENT_SOURCE_DIR}
        UNIT_DIRECTORY
    )
    # A host without a usable renderer skips it with status 77.
    set_tests_properties(gpu-display-outlives-connection PROPERTIES SKIP_RETURN_CODE 77)

    # The frame counters of the shipped service's display, read through the
    # service. A host without a usable renderer skips it with status 77.
    uml_add_gpu_unit_test(
        gpu-display-statistics
        uml_gpu_display_statistics_tests
        in_process_service_statistics_tests.cpp
        LIBRARIES uml_gpu_service
        INCLUDES
            ${_uml_gpu_device_directory}
            ${PROJECT_SOURCE_DIR}/darwin/device/vhost_user
            ${PROJECT_SOURCE_DIR}/darwin
            ${CMAKE_CURRENT_SOURCE_DIR}
        UNIT_DIRECTORY
    )
    set_tests_properties(gpu-display-statistics PROPERTIES SKIP_RETURN_CODE 77)

    # The capture and the hold of the guest's GPU: a held service answers a
    # capture at once, and the permission a capture takes is an entry of the
    # same request gate. A host without a usable renderer skips it with
    # status 77.
    uml_add_gpu_unit_test(
        gpu-service-capture-hold
        uml_gpu_service_capture_hold_tests
        in_process_service_capture_tests.cpp
        LIBRARIES uml_gpu_service
        INCLUDES
            ${_uml_gpu_device_directory}
            ${PROJECT_SOURCE_DIR}/darwin/device/vhost_user
            ${PROJECT_SOURCE_DIR}/darwin
            ${CMAKE_CURRENT_SOURCE_DIR}
        UNIT_DIRECTORY
    )
    set_tests_properties(gpu-service-capture-hold PROPERTIES SKIP_RETURN_CODE 77)

    uml_add_gpu_unit_test(
        gpu-service-stop-wake
        uml_gpu_service_stop_wake_tests
        in_process_service_stop_wake_tests.cpp
        in_process_service_testing.cpp
        LIBRARIES uml_gpu_service_slow_stop_test_variant
        INCLUDES
            ${_uml_gpu_device_directory}
            ${PROJECT_SOURCE_DIR}/darwin/device/vhost_user
            ${PROJECT_SOURCE_DIR}/darwin
            ${CMAKE_CURRENT_SOURCE_DIR}
        UNIT_DIRECTORY
    )

    # The service's part of the exit drain, with the transport test device in
    # place of the renderer: its threads never take the signals that end the
    # process, and an exit that began on the service's own thread is not waited
    # for from it. No GPU is used.
    uml_add_gpu_unit_test(
        gpu-service-exit-drain
        uml_gpu_service_exit_drain_tests
        in_process_service_exit_tests.cpp
        in_process_service_testing.cpp
        LIBRARIES uml_gpu_service_slow_stop_test_variant UML::DeviceGuestEnd
        INCLUDES
            ${_uml_gpu_device_directory}
            ${PROJECT_SOURCE_DIR}/darwin/device/vhost_user
            ${PROJECT_SOURCE_DIR}/darwin
            ${CMAKE_CURRENT_SOURCE_DIR}
        UNIT_DIRECTORY
    )

    # The private memory report: the device with a renderer that has a budget.
    uml_add_gpu_unit_test(
        gpu-device-memory-report
        uml_gpu_device_memory_report_tests
        virtio_gpu_device_memory_report_tests.cpp
        LIBRARIES uml_gpu_protocol_device_test_variant
        INCLUDES ${_uml_gpu_device_directory} ${CMAKE_CURRENT_SOURCE_DIR}
        UNIT_DIRECTORY
    )

    # The private colour extension: the EDID of a display with a wide-colour or
    # HDR capability (the fixture's path is the test's argument), and what the
    # device does with a guest's frame descriptions.
    add_executable(uml_gpu_edid_colour_tests edid_colour_tests.cpp)
    target_link_libraries(
        uml_gpu_edid_colour_tests
        PRIVATE
            uml_gpu_protocol_device_test_variant
            UML::GpuColourTestOptions
            uml_gpu_test_metal_shader_cache
    )
    target_include_directories(
        uml_gpu_edid_colour_tests
        PRIVATE ${_uml_gpu_device_directory} ${CMAKE_CURRENT_SOURCE_DIR}
    )
    uml_add_unit_test(NAME gpu-edid-colour
        COMMAND uml_gpu_edid_colour_tests
            ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/edid-base-blocks.txt
        LABELS gpu
        WORKING_DIRECTORY "${_uml_unit_binary_directory}"
    )

    uml_add_gpu_unit_test(
        gpu-scanout-description
        uml_gpu_scanout_description_tests
        virtio_gpu_device_colour_tests.cpp
        LIBRARIES uml_gpu_protocol_device_test_variant
        INCLUDES ${_uml_gpu_device_directory} ${CMAKE_CURRENT_SOURCE_DIR}
        UNIT_DIRECTORY
    )

    uml_add_gpu_unit_test(
        gpu-device-command-atomicity
        uml_gpu_device_atomicity_tests
        virtio_gpu_device_lifetime_tests.cpp
        LIBRARIES
            uml_gpu_protocol_device_test_variant
            uml_test_allocation_failure
            UML::PublishedFigures
        INCLUDES ${_uml_gpu_device_directory} ${CMAKE_CURRENT_SOURCE_DIR}
        UNIT_DIRECTORY
    )

    # The device as the iOS Simulator compiles it: Venus offered, and a
    # Venus blob's scanout copied from its host mapping.
    uml_add_gpu_unit_test(
        gpu-virtio-device-software-variant
        uml_gpu_device_software_variant_tests
        virtio_gpu_device_software_variant_tests.cpp
        LIBRARIES uml_gpu_protocol_device_software_test_variant
        INCLUDES ${_uml_gpu_device_directory} ${CMAKE_CURRENT_SOURCE_DIR}
        UNIT_DIRECTORY
    )

    # A guest's suspend with a fenced command still on the host: the device
    # keeps its context, and a driver that ends resets it.
    uml_add_gpu_unit_test(
        gpu-device-suspend-held-fence
        uml_gpu_device_suspend_tests
        virtio_gpu_suspend_tests.cpp
        LIBRARIES uml_gpu_server_device_test_variant
        INCLUDES ${_uml_gpu_device_directory} ${CMAKE_CURRENT_SOURCE_DIR}
        UNIT_DIRECTORY
    )

    # What a closed request gate does to a guest's commands while the guest
    # keeps running (Keep media playing): the commands that need no GPU are
    # answered at once, the device's own timers wait, and the debug log names
    # what waited.
    uml_add_gpu_unit_test(
        gpu-device-held-gate
        uml_gpu_device_held_gate_tests
        virtio_gpu_held_gate_tests.cpp
        LIBRARIES uml_gpu_server_device_test_variant
        INCLUDES
            ${_uml_gpu_device_directory}
            ${PROJECT_SOURCE_DIR}/darwin/device/vhost_user
            ${CMAKE_CURRENT_SOURCE_DIR}
        UNIT_DIRECTORY
    )

    # Which guest processes have a request waiting behind the closed gate,
    # which the application freezes until it opens: the contexts the gate
    # names, their owners, and when the set empties.
    uml_add_gpu_unit_test(
        gpu-device-held-waiters
        uml_gpu_device_held_waiters_tests
        virtio_gpu_held_waiters_tests.cpp
        LIBRARIES uml_gpu_server_device_test_variant
        INCLUDES
            ${_uml_gpu_device_directory}
            ${PROJECT_SOURCE_DIR}/darwin/device/vhost_user
            ${CMAKE_CURRENT_SOURCE_DIR}
        UNIT_DIRECTORY
    )

    # What the device keeps while the gate is closed and runs when it opens:
    # the commands it answers at once and the ones that wait, the spool's
    # order, bounds and discard, and the view a later command is checked
    # against.
    uml_add_gpu_unit_test(
        gpu-device-held-spool
        uml_gpu_device_held_spool_tests
        virtio_gpu_held_spool_tests.cpp
        LIBRARIES uml_gpu_server_device_test_variant
        INCLUDES
            ${_uml_gpu_device_directory}
            ${PROJECT_SOURCE_DIR}/darwin/device/vhost_user
            ${CMAKE_CURRENT_SOURCE_DIR}
        UNIT_DIRECTORY
    )

    # When the device polls the fences it holds for a guest: the timer starts
    # once the fence is held, backs off while it stays busy, and a Virgl poll
    # serves every Virgl context.
    uml_add_gpu_unit_test(
        gpu-device-fence-poll
        uml_gpu_device_fence_poll_tests
        gpu_fence_poll_tests.cpp
        LIBRARIES uml_gpu_server_device_test_variant
        INCLUDES ${_uml_gpu_device_directory} ${CMAKE_CURRENT_SOURCE_DIR}
        UNIT_DIRECTORY
    )

    # A flush of a Virgl scanout whose texture a context's driver thread has
    # not finished (a shader that another application compiles) does not wait
    # for it: the display keeps its picture, and the device's poll shows the
    # flushed one once the texture is ready.
    uml_add_gpu_unit_test(
        gpu-scanout-keep-last-while-compiling
        uml_gpu_scanout_keep_last_tests
        gpu_scanout_keep_last_tests.cpp
        LIBRARIES uml_gpu_server_device_test_variant
        INCLUDES
            ${_uml_gpu_device_directory}
            ${PROJECT_SOURCE_DIR}/darwin/device/vhost_user
            ${CMAKE_CURRENT_SOURCE_DIR}
        UNIT_DIRECTORY
    )

    # Which fences order a guest's commands: a Virgl fence on its context's own
    # timeline holds nothing behind it, a fence on the device's timeline
    # retires in order and holds the commands after it, and a Venus fence
    # still holds them.
    uml_add_gpu_unit_test(
        gpu-device-fence-timeline
        uml_gpu_device_fence_timeline_tests
        gpu_fence_timeline_tests.cpp
        LIBRARIES uml_gpu_server_device_test_variant
        INCLUDES ${_uml_gpu_device_directory} ${CMAKE_CURRENT_SOURCE_DIR}
        UNIT_DIRECTORY
    )

    # A Virgl context with several commands in flight on the host waits for its
    # fences before the server hands it another command, and the requests of
    # the other contexts run past what waits.
    uml_add_gpu_unit_test(
        gpu-device-park-busy-context
        uml_gpu_device_park_busy_context_tests
        gpu_park_busy_context_tests.cpp
        LIBRARIES uml_gpu_server_device_test_variant
        INCLUDES ${_uml_gpu_device_directory} ${CMAKE_CURRENT_SOURCE_DIR}
        UNIT_DIRECTORY
    )

    # When the transport asks the device which features it offers: for
    # GET_FEATURES and SET_FEATURES, and for no other message, whose reads of
    # the host's graphics memory the answer would repeat.
    uml_add_gpu_unit_test(
        gpu-device-offered-features
        uml_gpu_device_offered_features_tests
        gpu_offered_features_tests.cpp
        LIBRARIES uml_gpu_server_device_test_variant
        INCLUDES ${_uml_gpu_device_directory} ${CMAKE_CURRENT_SOURCE_DIR}
        UNIT_DIRECTORY
    )
endif()

if(TARGET uml_gpu_display)
    # The decisions of the 120 Hz display link: a state machine, no clock.
    uml_add_gpu_unit_test(
        gpu-present-pacer
        uml_gpu_present_pacer_tests
        present_pacer_tests.cpp
        LIBRARIES uml_gpu_display
        UNIT_DIRECTORY
    )

    # The sizes whose 120 Hz mode the EDID can state, against the table that
    # the application's offer reads too (the fixture's path is the test's
    # argument, so the file has one copy).
    add_executable(uml_gpu_edid_timing_tests edid_timing_tests.cpp)
    target_link_libraries(uml_gpu_edid_timing_tests PRIVATE uml_gpu_display)
    uml_add_unit_test(NAME gpu-edid-timing
        COMMAND uml_gpu_edid_timing_tests
            ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/edid-120hz-sizes.txt
        LABELS gpu
    )

    # The resize path's objects come from the shipped display library.
    uml_add_gpu_unit_test(
        gpu-display-resize
        uml_gpu_display_resize_tests
        display_resize_tests.cpp
        LIBRARIES uml_gpu_display uml_test_allocation_failure
        UNIT_DIRECTORY
    )

    uml_add_gpu_unit_test(
        gpu-vnc-lifetime
        uml_gpu_vnc_lifetime_tests
        vnc_display_lifetime_tests.cpp
        vnc_display_metal_testing.mm
        vnc_display_testing.cpp
        LIBRARIES uml_gpu_display_test_variant "-framework Foundation" "-framework Metal"
        UNIT_DIRECTORY
    )

    # What a display makes of a frame's description (Display P3, sRGB or
    # neither), and the gamut map of a Display P3 frame onto sRGB against a
    # table derived from the published primaries; CoreGraphics' own
    # conversion is its cross-check. Neither needs a Metal device.
    uml_add_gpu_unit_test(
        gpu-frame-colour
        uml_gpu_frame_colour_tests
        frame_colour_tests.cpp
        LIBRARIES uml_gpu_display
    )
    add_executable(uml_gpu_gamut_map_tests gamut_map_tests.mm)
    target_link_libraries(
        uml_gpu_gamut_map_tests
        PRIVATE
            uml_gpu_display
            uml_gpu_test_metal_shader_cache
            "-framework CoreFoundation"
            "-framework CoreGraphics"
    )
    uml_add_unit_test(NAME gpu-gamut-map
        COMMAND uml_gpu_gamut_map_tests
            ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/p3-to-srgb.txt
        LABELS gpu
        WORKING_DIRECTORY "${_uml_unit_binary_directory}"
    )

    # The 10-bit scanout's rule, words and framebuffer, against a table that
    # its generator derives in exact arithmetic. No Metal device.
    add_executable(uml_gpu_ten_bit_tests ten_bit_tests.cpp)
    target_link_libraries(
        uml_gpu_ten_bit_tests
        PRIVATE uml_gpu_display uml_gpu_test_metal_shader_cache
    )
    uml_add_unit_test(NAME gpu-ten-bit
        COMMAND uml_gpu_ten_bit_tests
            ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/ten-bit.txt
        LABELS gpu
        WORKING_DIRECTORY "${_uml_unit_binary_directory}"
    )
    # The capture writer's PNG files decode in ImageIO with the frame's own
    # profile and exactly its codes. It needs no Metal device.
    uml_add_gpu_unit_test(
        gpu-capture-writer
        uml_gpu_capture_writer_tests
        capture_writer_tests.mm
        LIBRARIES
            uml_gpu_display
            "-framework CoreFoundation"
            "-framework CoreGraphics"
            "-framework ImageIO"
            compression
        UNIT_DIRECTORY
    )

    # Which textures the scanout pass binds, and the format it draws a scanout
    # in. The textures are stand-ins that answer the properties the rule reads;
    # no Metal device is opened.
    uml_add_gpu_unit_test(
        gpu-scanout-pass-binding
        uml_gpu_scanout_pass_binding_tests
        scanout_pass_binding_tests.mm
        LIBRARIES uml_gpu_display "-framework Foundation" "-framework Metal"
        UNIT_DIRECTORY
    )

    # This one links the shipped display library rather than a test variant,
    # so it also answers whether the product was built with the native Metal
    # readback that a Venus scanout has no alternative to.
    if(UML_TARGET_MACOS)
        uml_add_gpu_unit_test(
            gpu-vnc-product-readback
            uml_gpu_vnc_product_tests
            vnc_display_product_tests.mm
            LIBRARIES uml_gpu_display "-framework Foundation" "-framework Metal"
            UNIT_DIRECTORY
        )

        # The shipped display must return when the guest finishes while a
        # menu is open. It needs a window server session and skips without
        # one.
        uml_add_gpu_unit_test(
            gpu-native-display-menu-teardown
            uml_gpu_native_display_menu_teardown_tests
            native_display_menu_teardown_tests.mm
            LIBRARIES uml_gpu_display "-framework AppKit" "-framework CoreGraphics"
            INCLUDES ${_uml_gpu_device_directory}
            UNIT_DIRECTORY
            TIMEOUT 90
        )
        set_tests_properties(gpu-native-display-menu-teardown PROPERTIES SKIP_RETURN_CODE 77)

        # The native presenter must scale a scanout whose size or rectangle
        # differs from its framebuffer. It draws into an offscreen view and
        # skips on a host without a Metal device or offscreen drawables.
        uml_add_gpu_unit_test(
            gpu-native-metal-presentation
            uml_gpu_metal_presentation_tests
            metal_presentation_tests.mm
            LIBRARIES
                uml_gpu_display
                "-framework AppKit"
                "-framework CoreVideo"
                "-framework IOSurface"
                "-framework Metal"
                "-framework MetalKit"
                "-framework QuartzCore"
            INCLUDES ${_uml_gpu_device_directory}
            UNIT_DIRECTORY
            TIMEOUT 90
        )
        set_tests_properties(gpu-native-metal-presentation PROPERTIES SKIP_RETURN_CODE 77)

        # A frame of ten bits a channel reaches the glass with its ten bits
        # on every path, a capture of it keeps them (as words and as a 16-bit
        # PNG read from the file's own bytes), an 8-bit frame is unchanged,
        # and what stays at 8 bits is rounded once. Draws into a view and a
        # layer; skips on a host with no Metal device or no drawables.
        uml_add_gpu_unit_test(
            gpu-native-ten-bit-presentation
            uml_gpu_ten_bit_presentation_tests
            ten_bit_presentation_tests.mm
            LIBRARIES
                uml_gpu_display
                "-framework AppKit"
                "-framework CoreGraphics"
                "-framework CoreVideo"
                "-framework ImageIO"
                "-framework IOSurface"
                "-framework Metal"
                "-framework MetalKit"
                "-framework QuartzCore"
                compression
            INCLUDES ${_uml_gpu_device_directory}
            UNIT_DIRECTORY
            TIMEOUT 120
        )
        set_tests_properties(gpu-native-ten-bit-presentation PROPERTIES SKIP_RETURN_CODE 77)

        # A native presentation takes only a scanout texture the scanout pass
        # binds, and a readback that draws a scanout draws ten bits only for a
        # scanout the guest declared in a 10-bit format. Nothing is drawn into
        # a view; it skips on a host with no Metal device.
        uml_add_gpu_unit_test(
            gpu-scanout-pass-device
            uml_gpu_scanout_pass_device_tests
            scanout_pass_device_tests.mm
            LIBRARIES uml_gpu_display "-framework Foundation" "-framework Metal"
            INCLUDES ${_uml_gpu_device_directory}
            UNIT_DIRECTORY
            TIMEOUT 90
        )
        set_tests_properties(gpu-scanout-pass-device PROPERTIES SKIP_RETURN_CODE 77)

        # The one-shot capture of the presentation's newest frame, as the
        # guest's own pixels and as the view's, which must be the very bytes a
        # draw into an offscreen view leaves. It skips like the presentation
        # test.
        uml_add_gpu_unit_test(
            gpu-metal-capture
            uml_gpu_metal_capture_tests
            metal_capture_tests.mm
            LIBRARIES
                uml_gpu_display
                "-framework AppKit"
                "-framework CoreVideo"
                "-framework Metal"
                "-framework MetalKit"
                "-framework QuartzCore"
            INCLUDES ${_uml_gpu_device_directory}
            UNIT_DIRECTORY
            TIMEOUT 90
        )
        set_tests_properties(gpu-metal-capture PROPERTIES SKIP_RETURN_CODE 77)

        # A scanout capture whose command buffer fails ends as failed at once,
        # and the next one is taken. The GPU does not fail on demand, so this
        # links the test variant of the display library, whose readback can be
        # told to find its next command buffers failed.
        uml_add_gpu_unit_test(
            gpu-metal-capture-failure
            uml_gpu_metal_capture_failure_tests
            metal_capture_failure_tests.mm
            vnc_display_testing.cpp
            LIBRARIES
                uml_gpu_display_test_variant
                "-framework AppKit"
                "-framework CoreVideo"
                "-framework Metal"
                "-framework MetalKit"
                "-framework QuartzCore"
            INCLUDES ${_uml_gpu_device_directory}
            UNIT_DIRECTORY
            TIMEOUT 90
        )
        set_tests_properties(gpu-metal-capture-failure PROPERTIES SKIP_RETURN_CODE 77)

        # A capture ends with its display: once the presentation's shutdown
        # has returned, no capture allocates or commits anything, whichever
        # step its own thread had reached. Links the test variant of the
        # display library, whose capture steps a test can hold.
        uml_add_gpu_unit_test(
            gpu-metal-capture-shutdown
            uml_gpu_metal_capture_shutdown_tests
            metal_capture_shutdown_tests.mm
            vnc_display_testing.cpp
            LIBRARIES
                uml_gpu_display_test_variant
                "-framework AppKit"
                "-framework CoreVideo"
                "-framework Metal"
                "-framework MetalKit"
                "-framework QuartzCore"
            INCLUDES ${_uml_gpu_device_directory}
            UNIT_DIRECTORY
            TIMEOUT 90
        )
        set_tests_properties(gpu-metal-capture-shutdown PROPERTIES SKIP_RETURN_CODE 77)

        # A capture is busy until its file is written: the next is refused as
        # busy while the encoder of the first is held, and taken after. Links
        # the test variant of the display library, whose capture steps a test
        # can hold.
        uml_add_gpu_unit_test(
            gpu-metal-capture-file
            uml_gpu_metal_capture_file_tests
            metal_capture_file_tests.mm
            vnc_display_testing.cpp
            LIBRARIES
                uml_gpu_display_test_variant
                "-framework AppKit"
                "-framework CoreVideo"
                "-framework Metal"
                "-framework MetalKit"
                "-framework QuartzCore"
            INCLUDES ${_uml_gpu_device_directory}
            UNIT_DIRECTORY
            TIMEOUT 90
        )
        set_tests_properties(gpu-metal-capture-file PROPERTIES SKIP_RETURN_CODE 77)

        # The windowless display (DisplayMode::offscreen) that measurement
        # runs use for the memory a view and Picture in Picture take on an
        # iPad. It skips on a host without a Metal device or without
        # drawables for a layer outside any window.
        uml_add_gpu_unit_test(
            gpu-offscreen-display
            uml_gpu_offscreen_display_tests
            offscreen_display_tests.mm
            LIBRARIES
                uml_gpu_display
                "-framework CoreFoundation"
                "-framework CoreGraphics"
                "-framework ImageIO"
                "-framework Metal"
            INCLUDES ${_uml_gpu_device_directory}
            UNIT_DIRECTORY
            TIMEOUT 120
        )
        set_tests_properties(gpu-offscreen-display PROPERTIES SKIP_RETURN_CODE 77)
    endif()
endif()

unset(_uml_unit_binary_directory)
unset(_uml_gpu_device_directory)
unset(_uml_host_gl_libraries)
