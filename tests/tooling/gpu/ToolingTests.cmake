# SPDX-License-Identifier: GPL-2.0-or-later

uml_add_tooling_test(
    NAME vulkan-probe-guest-safety
    COMMAND ${Python3_EXECUTABLE}
        ${PROJECT_SOURCE_DIR}/tests/tooling/gpu/test_run_vulkan_probe.py
    LABELS gpu;vulkan;rootfs
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME gpu-guest-rootfs-safety
    COMMAND ${Python3_EXECUTABLE}
        ${PROJECT_SOURCE_DIR}/tests/tooling/gpu/test_run_gpu_guest.py
    LABELS gpu
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME gpu-guest-process-ownership-safety
    COMMAND ${Python3_EXECUTABLE}
        ${PROJECT_SOURCE_DIR}/tests/tooling/gpu/test_guest_process.py
    LABELS gpu;cts
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME vk-gl-cts-campaign-safety
    COMMAND ${Python3_EXECUTABLE}
        ${PROJECT_SOURCE_DIR}/tests/tooling/gpu/test_run_vk_gl_cts.py
    LABELS gpu;cts;rootfs
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME opengl-cts-plan-safety
    COMMAND ${Python3_EXECUTABLE}
        ${PROJECT_SOURCE_DIR}/tests/tooling/gpu/test_opengl_cts_plan.py
    LABELS gpu;cts;rootfs
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME gles-cts-plan-safety
    COMMAND ${Python3_EXECUTABLE}
        ${PROJECT_SOURCE_DIR}/tests/tooling/gpu/test_gles_cts_plan.py
    LABELS gpu;cts;rootfs
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME graphics-cts-pool-safety
    COMMAND ${Python3_EXECUTABLE}
        ${PROJECT_SOURCE_DIR}/tests/tooling/gpu/test_graphics_cts_campaign.py
    LABELS gpu;cts;vulkan;rootfs
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME vulkan-cts-campaign-safety
    COMMAND ${Python3_EXECUTABLE}
        ${PROJECT_SOURCE_DIR}/tests/tooling/gpu/test_run_vk_cts.py
    LABELS gpu;cts;vulkan;rootfs
    TIMEOUT 240
)

uml_add_tooling_test(
    NAME cts-shard-resumption-safety
    COMMAND ${Python3_EXECUTABLE}
        ${PROJECT_SOURCE_DIR}/tests/tooling/gpu/test_cts_shard_resilience.py
    LABELS gpu;cts;vulkan
    TIMEOUT 180
)

uml_add_tooling_test(
    NAME vulkan-guest-rootfs-safety
    COMMAND ${Python3_EXECUTABLE}
        ${PROJECT_SOURCE_DIR}/tests/tooling/gpu/test_vulkan_guest_rootfs.py
    LABELS gpu;cts;vulkan;rootfs
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME kde-vnc-launcher-options
    COMMAND ${Python3_EXECUTABLE}
        ${PROJECT_SOURCE_DIR}/tests/tooling/gpu/test_boot_kde_vnc.py
    LABELS gpu;vnc
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME chromium-webgl-aquarium-metrics
    COMMAND ${Python3_EXECUTABLE}
        ${PROJECT_SOURCE_DIR}/tests/tooling/gpu/test_run_chromium_webgl.py
    LABELS gpu;webgl
    TIMEOUT 240
)

# The colour lab switches (the guest's wide-colour argument, the display's
# colour test options) reach no application a user can start: the runtime
# reserves the argument, the product trees, packaging scripts and presets name
# none of them or build the test launcher, the CMake wiring gives the options
# to a TEST_ONLY launcher alone, and no install or package rule exists for it.
uml_add_tooling_test(
    NAME product-colour-lab-unreachable
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/gpu/test_product_colour_lab.py
        ${PROJECT_SOURCE_DIR}
    LABELS gpu;kernarium
    TIMEOUT 60
)

# The 10-bit scanout's table (the rounding rule, the words and the 10-bit
# Display P3 map of ten_bit_tests.cpp) is what its generator writes, derived
# there in exact arithmetic.
uml_add_tooling_test(
    NAME gpu-ten-bit-fixture-current
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/gpu/generate_ten_bit.py
        --check ${PROJECT_SOURCE_DIR}/tests/unit/gpu/fixtures/ten-bit.txt
    LABELS gpu
    TIMEOUT 60
)

# The Display P3 to sRGB fixture of the gamut map's unit test is what its
# generator writes: the expected codes are derived there, in exact arithmetic.
uml_add_tooling_test(
    NAME gpu-p3-to-srgb-fixture-current
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/gpu/generate_p3_to_srgb.py
        --check ${PROJECT_SOURCE_DIR}/tests/unit/gpu/fixtures/p3-to-srgb.txt
    LABELS gpu
    TIMEOUT 60
)

uml_add_tooling_test(
    NAME vulkan-clipped-count
    COMMAND ${Python3_EXECUTABLE}
        ${PROJECT_SOURCE_DIR}/tests/tooling/gpu/test_vk_clipped_count.py
    LABELS gpu;vulkan
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME vulkan-image-copy
    COMMAND ${Python3_EXECUTABLE}
        ${PROJECT_SOURCE_DIR}/tests/tooling/gpu/test_vk_image_copy.py
    LABELS gpu;vulkan
    TIMEOUT 180
)

uml_add_tooling_test(
    NAME vulkan-accel-build
    COMMAND ${Python3_EXECUTABLE}
        ${PROJECT_SOURCE_DIR}/tests/tooling/gpu/test_vk_accel_build.py
    LABELS gpu;vulkan
    TIMEOUT 180
)

uml_add_tooling_test(
    NAME vulkan-deferred-release
    COMMAND ${Python3_EXECUTABLE}
        ${PROJECT_SOURCE_DIR}/tests/tooling/gpu/test_vk_deferred_release.py
    LABELS gpu;vulkan
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME vulkan-image-range
    COMMAND ${Python3_EXECUTABLE}
        ${PROJECT_SOURCE_DIR}/tests/tooling/gpu/test_vk_image_range.py
    LABELS gpu;vulkan
    TIMEOUT 180
)
