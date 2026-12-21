# SPDX-License-Identifier: GPL-2.0-or-later

# The ahead-of-time component against a running Android guest: workloads of
# the covered library families and the guest probe, with the component off
# and on (run_aot_guest.py). It builds probes against the release it boots
# and uses either a generated framework or one wrapping an artifact.
get_property(_uml_aot_release GLOBAL PROPERTY UML_AOT_GUEST_RELEASE_DIR)
if(_uml_aot_release AND TARGET uml_arm64_aot_framework AND TARGET uml-darwin-android17)
    get_property(_uml_aot_root GLOBAL PROPERTY UML_AOT_GUEST_ROOT)
    cmake_path(GET _uml_aot_root PARENT_PATH _uml_aot_guest_image)
    set(_uml_aot_image_inputs uml_aot_guest_image "${_uml_aot_guest_image}/identity.json")

    # The probe is built for Android arm64 against the image's own libc.so and
    # libz.so, with no headers and no runtime of its own.
    set(_uml_aot_probe ${CMAKE_CURRENT_BINARY_DIR}/libaotprobe.so)
    add_custom_command(
        OUTPUT ${_uml_aot_probe}
        COMMAND
            ${CMAKE_CXX_COMPILER} --target=aarch64-linux-android30 -std=c++20 -O1 -fPIC
            -ffreestanding -fno-exceptions -fno-rtti -fno-builtin -nostdlib -nostdinc++ -fuse-ld=lld
            -shared -Wall -Wextra -Werror -Wl,-soname,libaotprobe.so -Wl,--no-undefined
            -Wl,-z,max-page-size=16384 ${CMAKE_CURRENT_SOURCE_DIR}/aot_guest_probe.cpp
            -L${_uml_aot_root}/system/lib64/bootstrap -L${_uml_aot_root}/system/lib64 -lc -ldl -lz
            -o ${_uml_aot_probe}
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/aot_guest_probe.cpp ${_uml_aot_image_inputs}
        COMMENT "Building the AOT guest probe"
        VERBATIM
    )
    add_custom_target(uml-aot-guest-probe DEPENDS ${_uml_aot_probe})
    add_dependencies(integration-test-binaries uml-aot-guest-probe)

    # The debug program is built the same way, against libc.so and libz.so.
    set(_uml_aot_debug ${CMAKE_CURRENT_BINARY_DIR}/libaotdebug.so)
    add_custom_command(
        OUTPUT ${_uml_aot_debug}
        COMMAND
            ${CMAKE_CXX_COMPILER} --target=aarch64-linux-android30 -std=c++20 -O1 -fPIC
            -ffreestanding -fno-exceptions -fno-rtti -fno-builtin -nostdlib -nostdinc++ -fuse-ld=lld
            -shared -Wall -Wextra -Werror -Wl,-soname,libaotdebug.so -Wl,--no-undefined
            -Wl,-z,max-page-size=16384 ${CMAKE_CURRENT_SOURCE_DIR}/aot_guest_debug.cpp
            -L${_uml_aot_root}/system/lib64/bootstrap -L${_uml_aot_root}/system/lib64 -lc -ldl -lz
            -o ${_uml_aot_debug}
        DEPENDS
            ${CMAKE_CURRENT_SOURCE_DIR}/aot_guest_debug.cpp
            ${CMAKE_CURRENT_SOURCE_DIR}/guest_records.hpp
            ${_uml_aot_image_inputs}
        COMMENT "Building the AOT guest debug program"
        VERBATIM
    )
    add_custom_target(uml-aot-guest-debug DEPENDS ${_uml_aot_debug})
    add_dependencies(integration-test-binaries uml-aot-guest-debug)

    # The share program is built the same way, against libc.so and libz.so.
    set(_uml_aot_share ${CMAKE_CURRENT_BINARY_DIR}/libaotshare.so)
    add_custom_command(
        OUTPUT ${_uml_aot_share}
        COMMAND
            ${CMAKE_CXX_COMPILER} --target=aarch64-linux-android30 -std=c++20 -O1 -fPIC
            -ffreestanding -fno-exceptions -fno-rtti -fno-builtin -nostdlib -nostdinc++ -fuse-ld=lld
            -shared -Wall -Wextra -Werror -Wl,-soname,libaotshare.so -Wl,--no-undefined
            -Wl,-z,max-page-size=16384 ${CMAKE_CURRENT_SOURCE_DIR}/aot_guest_share.cpp
            -L${_uml_aot_root}/system/lib64/bootstrap -L${_uml_aot_root}/system/lib64 -lc -ldl -lz
            -o ${_uml_aot_share}
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/aot_guest_share.cpp ${_uml_aot_image_inputs}
        COMMENT "Building the AOT guest share program"
        VERBATIM
    )
    add_custom_target(uml-aot-guest-share DEPENDS ${_uml_aot_share})
    add_dependencies(integration-test-binaries uml-aot-guest-share)

    # The illegal-instruction program is built the same way, against libc.so.
    set(_uml_aot_illegal ${CMAKE_CURRENT_BINARY_DIR}/libaotillegal.so)
    add_custom_command(
        OUTPUT ${_uml_aot_illegal}
        COMMAND
            ${CMAKE_CXX_COMPILER} --target=aarch64-linux-android30 -std=c++20 -O1 -fPIC
            -ffreestanding -fno-exceptions -fno-rtti -fno-builtin -nostdlib -nostdinc++ -fuse-ld=lld
            -shared -Wall -Wextra -Werror -Wl,-soname,libaotillegal.so -Wl,--no-undefined
            -Wl,-z,max-page-size=16384 ${CMAKE_CURRENT_SOURCE_DIR}/aot_guest_illegal.cpp
            -L${_uml_aot_root}/system/lib64/bootstrap -L${_uml_aot_root}/system/lib64 -lc -ldl -o
            ${_uml_aot_illegal}
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/aot_guest_illegal.cpp ${_uml_aot_image_inputs}
        COMMENT "Building the AOT guest illegal-instruction program"
        VERBATIM
    )
    add_custom_target(uml-aot-guest-illegal DEPENDS ${_uml_aot_illegal})
    add_dependencies(integration-test-binaries uml-aot-guest-illegal)

    set(_uml_aot_media ${CMAKE_CURRENT_BINARY_DIR}/libaotmedia.so)
    add_custom_command(
        OUTPUT ${_uml_aot_media}
        COMMAND
            ${CMAKE_CXX_COMPILER} --target=aarch64-linux-android30 -std=c++20 -O1 -fPIC
            -ffreestanding -fno-exceptions -fno-rtti -fno-builtin -nostdlib -nostdinc++ -fuse-ld=lld
            -shared -Wall -Wextra -Werror -Wl,-soname,libaotmedia.so -Wl,--no-undefined
            -Wl,-z,max-page-size=16384 ${CMAKE_CURRENT_SOURCE_DIR}/aot_guest_media.cpp
            -L${_uml_aot_root}/system/lib64/bootstrap -L${_uml_aot_root}/system/lib64 -lc -ldl
            -lmediandk -lbinder_ndk -o ${_uml_aot_media}
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/aot_guest_media.cpp ${_uml_aot_image_inputs}
        COMMENT "Building the AOT guest media program"
        VERBATIM
    )
    add_custom_target(uml-aot-guest-media DEPENDS ${_uml_aot_media})
    add_dependencies(integration-test-binaries uml-aot-guest-media)
    set(_uml_aot_media_args
        --media-program
        "${_uml_aot_media}"
        --media-clips
        "${CMAKE_CURRENT_SOURCE_DIR}/media"
    )

    set(_uml_aot_diagnostics_args)
    if(UML_AOT_DIAGNOSTICS)
        get_property(_uml_aot_manifest GLOBAL PROPERTY UML_AOT_MANIFEST)
        get_property(_uml_aot_boot_code GLOBAL PROPERTY UML_AOT_BOOT_CODE)
        # Libraries the workloads and the booted system run, and the boot
        # image's compiled code that every Java process runs when the
        # framework translates it. A file the framework carries from two
        # places (libc.so, linker64, libcrypto.so) is named by a path tail
        # for each copy. Not named: the software decoders (starting the guest
        # enters them only as they load) and the libraries these workloads
        # never reach (dex2oat64, the virtio Vulkan driver, both liblzma).
        set(_uml_aot_expect_entered
            bionic/libc.so,bootstrap/libc.so,com.android.runtime/bin/linker64,bootstrap/linker64,libart.so,libhwui.so,venus_gallium_dri.so,surfaceflinger,system/lib64/libcrypto.so,com.android.conscrypt/lib64/libcrypto.so,com.android.conscrypt/lib64/libssl.so,com.android.conscrypt/lib64/libjavacrypto.so,com.android.art/lib64/liblz4.so,libpcre2.so,libbinder.so,libz.so
        )
        if(_uml_aot_boot_code)
            string(
                APPEND _uml_aot_expect_entered
                ,boot.oat,boot-framework.oat,boot-core-libart.oat,boot-core-icu4j.oat
            )
        endif()
        set(_uml_aot_diagnostics_args
            --diagnostics
            --manifest
            ${_uml_aot_manifest}
            --media-counterparts
            "${CMAKE_CURRENT_SOURCE_DIR}/media/counterparts.tsv"
            --expect-entered
            ${_uml_aot_expect_entered}
        )
    endif()
    get_property(_uml_aot_artifact GLOBAL PROPERTY UML_AOT_ARTIFACT_DIR)
    set(_uml_aot_framework_args
        --framework
        "$<TARGET_FILE_DIR:uml-darwin-android17>/Frameworks/UmlArm64Aot.framework/UmlArm64Aot"
    )
    if(_uml_aot_artifact)
        list(APPEND _uml_aot_framework_args --candidate-artifact "${_uml_aot_artifact}")
        # The installed default also needs artifact residency checks. Only
        # an explicit candidate and release constitute a qualification.
        if(UML_AOT_ARTIFACT AND UML_AOT_GUEST_RELEASE)
            list(APPEND _uml_aot_framework_args --qualify)
        endif()
    endif()
    uml_add_integration_test(
        NAME aot-guest-workloads
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_aot_guest.py
            --release "${_uml_aot_release}"
            --emulator $<TARGET_FILE:uml-darwin-android17>
            --probe ${_uml_aot_probe}
            --debug-program ${_uml_aot_debug}
            --share-program ${_uml_aot_share}
            ${_uml_aot_media_args}
            ${_uml_aot_framework_args}
            ${_uml_aot_diagnostics_args}
        LABELS guest;boot;android;aot
        TIMEOUT 3600
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
    # The same three boots on the JIT engine: the component entered from the
    # JIT's dispatch must leave the same digests, the same libraries entered
    # and the same stack budget.
    uml_add_integration_test(
        NAME aot-guest-workloads-jit
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_aot_guest.py
            --release "${_uml_aot_release}"
            --emulator $<TARGET_FILE:uml-darwin-android17>
            --probe ${_uml_aot_probe}
            --debug-program ${_uml_aot_debug}
            --share-program ${_uml_aot_share}
            --engine jit
            ${_uml_aot_media_args}
            ${_uml_aot_framework_args}
            ${_uml_aot_diagnostics_args}
        LABELS guest;boot;android;aot
        TIMEOUT 3600
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
    # An I8MM word of a rewritten library on a host without the extension is
    # the guest's illegal instruction for the thread that ran it, on both
    # engines. The tests skip (status 77) on a host that has the extension.
    if(_uml_aot_artifact)
        uml_add_integration_test(
            NAME aot-guest-illegal
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/run_aot_illegal.py
                --release "${_uml_aot_release}"
                --emulator $<TARGET_FILE:uml-darwin-android17>
                --program ${_uml_aot_illegal}
                --artifact "${_uml_aot_artifact}"
                --engine gadgets
            LABELS guest;boot;android;aot
            TIMEOUT 1800
            PROCESSORS 4
            RESOURCE_GROUPS cpus:4
        )
        uml_add_integration_test(
            NAME aot-guest-illegal-jit
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/run_aot_illegal.py
                --release "${_uml_aot_release}"
                --emulator $<TARGET_FILE:uml-darwin-android17>
                --program ${_uml_aot_illegal}
                --artifact "${_uml_aot_artifact}"
                --engine jit
            LABELS guest;boot;android;aot
            TIMEOUT 1800
            PROCESSORS 4
            RESOURCE_GROUPS cpus:4
        )
        set_tests_properties(aot-guest-illegal aot-guest-illegal-jit PROPERTIES SKIP_RETURN_CODE 77)
    endif()
endif()
