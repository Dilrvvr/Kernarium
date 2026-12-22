# SPDX-License-Identifier: GPL-2.0-or-later

uml_add_tooling_test(
    NAME dependency-source-preparer
    COMMAND ${PROJECT_SOURCE_DIR}/tests/tooling/dependencies/test_prepare.sh
    LABELS dependency
    # The paired Vulkan coverage prepares two further fixture repositories and
    # replays their series through several rejection cases.
    TIMEOUT 1200
)

uml_add_tooling_test(
    NAME dependency-patch-regenerator
    COMMAND ${PROJECT_SOURCE_DIR}/tests/tooling/dependencies/test_rebase_patches.sh
    LABELS dependency
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME dependency-build-manifest
    COMMAND ${PROJECT_SOURCE_DIR}/tests/tooling/dependencies/test_build_manifest.sh
    LABELS dependency
    # Six manifest checks each authenticate every generated patch byte, and the
    # experimental Vulkan product adds two large series to that inventory.
    TIMEOUT 180
)

uml_add_tooling_test(
    NAME dependency-product-manifest-verifier
    COMMAND ${CMAKE_COMMAND}
        -DVERIFY_SCRIPT=${PROJECT_SOURCE_DIR}/dependencies/cmake/VerifyManifestProduct.cmake
        -P ${PROJECT_SOURCE_DIR}/tests/tooling/dependencies/test_manifest_product_verifier.cmake
    LABELS dependency
    TIMEOUT 30
)

uml_add_tooling_test(
    NAME dependency-prefix-verifier
    COMMAND ${PROJECT_SOURCE_DIR}/tests/tooling/dependencies/test_verify_prefix.sh
    LABELS dependency
    TIMEOUT 600
)

uml_add_tooling_test(
    NAME dependency-prefix-publisher
    COMMAND ${PROJECT_SOURCE_DIR}/tests/tooling/dependencies/test_publish_prefix.sh
    LABELS dependency
    TIMEOUT 30
)

uml_add_tooling_test(
    NAME dependency-apple-gpu-vulkan-prefix-verifier
    COMMAND ${PROJECT_SOURCE_DIR}/tests/tooling/dependencies/test_verify_apple_gpu_vulkan_prefix.sh
    LABELS dependency gpu
    TIMEOUT 450
)

uml_add_tooling_test(
    NAME dependency-apple-gpu-software-prefix-verifier
    COMMAND ${PROJECT_SOURCE_DIR}/tests/tooling/dependencies/test_verify_apple_gpu_software_prefix.sh
    LABELS dependency gpu
    TIMEOUT 300
)

uml_add_tooling_test(
    NAME dependency-ios-network-prefix-verifier
    COMMAND ${PROJECT_SOURCE_DIR}/tests/tooling/dependencies/test_verify_ios_network_prefix.sh
    LABELS dependency
    TIMEOUT 120
)

# A builder compiles the tree its verification accepted, not a working
# directory with edits Git status cannot see.
uml_add_tooling_test(
    NAME dependency-stage-source-tree
    COMMAND ${PROJECT_SOURCE_DIR}/tests/tooling/dependencies/test_stage_source_tree.sh
    LABELS dependency
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME dependency-ios-x86-builder
    COMMAND ${PROJECT_SOURCE_DIR}/tests/tooling/dependencies/test_build_ios_x86.sh
    LABELS dependency
    TIMEOUT 300
)
set_tests_properties(dependency-ios-x86-builder PROPERTIES SKIP_RETURN_CODE 77)

# Each shard runs every COUNTth check of the script (--shard INDEX/COUNT).
set(_ios_x86_prefix_verifier_shards 4)
math(EXPR _ios_x86_prefix_verifier_last "${_ios_x86_prefix_verifier_shards} - 1")
foreach(_shard RANGE ${_ios_x86_prefix_verifier_last})
    math(EXPR _number "${_shard} + 1")
    uml_add_tooling_test(
        NAME dependency-ios-x86-prefix-verifier-shard${_number}
        COMMAND ${PROJECT_SOURCE_DIR}/tests/tooling/dependencies/test_verify_ios_x86_prefix.sh
            --shard ${_shard}/${_ios_x86_prefix_verifier_shards}
        LABELS dependency
        TIMEOUT 120
    )
endforeach()

uml_add_tooling_test(
    NAME dependency-kernel-host-tools-prefix-verifier
    COMMAND ${PROJECT_SOURCE_DIR}/tests/tooling/dependencies/test_verify_kernel_host_tools_prefix.sh
    LABELS dependency
    TIMEOUT 60
)

uml_add_tooling_test(
    NAME dependency-lint-tools-manifest
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/dependencies/test_lint_tools_manifest.py
        --mode manifest
    LABELS dependency
    TIMEOUT 60
)

uml_add_tooling_test(
    NAME dependency-lint-tools-prefix-verifier
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/dependencies/test_lint_tools_manifest.py
        --mode verifier --cmake ${CMAKE_COMMAND}
    LABELS dependency
    TIMEOUT 60
)

uml_add_tooling_test(
    NAME dependency-lint-tools-builder
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/dependencies/test_lint_tools_manifest.py
        --mode builder --cmake ${CMAKE_COMMAND}
    LABELS dependency
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME dependency-runtime-closure
    COMMAND ${PROJECT_SOURCE_DIR}/tests/tooling/dependencies/test_verify_runtime_dependencies.sh
    LABELS dependency
    TIMEOUT 90
)

uml_add_tooling_test(
    NAME dependency-verify-read-only
    COMMAND ${PROJECT_SOURCE_DIR}/tests/tooling/dependencies/test_verify_read_only.sh
    LABELS dependency
    # Four refused builds each validate the dependency manifest first.
    TIMEOUT 900
)

uml_add_tooling_test(
    NAME dependency-relative-paths
    COMMAND ${PROJECT_SOURCE_DIR}/tests/tooling/dependencies/test_relative_paths.sh
    LABELS dependency
    TIMEOUT 60
)

uml_add_tooling_shards(
    NAME dependency-kosmickrisp-spirv
    SCRIPT ${PROJECT_SOURCE_DIR}/tests/tooling/dependencies/test_kosmickrisp_spirv.py
    COUNT 2
    LABELS dependency gpu
    TIMEOUT 60
)

# The full comparison ships a checkout of the committed Mesa series to the
# named Debian build host, rebuilds mesa_clc there and compiles both blobs
# again, so it registers only when that host is named.
if(UML_KOSMICKRISP_SPIRV_BUILD_HOST)
    if(NOT UML_KOSMICKRISP_SPIRV_MESA_SOURCE)
        set(UML_KOSMICKRISP_SPIRV_MESA_SOURCE "${PROJECT_SOURCE_DIR}/external/sources/mesa")
    endif()
    uml_add_tooling_test(
        NAME dependency-kosmickrisp-spirv-regeneration
        COMMAND ${Python3_EXECUTABLE}
            ${PROJECT_SOURCE_DIR}/dependencies/kosmickrisp-spirv/generate.py
            verify --source ${UML_KOSMICKRISP_SPIRV_MESA_SOURCE}
            --host ${UML_KOSMICKRISP_SPIRV_BUILD_HOST}
        LABELS dependency gpu
        TIMEOUT 3600
    )
endif()
