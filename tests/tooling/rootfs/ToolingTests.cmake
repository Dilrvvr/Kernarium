# SPDX-License-Identifier: GPL-2.0-or-later

uml_add_tooling_test(
    NAME rootfs-provisioning
    COMMAND ${Python3_EXECUTABLE}
        ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_provision.py
    LABELS rootfs;provisioning
    TIMEOUT 120
)

# The integration tree stops at configure unless UML_INTEGRATION_ROOTFS has the
# size tools/rootfs/manifest.json pins (cmake/UmlIntegrationRootfs.cmake); the
# rows run the check on sparse images, and a module that stops comparing fails
# them.
uml_add_tooling_test(
    NAME rootfs-integration-identity
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_integration_rootfs_identity.py
        --cmake ${CMAKE_COMMAND}
        --module ${PROJECT_SOURCE_DIR}/cmake/UmlIntegrationRootfs.cmake
        --manifest ${PROJECT_SOURCE_DIR}/tools/rootfs/manifest.json
        --integration-lists ${PROJECT_SOURCE_DIR}/tests/integration/CMakeLists.txt
    LABELS rootfs;audit
    TIMEOUT 120
)

# The x86-64 LTP producer pins the release tag's commit and a Debian snapshot,
# and its README names the LTP it builds.
uml_add_tooling_test(
    NAME rootfs-ltp-x86-64-pins
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_ltp_x86_64_pins.py
    LABELS rootfs;audit
    TIMEOUT 30
)

# The arm64 LTP derivation checks its source, its pins and its result.
uml_add_tooling_shards(
    NAME rootfs-ltp-arm64-image
    SCRIPT ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_ltp_arm64_image.py
    COUNT 2
    LABELS rootfs;audit
    TIMEOUT 30
)

uml_add_tooling_test(
    NAME rootfs-overlay-launcher-options
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_boot_overlay_systemd.py
        --launcher ${PROJECT_SOURCE_DIR}/tools/boot-overlay-systemd.sh
    LABELS rootfs;audit
    TIMEOUT 30
)

# tools/rootfs/vulkan/build-runtime.py issues the sealer's own configure
# options in order and stages the result, on recorded commands.
uml_add_tooling_test(
    NAME rootfs-vulkan-build-runtime
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_vulkan_build_runtime.py
    LABELS rootfs;vulkan;audit
    TIMEOUT 60
)

# The Vulkan runtime tools' `arch` layout (usr/lib, pacman's database) beside the
# `debian` one, on synthetic roots.
uml_add_tooling_test(
    NAME rootfs-vulkan-arch-layout
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_vulkan_arch_layout.py
    LABELS rootfs;vulkan;audit
    TIMEOUT 60
)

# The Deckarium image producer: its lock, audit, storage stage, launcher and
# provenance, on synthetic trees. The audit runs a few hundred times, each time
# on a tree with one change in it, so the module runs as several shards that
# CTest runs side by side (`--shard INDEX/COUNT`, automation_shards.py):
# together they run every test once. The count is the module's own SHARDS.
set(UML_IMAGE_AUDIT_SHARDS 16)
math(EXPR _last "${UML_IMAGE_AUDIT_SHARDS} - 1")
foreach(_index RANGE ${_last})
    math(EXPR _number "${_index} + 1")
    uml_add_tooling_test(
        NAME rootfs-steam-x86-64-image-audit-shard${_number}
        COMMAND ${Python3_EXECUTABLE} -B
            ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_steam_x86_64_image.py
            --shard ${_index}/${UML_IMAGE_AUDIT_SHARDS}
        LABELS rootfs;steam;x86_64;audit
        TIMEOUT 120
    )
endforeach()

# Steam's Deck mode in the Deckarium image: the settings its first-start pages choose, the stand-ins for
# what it asks of a handheld, and the data disk's two-number layout rule.
uml_add_tooling_test(
    NAME rootfs-steam-x86-64-deck-mode
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_steam_x86_64_deck_mode.py
    LABELS rootfs;steam;x86_64;audit
    TIMEOUT 120
)

# The Plasma desktop of the Deckarium image: the switch between it and Steam's session, the units that
# keep the two apart, and the launchers of the desktop folder.
uml_add_tooling_test(
    NAME rootfs-steam-x86-64-desktop
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_steam_x86_64_desktop.py
        --rest
    LABELS rootfs;steam;x86_64;audit
    TIMEOUT 120
)

# The desktop's session wrapper, which polls its session manager and the lock screen: a process for each
# look.
uml_add_tooling_test(
    NAME rootfs-steam-x86-64-desktop-session
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_steam_x86_64_desktop.py
        --session
    LABELS rootfs;steam;x86_64;audit
    TIMEOUT 120
)

# The Bazaar icon and what the desktop's scripts say in each language.
uml_add_tooling_test(
    NAME rootfs-steam-x86-64-desktop-words
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_steam_x86_64_desktop.py
        --words
    LABELS rootfs;steam;x86_64;audit
    TIMEOUT 120
)

# What the image tells the app while Steam starts: the status line, its reader, the units that
# carry it, and the lists the app reads.
uml_add_tooling_test(
    NAME rootfs-steam-x86-64-boot-progress
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_steam_x86_64_progress.py
    LABELS rootfs;steam;x86_64;audit
    TIMEOUT 120
)

# The vCPUs the supervisor keeps a game, the sound and the rest of the session on.
uml_add_tooling_test(
    NAME rootfs-steam-x86-64-affinity
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_steam_x86_64_affinity.py
    LABELS rootfs;steam;x86_64;audit
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME rootfs-steam-x86-64-installer-fetch
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_steam_x86_64_fetch.py
    LABELS rootfs;steam;x86_64;audit
    TIMEOUT 30
)

# prepare-base.sh against stub tools: the builder root's resolver, the reuse of
# the base root and the base's required commands.
uml_add_tooling_shards(
    NAME rootfs-steam-x86-64-prepare-base
    SCRIPT ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_steam_x86_64_prepare_base.py
    COUNT 4
    LABELS rootfs;steam;x86_64;audit
    TIMEOUT 240
)

# prepare-base.sh against the same stubs: the keyring package's signature, the
# Debian packages it unpacks, the keyring agents' cleanup and an unfinished
# publication of the roots.
uml_add_tooling_shards(
    NAME rootfs-steam-x86-64-prepare-base-trust
    SCRIPT ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_steam_x86_64_prepare_base_trust.py
    COUNT 3
    LABELS rootfs;steam;x86_64;audit
    TIMEOUT 240
)

# prepare-inputs.py driving the real prepare-base.sh over the same stubs: the
# keyring package's signature stops the build before any transaction.
uml_add_tooling_test(
    NAME rootfs-steam-x86-64-prepare-chain
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_steam_x86_64_prepare_chain.py
    LABELS rootfs;steam;x86_64;audit
    TIMEOUT 240
)

# The packages the image builds itself: the table's pins, the recipes, each row's
# outcome and the receipt, with a stand-in for makepkg.
uml_add_tooling_test(
    NAME rootfs-steam-x86-64-own-packages
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_steam_x86_64_own_packages.py
    LABELS rootfs;steam;x86_64;audit
    TIMEOUT 60
)

# The manifest of the pinned packages' files that the image audit compares the tree with.
uml_add_tooling_test(
    NAME rootfs-steam-x86-64-package-files
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_steam_x86_64_package_files.py
    LABELS rootfs;steam;x86_64;audit
    TIMEOUT 60
)

# The Arch repository lists: the version comparison, the dependency matching
# and the closure of a package list.
uml_add_tooling_test(
    NAME rootfs-steam-x86-64-arch-repo
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_steam_x86_64_arch_repo.py
    LABELS rootfs;steam;x86_64;audit
    TIMEOUT 60
)

uml_add_tooling_test(
    NAME rootfs-steam-x86-64-resolver
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_steam_x86_64_resolver.py
    LABELS rootfs;steam;x86_64;audit
    TIMEOUT 60
)

# The image release: manifest and schema, the input list, publish, verify,
# accept and stage, on a synthetic repository and build output.
uml_add_tooling_shards(
    NAME rootfs-steam-x86-64-release
    SCRIPT ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_steam_x86_64_release.py
    COUNT 3
    LABELS rootfs;steam;x86_64;audit
    TIMEOUT 240
)

# The guest graphics runtime's binding to the prepared roots it was built in: the receipt, build.sh's gate,
# provenance, publication and release verification.
uml_add_tooling_test(
    NAME rootfs-steam-x86-64-graphics-inputs
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_steam_x86_64_graphics_inputs.py
    LABELS rootfs;steam;x86_64;audit
    TIMEOUT 120
)

# Deckarium's acknowledgements test runs only where its repository is checked out; what it builds on here is
# walked in every checkout.
uml_add_tooling_test(
    NAME rootfs-steam-x86-64-acknowledgements-interfaces
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_deckarium_acknowledgements_interfaces.py
    LABELS rootfs;steam;x86_64;audit
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME rootfs-steam-x86-64-ramdisk-licences
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_deckarium_ramdisk_licences.py
    LABELS rootfs;steam;x86_64;audit
    TIMEOUT 120
)

# scripts/check-embedded-artifacts.py --deckarium-image.
uml_add_tooling_test(
    NAME rootfs-steam-x86-64-embedded-image
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_steam_x86_64_embedded.py
    LABELS rootfs;steam;x86_64;audit
    TIMEOUT 240
)

# Test support only: a library the golden disk test inserts into sgdisk, whose
# sync() waits for every mounted filesystem of the host.
add_library(uml_rootfs_no_host_sync SHARED ${CMAKE_CURRENT_LIST_DIR}/no_host_sync.cpp)
set_target_properties(
    uml_rootfs_no_host_sync
    PROPERTIES PREFIX "" LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
)
target_compile_options(uml_rootfs_no_host_sync PRIVATE -Wall -Wextra -Werror)
target_compile_features(uml_rootfs_no_host_sync PRIVATE cxx_std_20)

# The golden data disks of the runtime's image data disk unit test, against
# boot.py's own writer (sgdisk, which the test skips without).
uml_add_tooling_test(
    NAME rootfs-steam-data-disk-golden
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_steam_data_disk_golden.py
        --sync-preload $<TARGET_FILE:uml_rootfs_no_host_sync>
    LABELS rootfs;steam;x86_64;block
    TIMEOUT 60
)
set_tests_properties(rootfs-steam-data-disk-golden PROPERTIES SKIP_RETURN_CODE 77)

uml_add_tooling_test(
    NAME rootfs-producer-helpers
    COMMAND ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_producer.sh
    LABELS rootfs;audit
    TIMEOUT 240
)

uml_add_tooling_test(
    NAME rootfs-starter-image-contract
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_starter_images.py
        --starter-root ${PROJECT_SOURCE_DIR}/tools/rootfs/starter
    LABELS rootfs;audit
    TIMEOUT 30
)

uml_add_tooling_test(
    NAME rootfs-starter-release-contract
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_starter_release.py
    LABELS rootfs;audit
    TIMEOUT 60
)

uml_add_tooling_test(
    NAME rootfs-video-driver-images
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_video_driver_images.py
    LABELS rootfs;audit
    TIMEOUT 30
)

uml_add_tooling_test(
    NAME rootfs-elf-audit
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_elf_audit.py
    LABELS rootfs;audit
    TIMEOUT 60
)

uml_add_tooling_test(
    NAME rootfs-boot-base-contract
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_boot_base.py
        --boot-ramdisk ${PROJECT_SOURCE_DIR}/tools/rootfs/boot-ramdisk
    LABELS rootfs;boot;audit
    TIMEOUT 60
)

if(TARGET uml-initramfs)
    uml_add_tooling_test(
        NAME rootfs-initramfs-host-tool
        COMMAND ${Python3_EXECUTABLE} -B
            ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_uml_initramfs.py
            --tool $<TARGET_FILE:uml-initramfs>
            --boot-ramdisk ${PROJECT_SOURCE_DIR}/tools/rootfs/boot-ramdisk
        LABELS rootfs;boot
        TIMEOUT 60
    )
endif()

uml_add_tooling_test(
    NAME rootfs-desktop-image-descriptor
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/rootfs/test_desktop_images.py
    LABELS rootfs;audit
    TIMEOUT 30
)
