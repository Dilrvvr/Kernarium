# SPDX-License-Identifier: GPL-2.0-or-later

if(TARGET uml-darwin)
    # The host's side of an Android guest's disks (android_disk_tool.cpp): the
    # runner creates and checks the data disk with the library both launchers use.
    add_executable(uml_android_disk_tool android_disk_tool.cpp)
    target_link_libraries(uml_android_disk_tool PRIVATE UML::AndroidBoot)
    target_compile_options(uml_android_disk_tool PRIVATE -Wall -Wextra -Werror)
    target_compile_features(uml_android_disk_tool PRIVATE cxx_std_20)
    add_dependencies(integration-test-binaries uml_android_disk_tool)

    # A guest boots on the release's read-only system disk and a blank data disk
    # the host created, then on the same data disk again.
    uml_add_guest_integration_test(
        NAME guest-android-disks
        SCRIPT run_guest_android_disks.py
        ARGS
            --disk-tool
            $<TARGET_FILE:uml_android_disk_tool>
            --android-root
            ${PROJECT_SOURCE_DIR}/android/lineage-24
        LABELS guest;boot;android
        TIMEOUT 600
        CPUS 1
    )
endif()

# The release's adb debugging setting and adbd's key rule (the p0007 and p0011
# adb topics), on a fresh data disk and across reboots. It boots Android with
# the macOS launcher, so it is opt-in: name the release under test.
set(UML_ANDROID_ADB_DEBUGGING_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory that the android-adb-debugging test boots"
)
if(UML_ANDROID_ADB_DEBUGGING_RELEASE AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-adb-debugging
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_adb_debugging.py
            --release ${UML_ANDROID_ADB_DEBUGGING_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
        LABELS guest;boot;android
        TIMEOUT 3600
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# Every installation's serial number and eth0 address (identity.json beside the
# data disk): the guest reports the file's values, a reboot and a new launch
# keep them, and a second instance gets its own. It boots Android three times
# with the macOS launcher, so it is opt-in: name the release under test.
set(UML_ANDROID_INSTALLATION_IDENTITY_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory that the android-installation-identity test boots"
)
if(UML_ANDROID_INSTALLATION_IDENTITY_RELEASE AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-installation-identity
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_installation_identity.py
            --release ${UML_ANDROID_INSTALLATION_IDENTITY_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
        LABELS guest;boot;android
        TIMEOUT 3600
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# The shell command of Old app compatibility (android/lineage-24/overlay/oldapp_switch) and
# the type of its property, as the adb shell user and as an ordinary application: the
# runner installs probe applications (oldswitch_probe_apk.py), lists, refuses, switches
# one on and off, and has an application read and fail to set the property. It boots
# Android with the macOS launcher, so it is opt-in: name a release built with the
# command.
set(UML_ANDROID_OLDAPP_SWITCH_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory, built with kernarium_oldapp, that the android-oldapp-switch test boots"
)
if(UML_ANDROID_OLDAPP_SWITCH_RELEASE AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-oldapp-switch
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_oldapp_switch.py
            --release ${UML_ANDROID_OLDAPP_SWITCH_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
        LABELS guest;boot;android
        TIMEOUT 1800
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# The media reader tool (android/lineage-24/overlay/media_bridge), as the adb shell user: the
# runner reads the stream with its own decoder and checks the image, the command line, the
# idle stream, the host bytes the tool must refuse, the commands with no session and the
# rate, and, with the image's music player playing a track the runner writes, the session as
# the frames show it and the commands that change it. It boots Android with the macOS
# launcher, so it is opt-in: name a release built with the tool.
set(UML_ANDROID_MEDIA_BRIDGE_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory, built with kernarium_media, that the android-media-bridge test boots"
)
if(UML_ANDROID_MEDIA_BRIDGE_RELEASE AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-media-bridge
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_media_bridge.py
            --release ${UML_ANDROID_MEDIA_BRIDGE_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
        LABELS guest;boot;android
        TIMEOUT 1800
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# The launcher-application shell command of Add to Home Screen
# (android/lineage-24/overlay/app_shortcuts), as the adb shell user: the runner installs probe
# applications (appsprobe_apk.py), checks the digest, the list, the icons and the launch with its
# refusals, and that the digest follows the set of applications. It boots Android with the macOS
# launcher, so it is opt-in: name a release built with the command.
set(UML_ANDROID_APP_SHORTCUTS_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory, built with kernarium_apps, that the android-app-shortcuts test boots"
)
if(UML_ANDROID_APP_SHORTCUTS_RELEASE AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-app-shortcuts
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_app_shortcuts.py
            --release ${UML_ANDROID_APP_SHORTCUTS_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
        LABELS guest;boot;android
        TIMEOUT 1800
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# The same runner with --image-inputs, for a release built from this
# repository's overlay: wlan0's address derived from eth0's, the Wi-Fi joined,
# no IPv6 link-local address on eth0 and the macvlan, and the adb key that no
# application may read. The accepted release predates
# these image inputs and fails it, so it names its own release.
set(UML_ANDROID_INSTALLATION_IDENTITY_IMAGE_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory, built with the installation identity image inputs, that android-installation-identity-image boots"
)
if(UML_ANDROID_INSTALLATION_IDENTITY_IMAGE_RELEASE AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-installation-identity-image
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_installation_identity.py
            --release ${UML_ANDROID_INSTALLATION_IDENTITY_IMAGE_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
            --image-inputs
        LABELS guest;boot;android
        TIMEOUT 3600
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# A fresh guest starts in Setup Wizard; the runner completes the wizard through
# its pages and checks that the harness helper (boot_android.py --provision)
# reaches the same end state. It boots Android twice with the macOS launcher, so
# it is opt-in: name the release under test.
set(UML_ANDROID_OOBE_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory that the android-oobe test boots"
)
if(UML_ANDROID_OOBE_RELEASE AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-oobe
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_oobe.py
            --release ${UML_ANDROID_OOBE_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
        LABELS guest;boot;android
        TIMEOUT 3600
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# Read the spoken descriptions from the accessibility nodes on a proof image.
set(UML_ANDROID_LOCALE_SPEECH_RELEASE
    ""
    CACHE PATH
    "Unsigned Android proof image for the android-locale-speech test"
)
set(UML_ANDROID_LOCALE_SPEECH_PROBE
    ""
    CACHE FILEPATH
    "LocaleSpeechProbe DEX for the android-locale-speech test"
)
if(
    UML_ANDROID_LOCALE_SPEECH_RELEASE
    AND UML_ANDROID_LOCALE_SPEECH_PROBE
    AND TARGET uml-darwin-android17
)
    uml_add_integration_test(
        NAME android-locale-speech
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_oobe.py
            --release ${UML_ANDROID_LOCALE_SPEECH_RELEASE}
            --locale-speech-probe ${UML_ANDROID_LOCALE_SPEECH_PROBE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
        LABELS guest;boot;android
        TIMEOUT 2400
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# microG's restricted signature spoofing (route p0007): with nothing installed
# under the two microG names PackageManager reports neither, and test-key
# decoys with those names report their own signer, never Google's certificate.
# It boots Android with the macOS launcher, so it is opt-in: name the release
# under test and the directory that tests/integration/android/microg/build-apks.sh
# filled.
set(UML_ANDROID_MICROG_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory that the android-microg-spoofing test boots"
)
set(UML_ANDROID_MICROG_PROBE_DIR
    ""
    CACHE PATH
    "Directory with the three APKs of the microG probe (microg/build-apks.sh)"
)
if(UML_ANDROID_MICROG_RELEASE AND UML_ANDROID_MICROG_PROBE_DIR AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-microg-spoofing
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_microg_spoofing.py
            --release ${UML_ANDROID_MICROG_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
            --probe-dir ${UML_ANDROID_MICROG_PROBE_DIR}
        LABELS guest;boot;android
        TIMEOUT 3600
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# The command that Andarium's bug report sends to the guest to read its /proc
# counters (AndariumCore's GuestProcFiles.swift, the one source of the string),
# run as the application's adb channel runs it, in an Android guest: every file
# arrives with content or says why it did not. It boots Android with the macOS
# launcher, so it is opt-in: name the release under test.
set(UML_ANDROID_GUEST_PROC_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory that the android-guest-proc test boots"
)
if(UML_ANDROID_GUEST_PROC_RELEASE AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-guest-proc
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_guest_proc.py
            --release ${UML_ANDROID_GUEST_PROC_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
        LABELS guest;boot;android
        TIMEOUT 1800
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# The image's Vulkan check (kernarium_vk_ahb_import): CPU-written hardware buffers
# imported and read back, and the driver's guest memory file descriptors beside
# them (VK_KHR_external_memory_fd and VK_EXT_external_memory_dma_buf offered and
# enabled, host-visible memory exported, mapped by the Vulkan mapping, by the fd
# and by another process, read by the GPU and imported again, by another
# instance started with exec as well, including after the exporter freed it and
# with the fd outliving the devices). It boots Android
# with the macOS launcher, so it is opt-in: name the release under test.
set(UML_ANDROID_VULKAN_SMOKE_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory that the android-vulkan-smoke test boots"
)
if(UML_ANDROID_VULKAN_SMOKE_RELEASE AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-vulkan-smoke
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_vulkan_smoke.py
            --release ${UML_ANDROID_VULKAN_SMOKE_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
        LABELS guest;boot;android
        TIMEOUT 3600
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# Andarium in the iOS Simulator (AndariumTests/SimulatorVulkanTests): Android
# lists the guest's Vulkan driver over the Simulator's software Vulkan driver
# and presents frames through it. The runner builds and tests with xcodebuild
# in a Simulator device and needs the packaged Simulator Android runtime and a
# staged system image, so it is opt-in: name the device.
set(UML_ANDARIUM_SIMULATOR_VULKAN_DEVICE
    ""
    CACHE STRING
    "Identifier of the iOS Simulator device that the andarium-simulator-vulkan test runs in"
)
if(UML_ANDARIUM_SIMULATOR_VULKAN_DEVICE)
    uml_add_integration_test(
        NAME andarium-simulator-vulkan
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_andarium_simulator_vulkan.py
            --device ${UML_ANDARIUM_SIMULATOR_VULKAN_DEVICE}
            --derived-data ${CMAKE_CURRENT_BINARY_DIR}/andarium-simulator-vulkan-derived
        LABELS guest;boot;android
        TIMEOUT 2700
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
    # One xcodebuild test run at a time on a host.
    set_tests_properties(andarium-simulator-vulkan PROPERTIES RESOURCE_LOCK xcodebuild-test)
endif()

# The composer colour policy (android/lineage-24/README.md) on the image under
# test: without the wide-colour boot argument the image is inert and draws what
# the accepted release draws, and with it, on sRGB, Display P3 and HDR screens
# of the colour test launcher, the composer lists, composes and describes what
# each screen can carry. It boots Android seven times with the macOS launchers,
# so it is opt-in: name the release under test.
set(UML_ANDROID_COLOUR_POLICY_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory with the colour policy that the android-colour-policy test boots"
)
if(
    UML_ANDROID_COLOUR_POLICY_RELEASE
    AND TARGET uml-darwin-android17
    AND TARGET uml-darwin-android17-colour-test
)
    uml_add_integration_test(
        NAME android-colour-policy
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_colour_policy.py
            --release ${UML_ANDROID_COLOUR_POLICY_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
            --test-emulator $<TARGET_FILE:uml-darwin-android17-colour-test>
        LABELS guest;boot;android
        TIMEOUT 3600
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# The image's 24-bit RGB hardware buffers (kernarium_ahb_rgb888): the host has
# no 24-bit pixel format, so a buffer that only the GPU touches is backed with
# the four-byte X format and is allocated, bound to textures and renderbuffers,
# read as opaque, uploaded to and copied; a buffer the CPU, a camera or a codec
# could index at three bytes a pixel is refused or reported unsupported. It
# boots Android with the macOS launcher, so it is opt-in: name the release under
# test.
set(UML_ANDROID_RGB888_BUFFERS_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory that the android-rgb888-buffers test boots"
)
if(UML_ANDROID_RGB888_BUFFERS_RELEASE AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-rgb888-buffers
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_rgb888_buffers.py
            --release ${UML_ANDROID_RGB888_BUFFERS_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
        LABELS guest;boot;android
        TIMEOUT 3600
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# The image's Vulkan surface formats (kernarium_vk_surface_formats): the loader
# asks the driver about some formats of a window surface through an entry point
# that a 1.0 instance does not have, so instances of both versions list the
# formats and create a swapchain of each. It boots Android with the macOS
# launcher, so it is opt-in: name the release under test.
set(UML_ANDROID_VK_SURFACE_FORMATS_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory that the android-vk-surface-formats test boots"
)
if(UML_ANDROID_VK_SURFACE_FORMATS_RELEASE AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-vk-surface-formats
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_vk_surface_formats.py
            --release ${UML_ANDROID_VK_SURFACE_FORMATS_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
        LABELS guest;boot;android
        TIMEOUT 3600
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# The Virtio-GPU colour extension (kernel/common/gpu/README.md) in an Android
# guest: with the extension's kernel the guest describes the colour of every
# frame it commits to the host and the host may offer an EDID with wide-colour
# and HDR blocks, and no product boot sends anything but sRGB SDR or sees
# anything but today's EDID. This build's launcher carries the kernel under
# test, and so does its colour test launcher; the accepted kernel's launcher and
# that of the host before the extension are built elsewhere and named. It boots
# Android six times with the macOS launcher, so it is opt-in: name the release
# under test.
set(UML_ANDROID_COLOUR_EXTENSION_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory that the android-colour-extension test boots"
)
set(UML_ANDROID_COLOUR_EXTENSION_ACCEPTED_EMULATOR
    ""
    CACHE FILEPATH
    "uml-darwin-android17 of this source tree built with the accepted kernel (android-colour-extension)"
)
set(UML_ANDROID_COLOUR_EXTENSION_BASELINE_EMULATOR
    ""
    CACHE FILEPATH
    "uml-darwin-android17 of the host before the colour extension (android-colour-extension)"
)
if(
    UML_ANDROID_COLOUR_EXTENSION_RELEASE
    AND UML_ANDROID_COLOUR_EXTENSION_ACCEPTED_EMULATOR
    AND UML_ANDROID_COLOUR_EXTENSION_BASELINE_EMULATOR
    AND TARGET uml-darwin-android17
    AND TARGET uml-darwin-android17-colour-test
)
    uml_add_integration_test(
        NAME android-colour-extension
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_colour_extension.py
            --release ${UML_ANDROID_COLOUR_EXTENSION_RELEASE}
            --baseline-emulator ${UML_ANDROID_COLOUR_EXTENSION_BASELINE_EMULATOR}
            --accepted-emulator ${UML_ANDROID_COLOUR_EXTENSION_ACCEPTED_EMULATOR}
            --private-emulator $<TARGET_FILE:uml-darwin-android17>
            --test-emulator $<TARGET_FILE:uml-darwin-android17-colour-test>
        LABELS guest;boot;android
        TIMEOUT 3600
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# The image's 10-bit and half-float render targets
# (kernarium_wide_render_targets): EGL configs and Vulkan formats of
# RGBA_1010102 and RGBA_FP16 are rendered to, read back and shown on screen,
# where the host's scanout of the composed 8-bit picture is read over the
# launcher's VNC display, and read on the CPU from an image reader's window,
# beside the image reader's Java reads (kernarium_image_reader). It boots
# Android with the macOS launcher, so it is opt-in: name the release under test.
set(UML_ANDROID_WIDE_RENDER_TARGETS_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory that the android-wide-render-targets test boots"
)
if(UML_ANDROID_WIDE_RENDER_TARGETS_RELEASE AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-wide-render-targets
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_wide_render_targets.py
            --release ${UML_ANDROID_WIDE_RENDER_TARGETS_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
        LABELS guest;boot;android
        TIMEOUT 3600
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
    # The same release on a host that cannot render to the two formats (the
    # test launcher): the guest must offer neither.
    uml_add_integration_test(
        NAME android-wide-render-targets-withheld
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_wide_render_targets.py
            --release ${UML_ANDROID_WIDE_RENDER_TARGETS_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17-gpucaps-test>
            --expect-withheld
        LABELS guest;boot;android
        TIMEOUT 3600
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
    # Both use the runner's default ADB and VNC ports.
    set_tests_properties(
        android-wide-render-targets
        android-wide-render-targets-withheld
        PROPERTIES RESOURCE_LOCK android-wide-render-targets-ports
    )
endif()

# The host's hardware keyboard and mouse (the image's device configuration,
# the on-screen keyboard default and the pointer capture LED of the input
# topic): the runner plays the display's user over the launcher's VNC display
# with --hardware-input and reads Android's input dump and the probe app's log.
# It boots Android with the macOS launcher, so it is opt-in: name the release
# under test and the probe's APK (tests/integration/android/keymouse).
set(UML_ANDROID_KEYMOUSE_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory that the android-keymouse test boots"
)
set(UML_ANDROID_KEYMOUSE_PROBE_APK
    ""
    CACHE FILEPATH
    "AndariumKeyMouseProbe APK that the android-keymouse test installs"
)
if(UML_ANDROID_KEYMOUSE_RELEASE AND UML_ANDROID_KEYMOUSE_PROBE_APK AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-keymouse
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_keymouse.py
            --release ${UML_ANDROID_KEYMOUSE_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
            --probe-apk ${UML_ANDROID_KEYMOUSE_PROBE_APK}
        LABELS guest;boot;android
        TIMEOUT 3600
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# The Virtio video devices across a guest suspend (the transport keeps a codec
# stream's queued buffers, docs/architecture.md): the gallery plays a clip and
# screenrecord films the screen while the guest suspends by the host's route and
# by its own with its screen off; the picture moves again, screenrecord ends
# cleanly, Back closes the player, and the host closes every stream by a destroy
# and none by a reset. It boots Android with the macOS launcher, so it is
# opt-in: name the release under test.
set(UML_ANDROID_VIDEO_SUSPEND_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory that the android-video-suspend test boots"
)
if(UML_ANDROID_VIDEO_SUSPEND_RELEASE AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-video-suspend
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_video_suspend.py
            --release ${UML_ANDROID_VIDEO_SUSPEND_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
        LABELS guest;boot;android
        TIMEOUT 3600
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

set(UML_ANDROID_VIDEO_COLOR_PROOF_IMAGE
    ""
    CACHE PATH
    "Unsigned Android proof image that android-video-screenrecord-color boots"
)
if(UML_ANDROID_VIDEO_COLOR_PROOF_IMAGE AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-video-screenrecord-color
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_video_suspend.py
            --release ${UML_ANDROID_VIDEO_COLOR_PROOF_IMAGE} --proof-image
            --emulator $<TARGET_FILE:uml-darwin-android17>
            --screenrecord-color --cpus 8
        LABELS guest;boot;android
        TIMEOUT 2400
        PROCESSORS 8
        RESOURCE_GROUPS cpus:8
    )
endif()

# The guest's one Wi-Fi network (the Wi-Fi module's overlay and the boot script
# of android/lineage-24, and the validation of routes p0029 and p0033): with the
# internet checks failing, the network stays enabled and joined, validated, and
# shows only Android's Wi-Fi mark, also when a sign-in or block page answers the
# probe; a suspend keeps the station and a restart joins it again; a joined network
# keeps its settings, a forgotten one stays forgotten and Wi-Fi that is off
# stays off. With previous releases named, the data disk of each is booted by the
# release under test: one that a release left with the network disabled is
# repaired once, and one that never disables it is left alone, and a failed check
# shows only the warning on both. It boots Android with the macOS launcher, so
# it is opt-in: name the release under test, and the previous releases (a
# ;-separated list) for the upgrade sections.
set(UML_ANDROID_WIFI_NETWORK_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory that the android-wifi-network test boots"
)
set(UML_ANDROID_WIFI_NETWORK_PREVIOUS_RELEASE
    ""
    CACHE STRING
    "Installed Android release directories (a ;-separated list) whose data disks the android-wifi-network test upgrades (empty: no upgrade section)"
)
if(UML_ANDROID_WIFI_NETWORK_RELEASE AND TARGET uml-darwin-android17)
    set(wifi_network_previous)
    foreach(previous_release IN LISTS UML_ANDROID_WIFI_NETWORK_PREVIOUS_RELEASE)
        list(APPEND wifi_network_previous --previous-release ${previous_release})
    endforeach()
    uml_add_integration_test(
        NAME android-wifi-network
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_wifi_network.py
            --release ${UML_ANDROID_WIFI_NETWORK_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
            ${wifi_network_previous}
        LABELS guest;boot;android
        TIMEOUT 9000
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# The safe start of a rooted Android guest (Home's "Start in safe mode"): the
# launcher's first-boot argument turns Magisk's modules and Zygisk off and starts
# Android's own safe mode, a restart in the same run leaves it, and a boot-breaking
# module is disabled and kept. It boots Android five times with the macOS
# launcher, so it is opt-in: name an installed release that carries root files
# and the safe_mode boot option.
set(UML_ANDROID_ROOT_SAFE_MODE_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory that the android-root-safe-mode test boots"
)
if(UML_ANDROID_ROOT_SAFE_MODE_RELEASE AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-root-safe-mode
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_root_safe_mode.py
            --release ${UML_ANDROID_ROOT_SAFE_MODE_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
        LABELS guest;boot;android
        TIMEOUT 5400
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# The launcher's restart-loop guard on an Android guest: a guest restarted after
# the launcher's 15 s window but before its boot finishes ends the launch with
# status 3 after eight boots, and restarts after finished boots (a reboot
# suite's) are never limited. It boots Android with the macOS launcher, so it
# is opt-in: name the release under test.
set(UML_ANDROID_RESTART_LOOP_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory that the android-restart-loop test boots"
)
if(UML_ANDROID_RESTART_LOOP_RELEASE AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-restart-loop
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_restart_loop.py
            --release ${UML_ANDROID_RESTART_LOOP_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
        LABELS guest;boot;android
        TIMEOUT 3600
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

set(UML_ANDROID_CTS_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory that the android-cts-campaign test qualifies"
)
set(UML_ANDROID_CTS_DIRECTORY
    ""
    CACHE PATH
    "The Android CTS package the android-cts-campaign test runs"
)
if(UML_ANDROID_CTS_RELEASE AND UML_ANDROID_CTS_DIRECTORY AND TARGET uml-darwin-android17)
    # The Mac modules of the release campaign. JAVA_HOME, UML_ANDROID_CTS_MEDIA and
    # UML_ANDROID_CTS_GUEST_WRAPPER reach the runner from the environment.
    get_filename_component(UML_ANDROID_CTS_RELEASE_NAME "${UML_ANDROID_CTS_RELEASE}" NAME)
    uml_add_integration_test(
        NAME android-cts-campaign
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_cts_campaign.py
            --release ${UML_ANDROID_CTS_RELEASE}
            --cts ${UML_ANDROID_CTS_DIRECTORY}
            --emulator $<TARGET_FILE:uml-darwin-android17>
            --place mac
            --output ${CMAKE_BINARY_DIR}/android-cts-campaign/${UML_ANDROID_CTS_RELEASE_NAME}
        LABELS guest;boot;android;cts
        TIMEOUT 172800
        PROCESSORS 10
        RESOURCE_GROUPS cpus:10
    )
endif()

# Test support only: a library the camera runner inserts into the launcher
# (DYLD_INSERT_LIBRARIES), which suspends the thread that serves the Virtio sound
# device for a while, as a busy host does to the worker its capture timeline
# runs on while the guest keeps running.
add_library(uml_audio_hold SHARED audio_hold.cpp)
set_target_properties(
    uml_audio_hold
    PROPERTIES PREFIX "" LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
)
target_compile_options(uml_audio_hold PRIVATE -Wall -Wextra -Werror)
target_compile_features(uml_audio_hold PRIVATE cxx_std_20)
add_dependencies(integration-test-binaries uml_audio_hold)

# A sound device that answers late (run_android_late_audio.py): with the thread
# that serves it stopped, the image's music player opens a track, and the output
# must go on to play at the rate of audio. It boots the release once.
set(UML_ANDROID_LATE_AUDIO_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory that the android-late-audio test boots"
)
if(UML_ANDROID_LATE_AUDIO_RELEASE AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-late-audio
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_late_audio.py
            --release ${UML_ANDROID_LATE_AUDIO_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
            --audio-hold-library $<TARGET_FILE:uml_audio_hold>
        LABELS guest;boot;android;audio
        TIMEOUT 1800
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# The host's cameras (routes p0030 and p0031 and the camera layouts): the runner
# boots the release with the launcher's synthetic camera and a camera layout on the
# vendor SKU, and checks the layout's features and media profiles, the cameras
# Android lists, one preview frame and one still of the camera application, and,
# in a blocked session, the same cameras with black frames and no still; a live
# session also records, and holds the sound of its recordings to real time through
# a stalled sound device and a stood-still guest. Its restart mode boots the release
# twice over the colour data that a lens's still taught and expects the same cameras
# to be listed again. Its video-lost mode tells the synthetic camera, through its
# test-only control pipe, that the application left the foreground while the video
# mode records, and expects the recording to end by itself with the clip saved, the
# application still in front and the camera to open again, and the video mode's
# viewfinder with no recording to be live again after the return (the release
# carries the last topics of route p0030). Its video-leave mode plays the application's
# leaving the foreground through the edge pipe of the test-only launcher
# (uml-darwin-android17-edge-test, which no product has) while the video mode records: the
# launcher ends the camera's running video, waits for the guest to stop its video streams
# and then holds the guest's GPU requests for a few seconds, and the recording must have
# ended before the hold landed. It boots Android with the macOS launcher, so it is opt-in:
# name the release under test.
set(UML_ANDROID_CAMERA_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory that the android-camera tests boot"
)
if(UML_ANDROID_CAMERA_RELEASE AND TARGET uml-darwin-android17)
    foreach(
        mode
        live
        blocked
        restart
        video-lost
        video-leave
    )
        set(camera_launcher uml-darwin-android17)
        if(mode STREQUAL "video-leave")
            set(camera_launcher uml-darwin-android17-edge-test)
        endif()
        if(mode STREQUAL "live")
            set(camera_test_name android-camera)
        else()
            set(camera_test_name android-camera-${mode})
        endif()
        uml_add_integration_test(
            NAME ${camera_test_name}
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/run_android_camera.py
                --release ${UML_ANDROID_CAMERA_RELEASE}
                --emulator $<TARGET_FILE:${camera_launcher}>
                --audio-hold-library $<TARGET_FILE:uml_audio_hold>
                --mode ${mode}
            LABELS guest;boot;android
            TIMEOUT 3600
            PROCESSORS 4
            RESOURCE_GROUPS cpus:4
        )
    endforeach()
endif()

# The front camera's stated orientation of 270 and the picture an application gets through
# Camera API 1: the runner boots Android with the launcher's synthetic phone whose front camera
# is presented half around, opens each camera with a probe application, and checks the
# orientation and facing the framework states and the frame the application receives. It boots
# Android with the macOS launcher, so it is opt-in: it takes the release the camera tests name.
if(UML_ANDROID_CAMERA_RELEASE AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-camera-front-orientation
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_camera_front.py
            --release ${UML_ANDROID_CAMERA_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
        LABELS guest;boot;android
        TIMEOUT 1800
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# The thermal HAL and the 30 fps cap (route p0007's display topic): the runner
# plays the host application over a vsock forward to the HAL's port and checks
# the thermal manager, the display manager's vote, SurfaceFlinger's render rate
# and the frame rates of the guest and the host at each severity. It boots
# Android with the macOS launcher, so it is opt-in: name the release under test.
set(UML_ANDROID_THERMAL_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory that the android-thermal test boots"
)
if(UML_ANDROID_THERMAL_RELEASE AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-thermal
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_thermal.py
            --release ${UML_ANDROID_THERMAL_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
        LABELS guest;boot;android
        TIMEOUT 3600
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# The device-orientation sensor (android/lineage-24/overlay/sensors) and the
# display rotation it drives: the runner plays the host application over a vsock
# forward to the motion port, sends orientation records and reads Android's
# rotation and sensor service, with auto-rotate on and off, applications that
# ask for an orientation, the lock screen and the setup wizard. It boots Android
# with the macOS launcher, so it is opt-in: name the release under test.
set(UML_ANDROID_ORIENTATION_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory that the android-orientation test boots"
)
if(UML_ANDROID_ORIENTATION_RELEASE AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-orientation
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_orientation.py
            --release ${UML_ANDROID_ORIENTATION_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
        LABELS guest;boot;android
        TIMEOUT 5400
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# The magnetometer (android/lineage-24/overlay/sensors) and the compass feature:
# the runner plays the host application over a vsock forward to the motion port
# with the androidboot.kernarium.compass=1 argument, and a foreground client (the
# motion probe, tests/integration/android/motion/build-apk.sh) registers a
# listener for the field the runner sends for each mount. A second boot without
# the argument checks that the image lists no sensor and declares no feature. It
# boots Android with the macOS launcher, so it is opt-in: name the release under
# test and the probe application's APK.
set(UML_ANDROID_COMPASS_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory that the android-compass test boots"
)
set(UML_ANDROID_COMPASS_PROBE_APK
    ""
    CACHE FILEPATH
    "AndariumMotionProbe.apk built by tests/integration/android/motion/build-apk.sh"
)
if(UML_ANDROID_COMPASS_RELEASE AND UML_ANDROID_COMPASS_PROBE_APK AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-compass
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_compass.py
            --release ${UML_ANDROID_COMPASS_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
            --probe-apk ${UML_ANDROID_COMPASS_PROBE_APK}
        LABELS guest;boot;android
        TIMEOUT 2400
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
    uml_add_integration_test(
        NAME android-compass-absent
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_compass.py
            --release ${UML_ANDROID_COMPASS_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
            --expect none
        LABELS guest;boot;android
        TIMEOUT 1800
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# The gamepad relay, a vendor daemon of the image's overlay
# (android/lineage-24/overlay/gamepad): the runner plays the host application
# over a vsock forward to the relay's port, creates a controller of each driver
# family and checks what Android sees (devices, keys, axes), what comes back
# (rumble, lights, the drivers' feature requests), hot plug, the relay's
# recovery, and the guest's cost per report. It boots Android with the macOS
# launcher, so it is opt-in: name the release under test and the probe app's
# APK (tests/integration/android/gamepad/build-apk.sh).
set(UML_ANDROID_GAMEPAD_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory that the android-gamepad test boots"
)
set(UML_ANDROID_GAMEPAD_PROBE_APK
    ""
    CACHE FILEPATH
    "AndariumGamepadProbe.apk that the android-gamepad test installs"
)
if(UML_ANDROID_GAMEPAD_RELEASE AND UML_ANDROID_GAMEPAD_PROBE_APK AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-gamepad
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_gamepad.py
            --release ${UML_ANDROID_GAMEPAD_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
            --probe-apk ${UML_ANDROID_GAMEPAD_PROBE_APK}
        LABELS guest;boot;android
        TIMEOUT 3600
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# The fingerprint sensor in the guest (android/lineage-24/overlay/biometric): the
# runner boots the release with a sensor SKU and the launcher's vsock forward to the
# sensor's port, connects the phone stand-in (biometric/host/responder.py) and
# drives the platform's own keystore, BiometricPrompt, lock screen and Settings
# through the probe application: the original keys, the enrolment, a scan per use
# and per window, a held request, a cut link and the refusals of the two new
# services, a changed or removed credential, a lock-out, and a second user and a
# work profile. android-biometric runs every stage that needs no other release's
# numbers; android-biometric-off (SKU none: no sensor, process, registration, port
# or Settings entry, and the same processes and log as a baseline release's off
# stage) and android-biometric-boot-time (the keyguard against a baseline
# release's) are registered only when their baseline is named; android-biometric-host
# replaces the phone stand-in with the application's own host code, when the
# built probe is named. Each boots Android
# with the macOS launcher, so they are opt-in: name the release under test and the
# probe application's APK (tests/integration/android/biometric/build-apk.sh).
set(UML_ANDROID_BIOMETRIC_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory that the android-biometric tests boot"
)
set(UML_ANDROID_BIOMETRIC_PROBE_APK
    ""
    CACHE FILEPATH
    "AndariumBiometricProbe.apk that the android-biometric tests install"
)
set(UML_ANDROID_BIOMETRIC_HOST_PROBE
    ""
    CACHE FILEPATH
    "andarium-faceid-probe, built from Andarium/AndariumCore (android-biometric-host)"
)
set(UML_ANDROID_BIOMETRIC_BASELINE_JSON
    ""
    CACHE FILEPATH
    "Result file of the off stage on a baseline release (android-biometric-off)"
)
set(UML_ANDROID_BIOMETRIC_BASELINE_KEYGUARD_SECONDS
    ""
    CACHE STRING
    "Seconds to the keyguard on a baseline release (android-biometric-boot-time)"
)
if(
    UML_ANDROID_BIOMETRIC_RELEASE
    AND UML_ANDROID_BIOMETRIC_PROBE_APK
    AND TARGET uml-darwin-android17
)
    set(_biometric_command
        ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/biometric/host/run_android_biometric.py
        --release
        ${UML_ANDROID_BIOMETRIC_RELEASE}
        --emulator
        $<TARGET_FILE:uml-darwin-android17>
        --probe-apk
        ${UML_ANDROID_BIOMETRIC_PROBE_APK}
    )
    uml_add_integration_test(
        NAME android-biometric
        COMMAND ${_biometric_command}
            --stages
            pin,keys-make,keys-check,enrol,prompt,hold,linkcut,refusals,pin-change,offline-removal,users,sigill
        LABELS guest;boot;android
        TIMEOUT 14400
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
    if(UML_ANDROID_BIOMETRIC_HOST_PROBE)
        # The application's own host code in the phone's place (biometric/README.md).
        uml_add_integration_test(
            NAME android-biometric-host
            COMMAND ${_biometric_command}
                --host-probe ${UML_ANDROID_BIOMETRIC_HOST_PROBE}
                --stages enrol,prompt,hold,linkcut,staletap,faceid
            LABELS guest;boot;android
            TIMEOUT 7200
            PROCESSORS 4
            RESOURCE_GROUPS cpus:4
        )
    endif()
    if(UML_ANDROID_BIOMETRIC_BASELINE_JSON)
        uml_add_integration_test(
            NAME android-biometric-off
            COMMAND ${_biometric_command}
                --stages off,sigill
                --baseline-json ${UML_ANDROID_BIOMETRIC_BASELINE_JSON}
            LABELS guest;boot;android
            TIMEOUT 3600
            PROCESSORS 4
            RESOURCE_GROUPS cpus:4
        )
    endif()
    if(UML_ANDROID_BIOMETRIC_BASELINE_KEYGUARD_SECONDS)
        uml_add_integration_test(
            NAME android-biometric-boot-time
            COMMAND ${_biometric_command}
                --stages boot-time,sigill
                --baseline-keyguard-seconds ${UML_ANDROID_BIOMETRIC_BASELINE_KEYGUARD_SECONDS}
            LABELS guest;boot;android
            TIMEOUT 3600
            PROCESSORS 4
            RESOURCE_GROUPS cpus:4
        )
    endif()
endif()

# What an NMEA listener is given when the host takes an approximate position back
# in the middle of an epoch (android/lineage-24/overlay/gnss, listener_sentences):
# nothing of that epoch, and the epochs after it. The test-only launcher
# uml-darwin-android17-gnss-test, which no product has, reports an approximate fix
# with an altitude, a speed and a course and withdraws it once, between the two
# buffers of one epoch; the runner reads the platform's own listeners through
# the location probe and requires the launcher's record of the cut in that run.
# It boots Android with the macOS launcher, so it is opt-in: name the release
# under test and the probe application's APK (tests/integration/android/location).
# android-gnss-test-launcher needs neither: it checks that only the test launcher
# takes the source and holds its code.
set(UML_ANDROID_GNSS_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory that the android-gnss-listener test boots"
)
set(UML_ANDROID_GNSS_PROBE_APK
    ""
    CACHE FILEPATH
    "AndariumLocationProbe.apk that the android-gnss-listener test installs"
)
if(TARGET uml-darwin-android17-gnss-test AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-gnss-test-launcher
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/../boot/run_launcher_refusals.py
            --emulator $<TARGET_FILE:uml-darwin-android17-gnss-test>
            --android-gnss-launchers $<TARGET_FILE:uml-darwin-android17>
        LABELS launcher;boot;gnss
        TIMEOUT 120
    )
    if(UML_ANDROID_GNSS_RELEASE AND UML_ANDROID_GNSS_PROBE_APK)
        uml_add_integration_test(
            NAME android-gnss-listener
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/run_android_gnss_listener.py
                --release ${UML_ANDROID_GNSS_RELEASE}
                --emulator $<TARGET_FILE:uml-darwin-android17-gnss-test>
                --probe-apk ${UML_ANDROID_GNSS_PROBE_APK}
            LABELS guest;boot;android;gnss
            TIMEOUT 1800
            PROCESSORS 4
            RESOURCE_GROUPS cpus:4
        )
    endif()
endif()

# The text-message service (android/lineage-24/overlay/sms): the runner plays the
# host application over a vsock forward to the service's port and sends the
# contract's frames. Its channel mode checks the channel (what the host may and
# what adb and the guest may not do, the service's domain, life and denials,
# every vsock listener of the guest); its record mode checks the delivery record
# across a crash, a reboot and fifty kills. Both boot Android with the macOS
# launcher, so they are opt-in: name the release under test and the probe's APK
# and DEX (tests/integration/android/sms/build-apk.sh). The runner's other modes
# and options (a proof build's rows, the variants with no Messaging or no SMS
# provider, the adbd topic, the kernel configuration) are run by hand.
set(UML_ANDROID_SMS_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory that the android-sms tests boot"
)
set(UML_ANDROID_SMS_PROBE_APK
    ""
    CACHE FILEPATH
    "AndariumSmsProbe.apk that the android-sms channel test installs"
)
set(UML_ANDROID_SMS_VSOCKPROBE_DEX
    ""
    CACHE FILEPATH
    "vsockprobe.dex that the android-sms channel test runs as the shell"
)
if(
    UML_ANDROID_SMS_RELEASE
    AND UML_ANDROID_SMS_PROBE_APK
    AND UML_ANDROID_SMS_VSOCKPROBE_DEX
    AND TARGET uml-darwin-android17
)
    foreach(mode channel record)
        uml_add_integration_test(
            NAME android-sms-${mode}
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/run_android_sms.py
                --release ${UML_ANDROID_SMS_RELEASE}
                --emulator $<TARGET_FILE:uml-darwin-android17>
                --probe-apk ${UML_ANDROID_SMS_PROBE_APK}
                --vsockprobe-dex ${UML_ANDROID_SMS_VSOCKPROBE_DEX}
                --mode ${mode}
            LABELS guest;boot;android
            TIMEOUT 3600
            PROCESSORS 4
            RESOURCE_GROUPS cpus:4
        )
    endforeach()
endif()

# The management console's sync on an Android guest, whose init leaves SysRq
# off: a file the guest holds dirty reaches the host's data image once sync
# replies, and survives a hard kill of the emulator. It boots Android with the
# macOS launcher, so it is opt-in: name the release under test.
set(UML_ANDROID_SYNC_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory that the android-sync test boots"
)
if(UML_ANDROID_SYNC_RELEASE AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-sync
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_sync.py
            --release ${UML_ANDROID_SYNC_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
        LABELS guest;boot;android
        TIMEOUT 3600
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# The old-application layer (android/lineage-24/overlay/oldapp): a probe
# application of its own, installed as an old (targetSdkVersion 10) and a
# modern (29) package, reads a Java byte[] the way a Dalvik-era game does,
# leaks local references and allocates below 2 GiB; the old package passes, the
# modern one is left alone. The release must carry the layer and its
# ActivityThread hook, so it is a release built from this repository's overlay
# (the accepted release predates them and fails it), and it boots Android with
# the macOS launcher, so the test is opt-in. The probe's native code is built
# with the host's clang++ and ld.lld (PATH).
set(UML_ANDROID_OLDAPP_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory, built with the old-application layer, that the android-oldapp test boots"
)
if(UML_ANDROID_OLDAPP_RELEASE AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-oldapp
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_oldapp.py
            --release ${UML_ANDROID_OLDAPP_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
        LABELS guest;boot;android
        TIMEOUT 3600
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# The 32-bit getdents call of an application process (route p0036 of android/lineage-24/patches): a
# probe application of its own, built for armeabi-v7a only, lists a directory with the old getdents
# system call (ARM 141) in a child process that inherits the application's seccomp filter, and
# reports whether the policy let the call through or ended the child with SIGSYS. The release must be
# built from this repository's route table (the accepted release predates the route and fails the
# test), and it boots Android with the macOS launcher, so the test is opt-in. The probe's native code
# is built with the host's clang++ and ld.lld (PATH).
set(UML_ANDROID_GETDENTS_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory, built with route p0036, that the android-getdents test boots"
)
if(UML_ANDROID_GETDENTS_RELEASE AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-getdents
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_getdents.py
            --release ${UML_ANDROID_GETDENTS_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
        LABELS guest;boot;android
        TIMEOUT 3600
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# The 32-bit zygote on demand (routes p0007 and p0037 of android/lineage-24/patches): no 32-bit zygote
# or 32-bit WebView relro process runs at a boot with no 32-bit package, the first 32-bit application
# launches without a restart, and a boot with one installed starts the zygote. The release must be built
# from this repository's route table, and it boots Android with the macOS launcher, so the test is
# opt-in. The probe's native code is built with the host's clang++ and ld.lld (PATH).
set(UML_ANDROID_BOOT_HOME_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory, built with routes p0007 and p0037, that the android-boot-home test boots"
)
if(UML_ANDROID_BOOT_HOME_RELEASE AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-boot-home
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_boot_home.py
            --release ${UML_ANDROID_BOOT_HOME_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
        LABELS guest;boot;android
        TIMEOUT 5400
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# The WebView renderer of an application (the pairing of a browser process and the renderer the image
# starts for it): a probe application with a visible WebView, in a 32-bit and a 64-bit build, shows many
# decoded images and goes quiet, the host trims its memory (`am send-trim-memory ... RUNNING_CRITICAL`)
# and the browser purges the discardable segments the renderer shares with it. The renderer of each
# application must live on. The image keeps the WebView provider's 64-bit ABI primary and starts a
# 32-bit application's renderer as a 32-bit process (p0007); a release that pairs a 32-bit browser with
# a 64-bit renderer fails the test by design. No workflow sets the variable; name a release to run it,
# and set it where the other guest runners are set. It boots Android with the macOS launcher, and the
# probe's native code is built with the host's clang++ and ld.lld (PATH).
set(UML_ANDROID_WEBVIEW_RENDERER_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory, built with the WebView renderer fix, that the android-webview-renderer test boots"
)
if(UML_ANDROID_WEBVIEW_RENDERER_RELEASE AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-webview-renderer
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_webview_renderer.py
            --release ${UML_ANDROID_WEBVIEW_RENDERER_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
        LABELS guest;boot;android
        TIMEOUT 3600
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# The guest kernel's vDSO (kernel/common/README.md, arm64 task interface) on
# Android: the probes of guest-vdso-* run as the shell user, and bionic's own
# clock_gettime, gettimeofday and time are checked to call the vDSO. The probes
# are built with the host's clang++ and ld.lld (PATH), and the test boots Android
# with the macOS launcher, so it is opt-in: name the release under test.
set(UML_ANDROID_VDSO_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory that the android-vdso test boots"
)
if(UML_ANDROID_VDSO_RELEASE AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-vdso
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_vdso.py
            --release ${UML_ANDROID_VDSO_RELEASE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
        LABELS guest;boot;android
        TIMEOUT 3600
        PROCESSORS 4
        RESOURCE_GROUPS cpus:4
    )
endif()

# The display edges helper (android/lineage-24/overlay/edges): the runner plays
# the host against a release built with the helper, at each golden-file display.
# It boots the release on a fresh data disk, applies the display's shapes and
# compares what `dumpsys display` shows with an independent model, runs the
# negative, duplicate, check, budget, kill and persistence cases, and passes the
# cutout strings of the golden file to the framework's parser through app_process.
# An unsigned proof image qualifies it before any release carries the helper.
set(UML_ANDROID_EDGES_RELEASE
    ""
    CACHE PATH
    "Installed Android release directory, built with the display edges helper, that the android-edges tests boot"
)
if(UML_ANDROID_EDGES_RELEASE AND TARGET uml-darwin-android17)
    foreach(
        display
        phone
        phone-odd
        cover
        notch
        inner
        ipad
        laptop
        landscape
    )
        uml_add_integration_test(
            NAME android-edges-${display}
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/run_android_edges.py
                --release ${UML_ANDROID_EDGES_RELEASE}
                --emulator $<TARGET_FILE:uml-darwin-android17>
                --display ${display}
            LABELS guest;boot;android
            TIMEOUT 3600
            PROCESSORS 4
            RESOURCE_GROUPS cpus:4
        )
    endforeach()
endif()

set(UML_ANDROID_SPEECH_RELEASE
    ""
    CACHE PATH
    "Unsigned Android proof image for the speech engine integration test"
)
set(UML_ANDROID_SPEECH_PROBE
    ""
    CACHE FILEPATH
    "Speech instrumentation APK for the speech engine integration test"
)
if(UML_ANDROID_SPEECH_RELEASE AND UML_ANDROID_SPEECH_PROBE AND TARGET uml-darwin-android17)
    uml_add_integration_test(
        NAME android-speech-proof
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_android_speech.py
            --release ${UML_ANDROID_SPEECH_RELEASE}
            --probe-apk ${UML_ANDROID_SPEECH_PROBE}
            --emulator $<TARGET_FILE:uml-darwin-android17>
        LABELS guest;boot;android
        TIMEOUT 3000
        PROCESSORS 8
        RESOURCE_GROUPS cpus:8
    )
endif()
