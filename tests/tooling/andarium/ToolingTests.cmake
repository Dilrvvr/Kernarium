# SPDX-License-Identifier: GPL-2.0-or-later

# The staging script stages the accepted release, and with --unsigned-proof a
# developer build's proof image, whose staged manifest (a golden file that
# AndariumCore's SystemInfo reads too) says it is a proof.
uml_add_tooling_shards(
    NAME andarium-stage-system-image
    SCRIPT ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_stage_system_image.py
    COUNT 2
    LABELS andarium
    TIMEOUT 120
)

# The recording of a release's graphics pipelines: what it holds and what is
# refused in one, accepting it with a scripted replay, the tooling build's patch
# series and the walk's reading of a screen.
uml_add_tooling_test(
    NAME andarium-graphics-recording
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_graphics_recording.py
    LABELS andarium;android
    TIMEOUT 60
)

# The tools' reading of a release's identity (staging, the archive check) agrees
# with the launcher's on every manifest of the shared table.
uml_add_tooling_test(
    NAME andarium-release-identity-readers
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_release_identity_readers.py
    LABELS andarium;android
    TIMEOUT 60
)

# The service types Android's apps find devices by: Info.plist's list, which
# the application hands the runtime, is one the user network takes whole.
uml_add_tooling_test(
    NAME andarium-local-discovery-types
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_local_discovery_types.py
    LABELS andarium
    TIMEOUT 30
)

uml_add_tooling_test(
    NAME andarium-device-support
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_andarium_support.py
    LABELS andarium;android
    TIMEOUT 30
)

# Every device run starts with free diagnostic-report slots: the counting, the
# move off the device, the refusals and, by source structure, that each device
# runner makes the check before it installs or launches anything.
uml_add_tooling_shards(
    NAME ios-device-report-slots
    SCRIPT ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_device_report_slots.py
    COUNT 3
    LABELS andarium;kernarium
    TIMEOUT 60
)

# A device run asks the UI automation host for a system alert before it
# installs (the kinds it names, the host that cannot be asked, that it never
# acts on the alert) and refuses a USB-only tool for a device that is not on
# this Mac's cable; each device runner's own use is tested with the runner.
uml_add_tooling_test(
    NAME ios-device-alert-precheck
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_device_alert_precheck.py
    LABELS andarium;kernarium
    TIMEOUT 60
)

# A device cabled to another Mac is reached through the device route
# (UML_IOS_DEVICE_ROUTE): the seam of every devicectl call, the report count,
# the system-alert question and the summaries' wall-clock note, with nothing
# changed when it is unset.
uml_add_tooling_test(
    NAME ios-device-route
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_ios_device_route.py
    LABELS andarium;kernarium
    TIMEOUT 60
)

uml_add_tooling_shards(
    NAME andarium-android-runner
    SCRIPT ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_android_runner.py
    COUNT 6
    LABELS andarium;android
    TIMEOUT 300
)

# The stand-in debugger that serves the JIT's request for executable memory on
# an iOS device: its decisions on a fake memory, and the host side's parts that
# need no device.
uml_add_tooling_test(
    NAME andarium-ios-jit-debugger
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_ios_jit_debugger.py
    LABELS andarium;android
    TIMEOUT 30
)

# The application's own touch feedback (the side keys, the rulers) plays through
# one modifier that a launch silencing haptics reaches: no view calls SwiftUI's
# or UIKit's feedback directly.
uml_add_tooling_test(
    NAME andarium-interface-feedback
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_interface_feedback.py
        --root ${PROJECT_SOURCE_DIR}
    LABELS andarium
    TIMEOUT 60
)

# Both applications measure Metal's shader cache as the first statement of their
# launch entry, before anything in the process can compile a pipeline, and the
# preview, which compiles the same entry without GuestHost's sources, carries a
# no-op of the same name.
uml_add_tooling_test(
    NAME andarium-metal-shader-cache-launch
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_metal_shader_cache_launch.py
        --root ${PROJECT_SOURCE_DIR}
    LABELS andarium;kernarium
    TIMEOUT 60
)

# The launch setting of a shader compile measurement, which empties the Metal
# shader cache, is in a Debug build and one that asks for it, never in a release
# build or a product launcher: the guard compiled each way and run, and the
# sources that could ask.
uml_add_tooling_test(
    NAME andarium-metal-shader-cache-cold-launch
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_metal_shader_cache_cold_launch.py
    LABELS andarium;kernarium
    TIMEOUT 300
)

# No field of an application asks an iPad for a number, decimal or phone pad,
# which floats there and ends the application when a tap outside it brings the
# floating keyboard back (an iPadOS defect): the sources, tests aside, name such
# a pad only in a statement that tests the idiom. The fixtures change one source
# each.
uml_add_tooling_test(
    NAME andarium-number-pad-keyboards
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_number_pad_keyboards.py
        --root ${PROJECT_SOURCE_DIR}
    LABELS andarium;kernarium
    TIMEOUT 60
)

# The developer-owned local settings of Andarium stay ignored whatever their
# name, and the tracked examples stay visible to Git.
uml_add_tooling_test(
    NAME andarium-local-config-ignore
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_local_config_ignore.py
        --root ${PROJECT_SOURCE_DIR}
    LABELS andarium
    TIMEOUT 60
)

# Send feedback is compiled in exactly when the build names a receiver, in Debug,
# Release and AltStore alike, and the preview never takes it: the resolved build settings
# of the tracked project with and without a receiver.
uml_add_tooling_test(
    NAME andarium-feedback-receiver-setting
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_feedback_receiver_setting.py
        --root ${PROJECT_SOURCE_DIR}
    LABELS andarium
    TIMEOUT 240
)

# The AltStore configuration is Release with the differences it names and no
# others (bundle identifier suffix, icon, the ALTSTORE and NO_JIT conditions, no
# update source), and its Info.plist, read through the preprocessor, has no
# stikdebug or update key: the resolved build settings of the tracked project.
uml_add_tooling_test(
    NAME andarium-altstore-configuration
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_altstore_configuration.py
        --root ${PROJECT_SOURCE_DIR}
    LABELS andarium
    TIMEOUT 300
)

# The source AltStore PAL reads names each version's package files in the
# releases of the packages repository alone, as the version and build say, with
# the privacy texts and entitlements of the AltStore build it lists; offline,
# with broken copies of the tracked file.
uml_add_tooling_test(
    NAME andarium-altstore-pal-source
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_altstore_pal_source.py
        --root ${PROJECT_SOURCE_DIR}
    LABELS andarium
    TIMEOUT 60
)

# No configuration compiles Bluetooth in or carries its usage text: the resolved
# build settings of the tracked project.
uml_add_tooling_test(
    NAME andarium-bluetooth-setting
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_bluetooth_setting.py
        --root ${PROJECT_SOURCE_DIR}
    LABELS andarium
    TIMEOUT 240
)

# The release build refuses an embedded artifact that is behind the commit it
# archives; the fixtures build a repository, a staged system and an application
# with a kernel carrying a banner and a configuration, and change one thing each.
# An unsigned proof image, in the staged or the packaged system, stops the build
# phase of an archive of Release or AltStore and no other build's.
uml_add_tooling_shards(
    NAME andarium-embedded-artifacts
    SCRIPT ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_check_embedded_artifacts.py
    ARGS CheckTests PartitionRecordTests RecordingTests ConfigParityTests BuildPhaseTests
    COUNT 3
    LABELS andarium;android;package
    TIMEOUT 240
)

# The Acknowledgements list must come from the notices of the accepted AOT artifact.
uml_add_tooling_shards(
    NAME andarium-embedded-artifacts-aot
    SCRIPT ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_check_embedded_artifacts.py
    ARGS AotTests
    COUNT 3
    LABELS andarium;android;package
    TIMEOUT 240
)

# The kernels Kernarium embeds are held to its archive the same way, and an
# accepted kernel built for another host/kernel ABI than the tree's fails every
# archive, whatever is decided.
uml_add_tooling_test(
    NAME andarium-embedded-artifacts-kernels
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_check_embedded_artifacts.py
        KernariumBuildPhaseTests KernelAbiTests
    LABELS andarium;kernarium;package
    TIMEOUT 240
)

# The x86_64 kernel is held to the application that embeds its runtime, which
# is Deckarium, the same way.
uml_add_tooling_test(
    NAME andarium-embedded-artifacts-x86-kernel
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_check_embedded_artifacts.py
        X86KernelTests
    LABELS andarium;package
    TIMEOUT 240
)

# The document pickers open the files a person picks as copies: no fileImporter
# in the application, no document picker without `asCopy: true` outside
# Shared/CopyDocumentPicker.swift, and each of its three call sites presents
# the copy-mode picker. The fixtures change one source each; the build phase "Check document
# pickers" runs the check on every build.
uml_add_tooling_test(
    NAME andarium-document-pickers
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_document_pickers.py
        --root ${PROJECT_SOURCE_DIR}
    LABELS andarium
    TIMEOUT 60
)

# What any archive of Release must satisfy beyond its embedded artifacts
# (scripts/check-release-archive.py, run by the same build phase): a profile
# link to X only with the developer's own handle, none of the build host's
# paths or a linker debug map in the host code, no test bundle or test
# framework, no linked test-support library, none of the settings that only
# the Simulator's runtimes read (the silent audio output), and anything of
# Bluetooth: its usage texts, background modes and required capabilities, and a
# load command for CoreBluetooth in any slice of the application's code; and,
# for the AltStore configuration, no background mode (no UIBackgroundModes key,
# no AVKit or MediaPlayer load command, none of the types and string tables of
# the window and the Now Playing card). The fixtures are application bundles,
# some around small linked libraries, that change one thing each; the
# executable must exist and be a whole Mach-O.
uml_add_tooling_test(
    NAME andarium-release-archive
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_check_release_archive.py
    LABELS andarium;package
    TIMEOUT 120
)

# The Acknowledgements resource names a project and its license text for each
# framework the application embeds and each library of its iOS device prefixes.
uml_add_tooling_test(
    NAME andarium-acknowledgements
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_acknowledgements.py
    LABELS andarium
    TIMEOUT 60
)

# The screenshot script takes one run at a time into a directory, refuses a
# second run at once and releases the directory however a run ends.
uml_add_tooling_test(
    NAME andarium-capture-screens
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_capture_screens.py
    LABELS andarium
    TIMEOUT 60
)

# The String Catalogs of the application: every string translated into each
# language in the state the editor writes, specifiers and plural categories
# that fit, no Google name but the notice's own, the permission texts and
# What's New notes present, and the catalog sync that follows the
# compiler's extraction.
uml_add_tooling_test(
    NAME andarium-localization
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_localization.py
    LABELS andarium
    TIMEOUT 180
)

# AndariumCore's String Catalog against what its own code extracts: the check
# of the application's catalogs that needs no Xcode build of the application.
# The package builds in the build tree and is kept between runs.
uml_add_tooling_test(
    NAME andarium-core-localization-sync
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_core_localization_sync.py
        --scratch ${CMAKE_BINARY_DIR}/andarium-core-localization
    LABELS andarium
    TIMEOUT 900
)

# Shortcuts offers "Open Android App", and its automatic shortcut, from iOS 27
# only: before it the apps are no entities, so the action has nothing to ask
# for. The declarations are @available(iOS 27.0, *) in the source, and the
# fixtures hold the extracted metadata's shape: an iOS 27.0 introduction beside
# the wildcard passes, the wildcard alone (offered on iOS 26) does not.
uml_add_tooling_test(
    NAME andarium-open-intent-availability
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_open_intent_availability.py
        --root ${PROJECT_SOURCE_DIR}
    LABELS andarium
    TIMEOUT 60
)

# The Simulator Vulkan runner passes only on a result bundle that holds its
# case as passed: xcodebuild succeeds on a skipped case, so a skipped, missing
# or failed case, a refused image bind in the application's output and a run
# past the time limit each fail.
uml_add_tooling_test(
    NAME andarium-simulator-vulkan-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_simulator_vulkan_runner.py
        --runner ${PROJECT_SOURCE_DIR}/tests/integration/android/run_andarium_simulator_vulkan.py
    LABELS andarium;gpu
    TIMEOUT 120
)

# A guest's start installs the uncaught-exception handler for the start record
# it has just written, so that a crash's name and reason reach the bug report
# (the recording is AndariumCore's `UncaughtExceptionRecordTests`).
uml_add_tooling_test(
    NAME andarium-uncaught-exception-note
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/andarium/test_uncaught_exception_note.py
        --root ${PROJECT_SOURCE_DIR}
    LABELS andarium
    TIMEOUT 60
)
