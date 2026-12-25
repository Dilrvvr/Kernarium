# SPDX-License-Identifier: GPL-2.0-or-later

# Each shard runs every COUNTth check of the verifiers part; together they run every check once.
uml_add_tooling_shards(
    NAME lineage24-builder-lane
    SCRIPT ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_builder_lane.py
    ARGS --source-root ${PROJECT_SOURCE_DIR} --part verifiers
    COUNT 3
    LABELS android;audit
    TIMEOUT 180
)

# The target-files verifier's fixtures: more than a thousand rejection cases, each a built archive and a
# verifier run. A shard runs the cases whose place is its index modulo the count, and the first also runs
# the accepted archives and the command-line checks; together the shards run every case once.
uml_add_tooling_shards(
    NAME lineage24-target-files-fixtures
    SCRIPT ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_builder_lane.py
    ARGS --source-root ${PROJECT_SOURCE_DIR} --part target-files
    COUNT 5
    LABELS android;audit
    TIMEOUT 300
)

# Checks that target-files shard deduplication is stable across 2 s ZIP time
# boundaries and that preliminary parser checks run only on the first shard.
uml_add_tooling_test(
    NAME lineage24-target-files-shard-stability
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_builder_lane_shards.py
    LABELS android;audit
    TIMEOUT 60
)

# The script that starts a new guest in the host's language: its guards, run with stub
# tools against the golden tags the host's tests read, and mutants of it.
uml_add_tooling_test(
    NAME lineage24-language-script
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_language_script.py
        --source-root ${PROJECT_SOURCE_DIR}
    LABELS android;audit
    TIMEOUT 180
)

# The tool that makes the table of languages a new guest can start in from a release's
# framework and Setup Wizard, run on synthetic resource tables.
uml_add_tooling_test(
    NAME lineage24-guest-language-table
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_guest_language_table.py
        --source-root ${PROJECT_SOURCE_DIR}
    LABELS android;audit
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME lineage24-aosp-patch-regenerator
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_aosp_patch_regenerator.py
        --source-root ${PROJECT_SOURCE_DIR}
    LABELS android;audit
    TIMEOUT 60
)

uml_add_tooling_test(
    NAME lineage24-routed-workspaces
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_routed_workspaces.py
        --source-root ${PROJECT_SOURCE_DIR}
    LABELS android;audit
    TIMEOUT 900
)

uml_add_tooling_test(
    NAME lineage24-mesa-venus-source-contract
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_mesa_venus_source_contract.py
        --source-root ${PROJECT_SOURCE_DIR}
    LABELS android;audit
    TIMEOUT 300
)

# TalkBack, eSpeak NG and libsonic are pinned in the metadata and in the
# dependency manifest alike, and a checkout is accepted only at its pin and
# its series' tree.
uml_add_tooling_test(
    NAME lineage24-accessibility-source-contract
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_accessibility_source_contract.py
        --source-root ${PROJECT_SOURCE_DIR}
    LABELS android;audit
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME lineage24-mesa-venus-port-generator
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_generate_mesa_venus_port.py
        --source-root ${PROJECT_SOURCE_DIR}
    LABELS android;audit
    TIMEOUT 60
)

uml_add_tooling_test(
    NAME lineage24-first-boot-precompile
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_precompile_first_boot_apps.py
        --source-root ${PROJECT_SOURCE_DIR}
    LABELS android;audit
    TIMEOUT 60
)

uml_add_tooling_test(
    NAME lineage24-sign-release
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_sign_release.py
        --source-root ${PROJECT_SOURCE_DIR}
    LABELS android;audit
    TIMEOUT 60
)

uml_add_tooling_test(
    NAME lineage24-release-contract
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_release_contract.py
        --source-root ${PROJECT_SOURCE_DIR}
    LABELS android;audit
    TIMEOUT 30
)

# The camera application's overlay, its patch series and the verifier name the same
# settings and values.
uml_add_tooling_test(
    NAME lineage24-camera-app-contract
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_camera_app_contract.py
        --source-root ${PROJECT_SOURCE_DIR}
    LABELS android;audit
    TIMEOUT 60
)

# The TalkBack the image builds is the package Andarium's screen-reader switch
# names, installed where the target-files verifier requires it.
uml_add_tooling_test(
    NAME lineage24-accessibility-package
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_accessibility_package.py
    LABELS android;audit
    TIMEOUT 60
)

# The licence modules of the series that build TalkBack and eSpeak NG name what
# each holds, for the image's NOTICE, with the text of every copyleft kind.
uml_add_tooling_test(
    NAME lineage24-accessibility-licenses
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_accessibility_licenses.py
    LABELS android;audit
    TIMEOUT 60
)

# The list of paths that decide a release names every producer, and the object
# IDs it yields do not depend on history.
uml_add_tooling_test(
    NAME lineage24-release-inputs
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_release_inputs.py
        --source-root ${PROJECT_SOURCE_DIR}
    LABELS android;audit
    TIMEOUT 60
)

# The root files a release can carry beside its system disk: the pin of the
# Magisk release they are made from, the patcher's orchestration, and the
# verifier that checks the patched init_boot against its own stock image.
uml_add_tooling_shards(
    NAME lineage24-magisk-root
    SCRIPT ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_magisk_root.py
    ARGS --source-root ${PROJECT_SOURCE_DIR}
    COUNT 2
    LABELS android;audit
    TIMEOUT 120
)

# The release manifest, installer and publisher carry the root files, and refuse
# a release whose root/ is partial, whose patched image does not verify against
# its own stock init_boot, or whose APK is not the pin.
uml_add_tooling_test(
    NAME lineage24-release-root
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_release_root.py
        --source-root ${PROJECT_SOURCE_DIR}
    LABELS android;audit
    TIMEOUT 120
)

# The manifest and its accepted descriptor record every system disk partition from
# schema 9 on, and each reader refuses a release with a partition missing, added or
# different, or rewritten as an older schema.
uml_add_tooling_test(
    NAME lineage24-release-partitions
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_release_partitions.py
        --source-root ${PROJECT_SOURCE_DIR}
    LABELS android;audit
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME android17-macos-launcher-options
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_boot_android.py
    LABELS android
    TIMEOUT 30
)

# The macOS Android launcher's own argument checks, on the built executable
# (registered where the Android CLI is part of the build).
if(TARGET uml-darwin-android17)
    # The colour test launcher joins the run where the build has one.
    set(_uml_colour_test_launcher "")
    if(TARGET uml-darwin-android17-colour-test)
        set(_uml_colour_test_launcher $<TARGET_FILE:uml-darwin-android17-colour-test>)
    endif()
    uml_add_tooling_test(
        NAME android17-launcher-arguments
        COMMAND ${Python3_EXECUTABLE} -B
            ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_android17_launcher_arguments.py
            $<TARGET_FILE:uml-darwin-android17>
            ${_uml_colour_test_launcher}
        LABELS android
        TIMEOUT 120
    )
endif()

# The desktop product launcher's refusal of the same options, where the build
# has one (the integration tree).
if(TARGET uml-darwin)
    uml_add_tooling_test(
        NAME desktop-launcher-colour-options
        COMMAND ${Python3_EXECUTABLE} -B
            ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_desktop_launcher_colour_options.py
            $<TARGET_FILE:uml-darwin>
        LABELS android
        TIMEOUT 120
    )
endif()

uml_add_tooling_test(
    NAME android17-instance-rules
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_android_instance.py
    LABELS android
    TIMEOUT 30
)

# Each Android runner's default adb forward port is its guest slot's first
# port, and its own fixed port outside a slot.
uml_add_tooling_test(
    NAME android-runner-slot-ports
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_slot_port_defaults.py
    LABELS android
    TIMEOUT 30
)

uml_add_tooling_test(
    NAME android17-root-safe-mode-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_root_safe_mode_runner.py
    LABELS android
    TIMEOUT 30
)

uml_add_tooling_test(
    NAME android17-adb-debugging-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_adb_debugging_runner.py
    LABELS android
    TIMEOUT 30
)

# The timer latency proof's judge and runner, on synthetic probe output and
# traces: a shift past the bound is decided, and a wait for a CPU is not
# charged to the timer.  The probe is also built for the host, to check its
# handling of the spinners.
uml_add_tooling_shards(
    NAME android17-timer-latency
    SCRIPT ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_timer_latency.py
    COUNT 2
    LABELS android
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME android17-guest-proc-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_guest_proc_runner.py
    LABELS android
    TIMEOUT 60
)

# The Vulkan smoke runner's reading of what the image's check prints, rendered from
# the check's own formats.
uml_add_tooling_test(
    NAME android17-vulkan-smoke-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_vulkan_smoke_runner.py
    LABELS android
    TIMEOUT 60
)

# The 24-bit RGB buffer runner's reading of what the image's check prints,
# against the check's output as guests printed it (fixtures of the accepted
# release and of an image with the allocator change) and the ways a run can
# be wrong.
uml_add_tooling_test(
    NAME android17-rgb888-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_rgb888_runner.py
    LABELS android
    TIMEOUT 60
)

# The Vulkan surface-format runner's reading of what the image's check prints,
# against the check's output on a release whose loader calls a missing entry
# point, on one that does not and on one that offers no 24-bit buffer.
uml_add_tooling_test(
    NAME android17-vk-surface-formats-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_vk_surface_formats_runner.py
    LABELS android
    TIMEOUT 60
)

# The colour extension runner's reading of a guest (the host's log, the virtio
# listing, the EDID, SurfaceFlinger's colour lines) and its judgment of each row,
# against what guests printed and the ways an observation can be wrong.
uml_add_tooling_test(
    NAME android17-colour-extension-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_colour_extension_runner.py
    LABELS android
    TIMEOUT 60
)

# The colour policy runner's reading of a guest (the scene tool's line,
# SurfaceFlinger's output layers, the composer's decision lines, the scanout
# patch against the host's descriptions) and its judgment of each row.
uml_add_tooling_test(
    NAME android17-colour-policy-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_colour_policy_runner.py
    LABELS android
    TIMEOUT 60
)

# The bounds of the half-float image plane in the framework and media NDK
# patches, compiled from the patches and tried at their edges; nothing boots.
uml_add_tooling_test(
    NAME android17-half-float-plane-guard
    COMMAND ${CMAKE_COMMAND} -E env UML_CXX=${CMAKE_CXX_COMPILER}
        ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_half_float_plane_guard.py
    LABELS android
    TIMEOUT 60
)

# The 10-bit and half-float runner's reading of what the image's check prints,
# its judgment of the composed screen, and the ways a run can be wrong.
uml_add_tooling_test(
    NAME android17-wide-render-targets-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_wide_render_targets_runner.py
    LABELS android
    TIMEOUT 60
)

uml_add_tooling_test(
    NAME android17-installation-identity-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_installation_identity_runner.py
    LABELS android
    TIMEOUT 30
)

# The package of the service discovery probe: the hand-assembled DEX read back, and
# the manifest that lets a shell start it.
uml_add_tooling_test(
    NAME android17-nsd-probe-package
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_nsd_probe.py
    LABELS android
    TIMEOUT 30
)

uml_add_tooling_test(
    NAME android17-upgrade-lock-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_upgrade_lock_runner.py
    LABELS android
    TIMEOUT 30
)

uml_add_tooling_test(
    NAME android17-provision-helper
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_android_provision.py
    LABELS android
    TIMEOUT 30
)

uml_add_tooling_test(
    NAME android17-oobe-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_oobe_runner.py
    LABELS android
    TIMEOUT 30
)

# The thermal runner's reading of the guest's dumps, and the records it sends.
uml_add_tooling_test(
    NAME android17-thermal-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_thermal_runner.py
    LABELS android
    TIMEOUT 30
)

# The orientation runner without a guest: the wire against the golden frames,
# the parsers of the dumps it reads, the rotation each request earns, its host
# against a fake guest on loopback, and the probe application's manifest.
uml_add_tooling_test(
    NAME android17-orientation-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_orientation_runner.py
    LABELS android
    TIMEOUT 60
)

# The GNSS listener runner without a guest: the launcher's record of the cut parsed
# and judged on records it must accept and records that differ one way at a time (a
# cut that did not land is never a pass), the probe's result judged (the leak of an
# image without the listener fix, a listener given nothing after the cut), the whole
# run against a scripted guest, and the names it shares with the probe and the source.
uml_add_tooling_test(
    NAME android17-gnss-listener-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_gnss_listener_runner.py
    LABELS android
    TIMEOUT 60
)

# The Old app compatibility runner without a guest: the probe packages (manifests,
# the stand-in library, the probe's script), the parsers, and every step against
# a scripted image that follows the contract and differs one way at a time.
uml_add_tooling_test(
    NAME android17-oldapp-switch-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_oldapp_switch_runner.py
    LABELS android
    TIMEOUT 120
)

# The tests that compile or run Java, or sign a package, need the host's JDK
# (tests/tooling/android/jdk_requirement.py says which one it is) and fail without
# one. This states that prerequisite by itself.
uml_add_tooling_test(
    NAME android17-jdk-prerequisite
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_jdk_prerequisite.py
    LABELS android
    TIMEOUT 120
)

# That choice and that failure, against fake JDKs: which one is taken, which are
# refused, that no such test skips or declares a skip status.
uml_add_tooling_test(
    NAME android17-jdk-requirement
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_jdk_requirement.py
        --ctest ${CMAKE_CTEST_COMMAND}
        --build-dir ${CMAKE_BINARY_DIR}
    LABELS android
    TIMEOUT 300
)

# The Old app compatibility shell command's logic on a plain JVM: the eligibility
# rule, the listing, the writes and the exit statuses against a fake platform.
uml_add_tooling_test(
    NAME android17-oldapp-switch-command
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_oldapp_switch_command.py
    LABELS android
    TIMEOUT 300
)

# The two tests below compile and run a Java test on a copy of the sources for each Java mutant, on the rows
# that mutant must fail and no others (the unmutated test runs them all), so about a minute of a process that
# mostly waits, and each runs as two shards that CTest runs side by side (`--shard INDEX/COUNT`,
# mutation_shards.py): together the shards run every mutant once, and the first also runs the checks of the
# tracked files. A shard repeats the run of the unmutated test, which is about a third of its time; a bound
# is several times the time of a shard among the other tests of a gate.
# android17-mutation-shards holds that the registered shards cover every case, and android17-jdk-requirement
# that each fails without a JDK.
function(_uml_add_android_mutation_shards PREFIX SCRIPT COUNT SHARD_TIMEOUT)
    math(EXPR _last "${COUNT} - 1")
    foreach(_index RANGE ${_last})
        math(EXPR _number "${_index} + 1")
        uml_add_tooling_test(
            NAME ${PREFIX}-shard${_number}
            COMMAND ${Python3_EXECUTABLE} -B
                ${PROJECT_SOURCE_DIR}/tests/tooling/android/${SCRIPT}
                --shard ${_index}/${COUNT}
            LABELS android
            TIMEOUT ${SHARD_TIMEOUT}
        )
    endforeach()
endfunction()

# The icon renderer (android/lineage-24/overlay/app_icons, the app KernariumIcons): what it shares with
# kernarium_apps (the shell user's uid, the shape of a request, a path's rules, the sizes and bounds) on a plain
# JVM and again with one rule removed at a time, where the named rows must fail; and, as text with a mutant for
# each rule, what its provider, worker, drawing and service must do and must not touch, with its manifest
# (unprivileged, direct-boot aware, a guarded provider and an isolated service, nothing else) and build file.
_uml_add_android_mutation_shards(android17-icon-renderer test_icon_renderer.py 2 240)

# The launcher-application shell command (android/lineage-24/overlay/app_shortcuts) on a plain JVM:
# the component grammar, the labels' escaping and bounds, the listing's rule, digest and icon keys,
# the framing of every answer read back by a parser of the test's own, the icon records, the launch's
# refusals and argument vector, how a start's output is read, the child process (real processes), the
# icon source's bound, the resource files' order and the exit statuses against a fake platform, and
# again with one rule removed at a time, where the named rows must fail. It also checks the image's
# wiring of the command (product, build check, verifier list, no policy), that the sources write and
# open nothing, and what the Android glue must not do (as text, each rule with a mutant).
_uml_add_android_mutation_shards(android17-app-shortcuts-command test_app_shortcuts_command.py 2 240)

# The shards above, as CTest registers them, run every case of the two whole tests once: one count, each index
# once, nothing that runs a script whole beside them, and the cases of the shards together are the whole's.
uml_add_tooling_test(
    NAME android17-mutation-shards
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_mutation_shards.py
        --ctest ${CMAKE_CTEST_COMMAND}
        --build-dir ${CMAKE_BINARY_DIR}
    LABELS android
    TIMEOUT 120
)

# The launcher-application runner without a guest: the probe packages (manifests read back, the bad icon and
# the caller), the strict parsers of the command's answers (each deviation of a header, a row, a label and an
# icon record, and of the sampler's answer), the judgement of what the tool's process holds and of the
# renderer's two processes, and every step against a scripted guest that follows the contract and differs one
# way at a time.
uml_add_tooling_test(
    NAME android17-app-shortcuts-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_app_shortcuts_runner.py
    LABELS android
    TIMEOUT 300
)

# The text message service's logic on a plain JVM: the PDUs it builds, read back
# with the platform's own UTF-16 decoder, the request's parsing and the answers,
# the delivery record (never twice, at every point a request can end at), and the
# host channel's server, frame and admission over stand-ins for the platform's
# socket classes. It compiles with --release 14, the lowest its sources need.
uml_add_tooling_test(
    NAME android17-sms-service
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_sms_service.py
    LABELS android
    TIMEOUT 300
)

# The display edges helper: its manifest, allowlist, module and policy sources
# against the contract (no exported component, two permissions, one property
# only its domain sets, two overlay slots and five resources), its logic on a
# plain JVM against the golden file that the host's tests read too and a fake
# overlay manager, display and clock (grammar, shapes, containment, slots,
# trial, budget, quarantine, and the engine killed at each step of a run), and
# its Android glue compiled against stand-ins for the platform classes.
uml_add_tooling_test(
    NAME android17-edges-helper
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_edges_helper.py
    LABELS android
    TIMEOUT 300
)

# The display edges runner without a guest: the golden file's reading, its model
# of what a body requires against the cutout strings of the file, its comparison
# (containment), its readers of the guest's dumps against dumps captured from an
# Android 17 guest, the request and answer protocol over a scripted guest, the
# catalogue of checks and the checks that a failure of an earlier one must not
# break, and the parser probe's DEX read back with an independent reader.
uml_add_tooling_test(
    NAME android17-edges-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_edges_runner.py
    LABELS android
    TIMEOUT 120
)

# The media bridge reader (android/lineage-24/overlay/media_bridge, the shell command kernarium_media that Andarium
# runs to show Android's playing media on the iOS Lock Screen): its build file and wrapper, the product's and the
# verifier's lines for it, that it has no policy and that its sources name nothing a reader of the media session must
# not touch; every bound that the golden frames' header states against Protocol.java; its logic on a plain JVM against
# the golden frames that the host's tests read too (the frames byte for byte, what the tool refuses, text and picture
# bounds, pacing, change detection, the picture's order and budget, commands and their answers, and the tool's
# lifetime on real streams); the same again with one rule removed at a time, where the named test must fail; and its
# Android glue compiled against stand-ins for the platform classes.
uml_add_tooling_test(
    NAME android17-media-bridge
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_media_bridge.py
    LABELS android
    TIMEOUT 900
)

# The media bridge guest runner without a guest: its decoder and encoders against every
# vector of the golden file, the order, serial, picture and rate judgement of a
# stream, the music files it writes read back by an independent reader, and its steps
# against a stand-in tool that speaks the protocol over real pipes, with one rule
# removed at a time.
uml_add_tooling_test(
    NAME android17-media-bridge-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_media_bridge_runner.py
    LABELS android
    TIMEOUT 300
)

# The old-application runner without a guest: the probe application's two
# packages (manifest, DEX file, libraries built for armv7 when the host has the
# tools), the verdicts, the permission review and the commands it sends.
uml_add_tooling_test(
    NAME android17-oldapp-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_oldapp_runner.py
    LABELS android
    TIMEOUT 120
)

# The getdents runner without a guest: the probe package (manifest, DEX file, the library built for
# armv7 when the host has the tools), the verdicts that tell a pass from a kill by the app seccomp
# policy, and every step against a scripted guest that differs one way at a time.
uml_add_tooling_test(
    NAME android17-getdents-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_getdents_runner.py
    LABELS android
    TIMEOUT 120
)

# The boot-home runner without a guest: the reading of the event log and of `ps`, the judgements of
# the steps against scripted guests that differ one way at a time, and the topics it qualifies.
uml_add_tooling_test(
    NAME android17-boot-home-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_boot_home_runner.py
    LABELS android
    TIMEOUT 120
)

# The WebView renderer runner without a guest: the probe package (manifest, DEX file, the library built
# for both ABIs when the host has the tools), the readings of the log (the page's reports, a tombstone,
# the lock word, the process chain), and a case against scripted guests that differ one way at a time.
uml_add_tooling_test(
    NAME android17-webview-renderer-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_webview_renderer_runner.py
    LABELS android
    TIMEOUT 120
)

# The compass runner without a guest: the wire against the golden frames (the
# magnetic field records and the 20-byte "ANC3" frame), the oracle of the four
# mounts and the compass points, the parsers of what the guest prints, its host
# against a fake guest on loopback, and the launch-state check against scripted
# answers.
uml_add_tooling_test(
    NAME android17-compass-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_compass_runner.py
    LABELS android
    TIMEOUT 60
)

# The Wi-Fi network runner's reading of the guest's status, listing, dumps and
# overlay list, and of the boot script's settle time; its upgrade checks against
# scripted answers.
uml_add_tooling_test(
    NAME android17-wifi-network-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_wifi_network_runner.py
    LABELS android
    TIMEOUT 60
)

# The guest's Wi-Fi network script, the real text under sh, against a fake Wi-Fi
# framework with a config store, a memory list and a persistent marker: a stop
# before the store wrote the network, a save before the store is read, and every
# marker-2 state; mutants of the script must fail a case.
uml_add_tooling_shards(
    NAME android17-wifi-network-script
    SCRIPT ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_wifi_network_script.py
    COUNT 4
    LABELS android
    TIMEOUT 360
)

# The video-suspend runner's suspend step against a fake guest: a host GPU reset
# across the wake fails it by that name, and the shared reader of the launcher's
# log that the Wi-Fi network runner uses as well; and its start_guest, which the
# sync and vDSO runners share, against a stand-in emulator: a start that fails
# or is interrupted stops the emulator it launched.
uml_add_tooling_test(
    NAME android17-video-suspend-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_video_suspend_runner.py
    LABELS android
    TIMEOUT 30
)

# The start_guest of the thermal, keyboard and mouse, gamepad, camera, Wi-Fi
# network and orientation runners (the compass and old-application runners
# start through the orientation runner's) against a stand-in emulator and an
# adb that does nothing: a start that fails or is interrupted stops the
# emulator it launched, and a guest that booted is returned running.
uml_add_tooling_test(
    NAME android17-runner-start-failure
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_runner_start_failure.py
    LABELS android
    TIMEOUT 180
)

# The gamepad runner without a guest: the host's end of the wire against the
# golden frames and the C++ header, the controller families against the
# drivers' own report structures, the parsers of what the guest prints, the
# checks, and the reader thread against a fake relay on loopback.
uml_add_tooling_test(
    NAME android17-gamepad-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_gamepad_runner.py
    LABELS android
    TIMEOUT 60
)

# The fingerprint sensor's host-side codec without a guest: the guest's golden frames
# and C++ constants against what the codec produces and refuses, and the contract's
# rules for frames, streams and the order of a link.
uml_add_tooling_test(
    NAME android17-biometric-wire
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_biometric_wire.py
    LABELS android
    TIMEOUT 60
)

# The fingerprint proof's phone stand-in without a guest: the handshake, the tag a
# match returns and an AUTH must carry, the scenario's queue and default (a default of
# hold stops the sensor's retry), a held request and its CANCEL, the faults it must
# survive and the log (no nonce, tag or secret).
uml_add_tooling_test(
    NAME android17-biometric-responder
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_biometric_responder.py
    LABELS android
    TIMEOUT 120
)

# The fingerprint proof's runner without a guest: its parsers, the verdict rules, the
# reading of the caller probe, how stages are reported and the exit status (an
# illegal instruction fails the run), the launcher command, the responder handle and
# the commands it sends against the probe application's source.
uml_add_tooling_test(
    NAME android17-biometric-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_biometric_runner.py
    LABELS android
    TIMEOUT 120
)

# The text-message runner without a guest: its frames and requests against the
# golden file, the record file it writes, its readers of the guest's logs and
# dumps, its judgements of a round of rows, its host and adb-server client
# against fakes on loopback, the catalogue of rows, and a parse of the probe's
# sources and build script.
uml_add_tooling_test(
    NAME android17-sms-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_sms_runner.py
    LABELS android
    TIMEOUT 120
)

# The text message holder on the host: its source compiled as it is and run
# against the handoff socket as init makes it (bound, not listening), a vsock
# port stood in for by a unix socket, the waker's property, the descriptor
# passed to the service alone, and the next wake after a session.
uml_add_tooling_test(
    NAME android17-sms-holder
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_sms_holder.py
    LABELS android
    TIMEOUT 300
)

# The keyboard and mouse runner's reading of the guest's input dump and of the
# probe's log, its VNC client's wire, and its key table against the launcher's.
uml_add_tooling_test(
    NAME android17-keymouse-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_keymouse_runner.py
    LABELS android
    TIMEOUT 30
)

# The camera runner's plan for every layout, its reading of the guest's dumps,
# screenshot and still, and its arguments against the launcher's option parser.
uml_add_tooling_test(
    NAME android17-camera-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_camera_runner.py
    LABELS android
    TIMEOUT 60
)

# The front camera runner without a guest: the chart read at each of a frame's
# turns and mirrors, the probe's statement and the camera service's dump, the
# verdict for each camera, and the probe application's package.
uml_add_tooling_test(
    NAME android17-camera-front-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_camera_front_runner.py
    LABELS android
    TIMEOUT 120
)

# What the camera HAL does when the host ends the video of a camera (the
# application left the foreground): the callback path of the sensor is run, the
# series' own source compiled against stub headers, and the wiring of the rest
# of the series is read as text; nothing boots.
uml_add_tooling_test(
    NAME android17-camera-device-lost
    COMMAND ${CMAKE_COMMAND} -E env UML_CXX=${CMAKE_CXX_COMPILER}
        ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_camera_device_lost.py
    LABELS android
    TIMEOUT 180
)

# A result of the camera HAL states the crop region its centred camera applies,
# so that the zoom the camera service splits into a ratio and a residual region
# joins again in the result; a structural check of what the series does to the
# request state, the rule itself is a unit row.
uml_add_tooling_test(
    NAME android17-camera-crop-region
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_camera_crop_region.py
    LABELS android
    TIMEOUT 120
)

# The microG spoofing probe's sources agree with each other and with the
# certificate LineageOS compares with, and its runner reads `am instrument`.
uml_add_tooling_test(
    NAME android17-microg-probe
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_microg_probe.py
    LABELS android
    TIMEOUT 60
)

# The camera layouts: the closed set of names the host composes, their fallback
# order, and the permission, media profiles and init files the generator renders
# from them (overlay/camera/generated holds exactly its output).
uml_add_tooling_test(
    NAME android17-camera-layouts
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_camera_layouts.py
    LABELS android
    TIMEOUT 30
)

# The guest half of the clipboard bridge, compiled and run on the host's JDK.
uml_add_tooling_test(
    NAME lineage24-clipboard-guest
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_clipboard_guest.py
    LABELS android
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME lineage24-clipboard-relay-mutants
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_clipboard_guest.py --relay-mutants
    LABELS android
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME android17-speech-engine
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_speech_engine.py
    LABELS android
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME android17-speech-runner
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_speech_runner.py
    LABELS android
    TIMEOUT 30
)

# The Android CTS campaign without a guest: its tracked module and known-failure lists, the
# planner and shards, tradefed's arguments, the resume of a campaign folder, the followup jobs,
# the verdict, the device worker against a stand-in device, and the aapt stand-in. The device
# worker's waits are real, so the tests run in six shares that each take a sixth of the time.
set(_uml_cts_campaign_shares 6)
foreach(_uml_cts_campaign_share RANGE 1 ${_uml_cts_campaign_shares})
    uml_add_tooling_test(
        NAME android17-cts-campaign-${_uml_cts_campaign_share}
        COMMAND ${Python3_EXECUTABLE} -B
            ${PROJECT_SOURCE_DIR}/tests/tooling/android/test_android_cts_campaign.py
            --source-root ${PROJECT_SOURCE_DIR}
            --part ${_uml_cts_campaign_share}/${_uml_cts_campaign_shares}
        LABELS android;cts
        TIMEOUT 180
    )
endforeach()
