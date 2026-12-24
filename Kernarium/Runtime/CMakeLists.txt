# SPDX-License-Identifier: GPL-2.0-or-later

if(
    NOT UML_APPLE_PLATFORM MATCHES "^ios"
    OR NOT UML_BUILD_KERNEL_RUNNER
    OR NOT UML_BUILD_GPU
    OR NOT UML_BUILD_AUDIO
    OR NOT UML_BUILD_NETWORK_PROVIDER
)
    message(FATAL_ERROR "KernariumRuntime requires the iOS runner, GPU, audio, and network")
endif()

if(NOT UML_ACTIVE_KERNEL_ARTIFACT_TARGET OR NOT TARGET "${UML_ACTIVE_KERNEL_ARTIFACT_TARGET}")
    message(FATAL_ERROR "KernariumRuntime requires a validated prebuilt kernel artifact")
endif()
get_target_property(
    _kernarium_artifact_family
    "${UML_ACTIVE_KERNEL_ARTIFACT_TARGET}"
    UML_ARTIFACT_FAMILY
)
get_target_property(_kernarium_kernel_image "${UML_ACTIVE_KERNEL_ARTIFACT_TARGET}" UML_KERNEL_IMAGE)
# The import verified the artifact as release series 6.18 with 4 KiB pages, and
# as the slice this configuration names: the x86_64 slice runs x86-64 userspace
# on the gadget engine and has a flavour of its own.
set(KERNARIUM_RUNTIME_X86_64_GUEST 0)
if(_kernarium_artifact_family STREQUAL "android-6.18")
    set(KERNARIUM_RUNTIME_ANDROID_GUEST 1)
    set(KERNARIUM_RUNTIME_GUEST_FLAVOR KERNARIUM_RUNTIME_GUEST_ANDROID)
elseif(_kernarium_artifact_family STREQUAL "mainline-6.18")
    set(KERNARIUM_RUNTIME_ANDROID_GUEST 0)
    if(UML_MAINLINE_KERNEL_SLICE STREQUAL "x86_64")
        set(KERNARIUM_RUNTIME_X86_64_GUEST 1)
        set(KERNARIUM_RUNTIME_GUEST_FLAVOR KERNARIUM_RUNTIME_GUEST_LINUX_X86_64)
    else()
        set(KERNARIUM_RUNTIME_GUEST_FLAVOR KERNARIUM_RUNTIME_GUEST_LINUX)
    endif()
else()
    message(FATAL_ERROR "KernariumRuntime requires the mainline-6.18 or Android 17 artifact")
endif()
# The hardware keyboard, mouse and pointer: an Android guest has them, and so
# does the x86-64 Linux guest, which an application with a keyboard runs.
if(KERNARIUM_RUNTIME_ANDROID_GUEST OR KERNARIUM_RUNTIME_X86_64_GUEST)
    set(KERNARIUM_RUNTIME_HARDWARE_INPUT 1)
else()
    set(KERNARIUM_RUNTIME_HARDWARE_INPUT 0)
endif()
set(KERNARIUM_KERNEL_RELEASE_COMPONENT 6_18)
set(KERNARIUM_KERNEL_PAGE_VARIANT 4K)
# The application matches an embedded framework by name before it dares load
# one, so the guest flavour has to lead the identity rather than trail it: a
# trailing marker would leave the Android framework matching the Linux
# page-profile suffix as well.
if(KERNARIUM_RUNTIME_ANDROID_GUEST)
    set(KERNARIUM_RUNTIME_FRAMEWORK_NAME
        "KRuntime_Android_${KERNARIUM_KERNEL_RELEASE_COMPONENT}_${KERNARIUM_KERNEL_PAGE_VARIANT}"
    )
elseif(KERNARIUM_RUNTIME_X86_64_GUEST)
    set(KERNARIUM_RUNTIME_FRAMEWORK_NAME
        "KRuntime_X86_64_${KERNARIUM_KERNEL_RELEASE_COMPONENT}_${KERNARIUM_KERNEL_PAGE_VARIANT}"
    )
else()
    set(KERNARIUM_RUNTIME_FRAMEWORK_NAME
        "KRuntime_${KERNARIUM_KERNEL_RELEASE_COMPONENT}_${KERNARIUM_KERNEL_PAGE_VARIANT}"
    )
endif()
string(REPLACE "_" "-" _kernarium_runtime_bundle_component "${KERNARIUM_RUNTIME_FRAMEWORK_NAME}")

execute_process(
    COMMAND
        "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/Kernarium/scripts/verify-signed-kernel-carrier.py" --image
        "${_kernarium_kernel_image}"
    RESULT_VARIABLE _kernarium_carrier_result
    OUTPUT_VARIABLE _kernarium_carrier_output
    ERROR_VARIABLE _kernarium_carrier_error
)
if(NOT _kernarium_carrier_result EQUAL 0)
    message(
        FATAL_ERROR
        "Kernarium kernel is unsafe for the signed iOS carrier:\n"
        "${_kernarium_carrier_output}${_kernarium_carrier_error}"
    )
endif()

add_library(
    KernariumRuntime
    SHARED
    KernariumAdbChannel.hpp
    KernariumAndroidRoot.hpp
    KernariumCamera.hpp
    KernariumCapture.hpp
    KernariumConsoleInput.hpp
    KernariumConsoleOutput.hpp
    KernariumGpuHold.hpp
    KernariumGuestLanguage.hpp
    KernariumGuestTimeZone.hpp
    KernariumHostFeatures.hpp
    KernariumIdentity.hpp
    KernariumImageBoot.hpp
    KernariumKeyWake.hpp
    KernariumMemoryPressure.hpp
    KernariumPortForwardGate.hpp
    KernariumRestartLoop.hpp
    KernariumStylus.hpp
    KernariumTranslations.hpp
    KernariumVcpuQos.hpp
    KernariumRuntime.h
    KernariumRuntime.mm
)
uml_declare_architecture_target(KernariumRuntime app)
# A local that hides another of the boot function once handed the emulator a
# null rootfs; the boot function is warning-clean for it and stays so.
set_source_files_properties(KernariumRuntime.mm PROPERTIES COMPILE_OPTIONS -Wshadow)

# The release runtime boots only the desktop and keeps the stock ADB
# authorization prompt. The automation runtime, which only test and benchmark
# drivers package, differs by guest: the Linux one also accepts a host-built
# boot payload and relays a guest campaign's artifacts, and the Android one
# lets a launch turn the guest's ADB authorization off. Kernarium/README.md
# owns that contract.
set(_kernarium_automation_harness 0)
set(_kernarium_automation_adb_auth 0)
if(UML_KERNARIUM_AUTOMATION_HARNESS)
    if(KERNARIUM_RUNTIME_ANDROID_GUEST)
        target_sources(KernariumRuntime PRIVATE KernariumAdbAuthorization.hpp)
        set(_kernarium_automation_adb_auth 1)
    else()
        target_sources(
            KernariumRuntime
            PRIVATE KernariumHarness.hpp KernariumHarness.mm KernariumPayloadFile.hpp
        )
        set(_kernarium_automation_harness 1)
    endif()
endif()
# The Simulator's runtimes, and no device runtime, can be asked for the null
# audio output (KernariumAudioOutput.hpp), so that a test run makes no sound on
# the Mac that hosts it.
if(UML_APPLE_PLATFORM STREQUAL "ios-simulator")
    target_sources(KernariumRuntime PRIVATE KernariumAudioOutput.hpp)
    set(_kernarium_simulator_audio_output 1)
else()
    set(_kernarium_simulator_audio_output 0)
endif()
target_include_directories(
    KernariumRuntime
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
    PRIVATE
        ${CMAKE_CURRENT_BINARY_DIR}
        ${PROJECT_SOURCE_DIR}/darwin/api/include
        ${PROJECT_SOURCE_DIR}/darwin/device
        ${PROJECT_SOURCE_DIR}/darwin/emulator/src
        ${PROJECT_SOURCE_DIR}/darwin/device/audio
        ${PROJECT_SOURCE_DIR}/darwin/device/battery
        ${PROJECT_SOURCE_DIR}/darwin/device/gpu
        ${PROJECT_SOURCE_DIR}/darwin/device/input/virtio
        ${PROJECT_SOURCE_DIR}/darwin/device/network/slirp
)
# UML::ImageBoot is the image boot's data disk and brings UML::AndroidBoot with
# it, the writer both data disks share and the Android release's storage.
target_link_libraries(
    KernariumRuntime
    PRIVATE
        UML::Emulator
        UML::ImageBoot
        UML::BootInitramfs
        UML::GuestPageConfiguration
        UML::AudioDevice
        UML::VideoDevice
        UML::BatteryDevice
        UML::GpuDevice
        UML::GpuPipelinePrewarm
        UML::DeviceGuestEnd
        UML::DeviceHostFault
        UML::ConsoleDevice
        UML::VsockDevice
        UML::GnssDevice
        UML::VirtioInput
        UML::NetworkProvider
        "-framework Foundation"
        "-framework CoreFoundation"
        "-framework Metal"
        "-framework MetalKit"
        "-framework UIKit"
)
# Only an Android guest has cameras (KernariumCamera.hpp). The source library
# carries the device library with it.
if(KERNARIUM_RUNTIME_ANDROID_GUEST)
    target_link_libraries(KernariumRuntime PRIVATE UML::CameraSource)
endif()
target_compile_definitions(
    KernariumRuntime
    PRIVATE
        KERNARIUM_RUNTIME_ANDROID_GUEST=${KERNARIUM_RUNTIME_ANDROID_GUEST}
        KERNARIUM_RUNTIME_HARDWARE_INPUT=${KERNARIUM_RUNTIME_HARDWARE_INPUT}
        KERNARIUM_RUNTIME_GUEST_FLAVOR=${KERNARIUM_RUNTIME_GUEST_FLAVOR}
        UML_GPU_SOFTWARE_RENDERER=$<BOOL:${UML_GPU_SOFTWARE_RENDERER}>
        KERNARIUM_AUTOMATION_HARNESS=${_kernarium_automation_harness}
        KERNARIUM_AUTOMATION_ADB_AUTH=${_kernarium_automation_adb_auth}
        KERNARIUM_SIMULATOR_AUDIO_OUTPUT=${_kernarium_simulator_audio_output}
)
target_link_options(KernariumRuntime PRIVATE "LINKER:-force_load,$<TARGET_FILE:uml_emulator>")
# The framework code signature covers __TEXT pages. The loader aliases the
# ELF's immutable executable pages from this aligned carrier into the
# kernel's runtime-selected native window instead of creating anonymous code.
target_link_options(
    KernariumRuntime
    PRIVATE
        "LINKER:-sectcreate,__TEXT,__uml_elf,${_kernarium_kernel_image}"
        "LINKER:-sectalign,__TEXT,__uml_elf,0x4000"
)
# A Linux guest boots the accepted base archive of its userspace architecture
# and the generic per-run /init, carried beside the kernel as uml-darwin
# carries them. Android boots its own ramdisk.
if(NOT KERNARIUM_RUNTIME_ANDROID_GUEST)
    include("${PROJECT_SOURCE_DIR}/tools/rootfs/boot-ramdisk/BootBase.cmake")
    if(KERNARIUM_RUNTIME_X86_64_GUEST)
        uml_select_boot_base(x86_64 _kernarium_boot_base)
    else()
        uml_select_boot_base(aarch64 _kernarium_boot_base)
    endif()
    set(_kernarium_boot_init "${PROJECT_SOURCE_DIR}/tools/rootfs/boot-ramdisk/init")
    target_link_options(
        KernariumRuntime
        PRIVATE
            "LINKER:-sectcreate,__TEXT,__uml_boot_base,${_kernarium_boot_base}"
            "LINKER:-sectcreate,__TEXT,__uml_boot_init,${_kernarium_boot_init}"
    )
    set_property(
        TARGET KernariumRuntime
        APPEND
        PROPERTY LINK_DEPENDS "${_kernarium_boot_base}" "${_kernarium_boot_init}"
    )
endif()
add_dependencies(
    KernariumRuntime
    "${UML_ACTIVE_KERNEL_ARTIFACT_TARGET}"
    uml_dependency_prefix_verify
)
add_dependencies(KernariumRuntime uml_ios_network_prefix_verify)
if(KERNARIUM_RUNTIME_X86_64_GUEST)
    add_dependencies(KernariumRuntime uml_ios_x86_prefix_verify)
endif()
set_property(TARGET KernariumRuntime APPEND PROPERTY LINK_DEPENDS "${_kernarium_kernel_image}")
# The framework's Info.plist (Info.plist.in) names and versions it, as the
# platform's validation requires of every embedded framework. The short version is
# the kernel series the framework is named for. The bundle version is the
# loader ABI version the application checks before it loads a runtime, so it
# moves exactly when the application and a runtime stop being interchangeable.
# CMake fills the template from the MACOSX_FRAMEWORK_ properties below. The
# header is read at configure time, so a change of its number configures again:
# a build that only compiled would leave the bundle version behind.
# The template also records the full release of the kernel the framework
# carries, which only the bundle knows; the variable's name is the template's.
# The record is written at configure time and the kernel at link time, so
# packaging compares them (scripts/check-runtime-kernel-release.py).
uml_kernel_artifact_release("${UML_ACTIVE_KERNEL_ARTIFACT_TARGET}" KERNARIUM_KERNEL_RELEASE)
set_property(
    DIRECTORY
    APPEND
    PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/KernariumRuntime.h"
)
file(
    STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/KernariumRuntime.h"
    _kernarium_api_line
    REGEX "^#define KERNARIUM_RUNTIME_API_VERSION [0-9]+U$"
)
if(NOT _kernarium_api_line MATCHES "VERSION ([0-9]+)U$")
    message(FATAL_ERROR "KernariumRuntime.h has no KERNARIUM_RUNTIME_API_VERSION")
endif()
set(_kernarium_runtime_bundle_version "${CMAKE_MATCH_1}")
string(REPLACE "_" "." _kernarium_runtime_short_version "${KERNARIUM_KERNEL_RELEASE_COMPONENT}")
if(NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    message(FATAL_ERROR "KernariumRuntime needs the Apple deployment target for its Info.plist")
endif()

set_target_properties(
    KernariumRuntime
    PROPERTIES
        OUTPUT_NAME "${KERNARIUM_RUNTIME_FRAMEWORK_NAME}"
        FRAMEWORK TRUE
        FRAMEWORK_VERSION A
        BUILD_WITH_INSTALL_RPATH TRUE
        INSTALL_RPATH "@loader_path/.."
        INSTALL_RPATH_USE_LINK_PATH FALSE
        MACOSX_FRAMEWORK_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/Info.plist.in"
        MACOSX_FRAMEWORK_BUNDLE_NAME "${KERNARIUM_RUNTIME_FRAMEWORK_NAME}"
        MACOSX_FRAMEWORK_SHORT_VERSION_STRING "${_kernarium_runtime_short_version}"
        MACOSX_FRAMEWORK_BUNDLE_VERSION "${_kernarium_runtime_bundle_version}"
        MACOSX_FRAMEWORK_IDENTIFIER "com.imxieyi.${_kernarium_runtime_bundle_component}"
        PUBLIC_HEADER "${CMAKE_CURRENT_SOURCE_DIR}/KernariumRuntime.h"
        XCODE_ATTRIBUTE_DEFINES_MODULE YES
        XCODE_ATTRIBUTE_PRODUCT_MODULE_NAME "${KERNARIUM_RUNTIME_FRAMEWORK_NAME}"
)

configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/module.modulemap.in"
    "${CMAKE_CURRENT_BINARY_DIR}/module.modulemap"
    @ONLY
)

add_custom_command(
    TARGET KernariumRuntime
    POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_BUNDLE_DIR:KernariumRuntime>/Modules"
    COMMAND
        "${CMAKE_COMMAND}" -E copy_if_different "${CMAKE_CURRENT_BINARY_DIR}/module.modulemap"
        "$<TARGET_BUNDLE_DIR:KernariumRuntime>/Modules/module.modulemap"
    COMMENT "Installing the versioned Kernarium runtime module map"
    VERBATIM
)

# The dSYM, and only the dSYM, also names the kernel's functions at their place
# in the __TEXT,__uml_elf section: the runtime moves a panic's kernel frames
# there so a crash report symbolizes them (runtime/kernel_crash_frames).
add_custom_command(
    TARGET KernariumRuntime
    POST_BUILD
    COMMAND
        xcrun dsymutil "$<TARGET_FILE:KernariumRuntime>" -o
        "$<TARGET_BUNDLE_DIR:KernariumRuntime>.dSYM"
    COMMAND
        "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/scripts/kernel-dsym-symbols.py" --dsym
        "$<TARGET_BUNDLE_DIR:KernariumRuntime>.dSYM/Contents/Resources/DWARF/${KERNARIUM_RUNTIME_FRAMEWORK_NAME}"
        --elf "${_kernarium_kernel_image}"
    BYPRODUCTS
        "${CMAKE_CURRENT_BINARY_DIR}/${KERNARIUM_RUNTIME_FRAMEWORK_NAME}.framework.dSYM/Contents/Resources/DWARF/${KERNARIUM_RUNTIME_FRAMEWORK_NAME}"
    COMMENT "Generating Kernarium runtime debug symbols"
    VERBATIM
)

# Which GPU prefix this runtime linked, for packaging (GpuPrefixRecord.cmake).
# The record is the last step of the build, after the symbols.
include("${CMAKE_CURRENT_SOURCE_DIR}/GpuPrefixRecord.cmake")
kernarium_record_gpu_prefix(
    KernariumRuntime
    "${UML_APPLE_GPU_DEPENDENCY_PREFIX}"
    "${CMAKE_CURRENT_BINARY_DIR}/${KERNARIUM_RUNTIME_FRAMEWORK_NAME}.framework.gpu-prefix"
)

if(UML_X86_TRANSLATED_CODE_MEASUREMENT)
    add_custom_target(KernariumRuntimeMeasurements DEPENDS KernariumRuntime)
endif()
