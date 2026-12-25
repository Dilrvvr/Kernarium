# SPDX-License-Identifier: GPL-2.0-or-later

uml_add_tooling_test(
    NAME source-tree-cxx-only
    COMMAND ${CMAKE_COMMAND}
        -DAUDIT_SCRIPT=${PROJECT_SOURCE_DIR}/scripts/audit-source-tree.cmake
        -DSOURCE_ROOT=${PROJECT_SOURCE_DIR}
        -DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/source-tree-audit-fixture
        -P ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/test_source_tree_audit.cmake
    LABELS audit
    TIMEOUT 60
)

uml_add_tooling_test(
    NAME xcframework-output-safety
    COMMAND ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/test_xcframework_destination.sh
        ${PROJECT_SOURCE_DIR}/scripts/build-xcframework.sh
    LABELS audit;package
    TIMEOUT 60
)

uml_add_tooling_test(
    NAME git-identity-environment-contract
    COMMAND
        ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/test_git_identity_contract.sh
    LABELS audit;kernel;dependency;android
    TIMEOUT 120
)

uml_add_tooling_test(
    NAME patch-series-contract
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/test_patch_series.py
    LABELS audit;kernel;dependency;android
    TIMEOUT 450
)

uml_add_tooling_test(
    NAME apple-xcframework-staging
    COMMAND ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/test_create_apple_xcframework.sh
        ${PROJECT_SOURCE_DIR}/scripts/create-apple-xcframework.py
    LABELS audit;package
    TIMEOUT 60
)

# The XCFramework, Kernarium framework and Kernarium app packaging run this
# check on every iOS product; the fixtures show it finds FEXCore as a symbol,
# an archive member, a nested framework and a stripped allocation name, that
# --allow-numerics accepts FEX's numeric library and nothing else of FEXCore,
# that --present requires the x86-64 JIT's context factory in every binary, and
# that --x86-64-runtime, which the x86_64 runtime's packaging alone gets,
# accepts the JIT in its device slice and the numeric library in its Simulator
# slice and refuses any other slice. Guard rows keep every other call of the
# check, in the packager and in the other two scripts, at the default absence.
uml_add_tooling_test(
    NAME ios-products-carry-no-fexcore
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/test_check_no_fexcore.py
        --checker ${PROJECT_SOURCE_DIR}/scripts/check-no-fexcore.py
    LABELS audit;package
    TIMEOUT 120
)

# Only the iOS x86_64 runtime carries the x86-64 gadget engine. The packaging
# scripts run this check on every other framework and, with --present, on the
# x86_64 runtime; the fixtures show it finds the engine as a C++ namespace, a
# gadget routine, SoftFloat or FEX's numeric library, in an object, an archive
# member and a nested framework, and that the runtime's own x86 JIT tier
# accessors and a source path are not the engine.
uml_add_tooling_test(
    NAME ios-products-carry-no-x86-engine
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/test_check_no_x86_engine.py
        --checker ${PROJECT_SOURCE_DIR}/scripts/check-no-x86-engine.py
        --fexcore-checker ${PROJECT_SOURCE_DIR}/scripts/check-no-fexcore.py
    LABELS audit;package
    TIMEOUT 120
)

# The dependency verifiers and the File API audit run as cmake -P, which sets no
# policy version; none may use IN_LIST, which CMake before 3.27 rejects there.
uml_add_tooling_test(
    NAME cmake-script-mode-policy
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/test_script_mode_policy.py
        --source-root ${PROJECT_SOURCE_DIR}
    LABELS audit
    TIMEOUT 60
)

# The packagers refuse a runtime compiled for another runtime API version than
# the header's, which the application's loader refuses at launch.
uml_add_tooling_test(
    NAME runtime-api-version-check
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/test_check_runtime_api_version.py
        --checker ${PROJECT_SOURCE_DIR}/scripts/check-runtime-api-version.py
    LABELS audit;package
    TIMEOUT 120
)

# The AOT runtime's diagnostics build (counters, a report writer, test
# switches) is never packaged. The packaging scripts run this check; the
# fixtures show it finds the diagnostics namespace and the report name in an
# object, an archive member, a stripped binary and a nested framework.
uml_add_tooling_test(
    NAME packaged-products-carry-no-aot-diagnostics
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/test_check_no_aot_diagnostics.py
        --checker ${PROJECT_SOURCE_DIR}/scripts/check-no-aot-diagnostics.py
    LABELS audit;package
    TIMEOUT 60
)

# The archive switch of the AOT component (cmake/UmlAotArchives.cmake): an iOS
# device runtime takes the accepted artifact only when the accepted descriptor
# says yes, macOS and the Simulator take it under either value, and a module
# whose predicate is turned round fails the rows; darwin/cpu/CMakeLists.txt
# selects the artifact through that module.
uml_add_tooling_test(
    NAME aot-archive-switch
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/test_aot_archive_switch.py
        --cmake ${CMAKE_COMMAND}
        --module ${PROJECT_SOURCE_DIR}/cmake/UmlAotArchives.cmake
        --cpu-lists ${PROJECT_SOURCE_DIR}/darwin/cpu/CMakeLists.txt
    LABELS audit;package
    TIMEOUT 120
)

# The memory layer's executable-mapping count audit (darwin/memory/
# count_audit.hpp) belongs to the diagnostics compilation of the AOT runtime.
# The production compilation of the static MMU holds none of it in any
# configuration, and the packaging check refuses the compilation that does.
if(TARGET uml_static_mmu)
    uml_add_tooling_test(
        NAME memory-product-carries-no-count-audit
        COMMAND ${Python3_EXECUTABLE} -B
            ${PROJECT_SOURCE_DIR}/scripts/check-no-aot-diagnostics.py
            $<TARGET_PROPERTY:uml_static_mmu,BINARY_DIR>/CMakeFiles/uml_static_mmu.dir
        LABELS audit;package
        TIMEOUT 60
    )
endif()
# The audited compilation is built as a probe wherever the unit tests are
# (darwin/memory/CMakeLists.txt), so these rows run in the check-unit gate,
# and a diagnostics composition adds the row for the compilation it links. A
# row that expects the checker to refuse an input asks for its exit status and
# its own message: an absent or empty directory also makes it exit nonzero,
# and must not pass for the audit having been found.
if(TARGET uml_static_mmu_audit_probe)
    uml_add_tooling_test(
        NAME memory-audit-compilation-fails-packaging
        COMMAND ${Python3_EXECUTABLE} -B
            ${PROJECT_SOURCE_DIR}/tests/tooling/support/expect_refusal.py
            --status 1 --diagnostic "the memory layer's count audit"
            -- ${Python3_EXECUTABLE} -B
            ${PROJECT_SOURCE_DIR}/scripts/check-no-aot-diagnostics.py
            $<TARGET_PROPERTY:uml_static_mmu_audit_probe,BINARY_DIR>/CMakeFiles/uml_static_mmu_audit_probe.dir
        LABELS audit;package
        TIMEOUT 60
    )
    uml_add_tooling_test(
        NAME memory-audit-symbols-are-refused
        COMMAND ${Python3_EXECUTABLE} -B
            ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/test_audit_symbols_refused.py
            --checker ${PROJECT_SOURCE_DIR}/scripts/check-no-aot-diagnostics.py
            --audited $<TARGET_PROPERTY:uml_static_mmu_audit_probe,BINARY_DIR>/CMakeFiles/uml_static_mmu_audit_probe.dir
            --production $<TARGET_PROPERTY:uml_static_mmu,BINARY_DIR>/CMakeFiles/uml_static_mmu.dir
        LABELS audit;package
        TIMEOUT 60
    )
endif()
if(TARGET uml_static_mmu_audited)
    uml_add_tooling_test(
        NAME memory-audited-target-fails-packaging
        COMMAND ${Python3_EXECUTABLE} -B
            ${PROJECT_SOURCE_DIR}/tests/tooling/support/expect_refusal.py
            --status 1 --diagnostic "the memory layer's count audit"
            -- ${Python3_EXECUTABLE} -B
            ${PROJECT_SOURCE_DIR}/scripts/check-no-aot-diagnostics.py
            $<TARGET_PROPERTY:uml_static_mmu_audited,BINARY_DIR>/CMakeFiles/uml_static_mmu_audited.dir
        LABELS audit;package
        TIMEOUT 60
    )
endif()

# The software renderer is the Simulator's alone. The Kernarium framework
# packaging runs this check on every device slice, and requires it in the
# Simulator's GL provider; the fixtures show it finds either Gallium screen as a
# symbol, an archive member or a nested slice, the provider's marker once the
# symbols are gone, and that a reference alone proves nothing.
uml_add_tooling_test(
    NAME software-renderer-is-simulator-only
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/test_check_software_renderer.py
        --checker ${PROJECT_SOURCE_DIR}/scripts/check-software-renderer.py
    LABELS audit;package
    TIMEOUT 120
)

# The null audio output is the Simulator's runtimes' alone. The framework
# packaging asks this check for its setting's name in the host code of every
# packaged runtime; the fixtures show the guest's own section is no host code,
# in either layout of a universal file, and that a file it cannot read, or that
# is no Mach-O, fails whatever it holds.
uml_add_tooling_test(
    NAME host-name-is-simulator-only
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/test_check_host_name.py
        --checker ${PROJECT_SOURCE_DIR}/scripts/check-host-name.py
    LABELS audit;package
    TIMEOUT 120
)

# A bundle's privacy manifest declares every required-reason API the bundle
# uses. The framework packaging runs this check; the fixtures show it finds a C symbol, an Objective-C class, a
# selector with no symbol, a missing or malformed manifest and an
# Info.plist with an empty version or no MinimumOSVersion. It also reads the
# applications' own sources for the boot-time APIs no manifest of theirs
# declares.
uml_add_tooling_test(
    NAME ios-privacy-manifests
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/test_check_privacy_manifests.py
        --checker ${PROJECT_SOURCE_DIR}/scripts/check-privacy-manifests.py
    LABELS audit;package
    TIMEOUT 180
)

# A Mac run of an iPad application is refused by Gatekeeper when the build's
# products are in a system temporary directory, so the first build phase of each
# application's target refuses that directory for a Mac destination and no other.
uml_add_tooling_test(
    NAME apple-run-location
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/test_check_run_location.py
        --checker ${PROJECT_SOURCE_DIR}/scripts/check-run-location.py
    LABELS audit;package
    TIMEOUT 60
)

# The iPad applications offered on a Mac take the Mac's minimum from the
# processed Info.plist's LSMinimumSystemVersion, and from the iOS minimum
# otherwise, which is now below the macOS floor. Each plist, processed as the
# build does, names the macOS floor of the toolchain.
uml_add_tooling_test(
    NAME ipad-apps-mac-minimum
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/test_ipad_apps_mac_minimum.py
        --repository ${PROJECT_SOURCE_DIR}
    LABELS audit;package
    TIMEOUT 60
)

# scripts/build-xcframework.sh takes its exact public API from the headers
# through this check, so a public change needs no second list.
uml_add_tooling_test(
    NAME xcframework-public-api-check
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/test_check_public_api.py
        --checker ${PROJECT_SOURCE_DIR}/scripts/check-public-api.py
        --headers ${PROJECT_SOURCE_DIR}/darwin/api/include/uml
    LABELS audit;package
    TIMEOUT 60
)

uml_add_tooling_test(
    NAME json-input-duplicate-key-policy
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/test_json_input_policy.py
        --validator
            ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/validate_json_inputs.py
        --source-root ${PROJECT_SOURCE_DIR}
    LABELS audit
    TIMEOUT 30
)

uml_add_tooling_test(
    NAME repository-environment-portability
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/test_environment_portability.py
        --checker
            ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/check_environment_portability.py
        --source-root ${PROJECT_SOURCE_DIR}
    LABELS audit
    TIMEOUT 180
)

uml_add_tooling_shards(
    NAME repository-style-excludes-sync
    SCRIPT ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/test_style_excludes_sync.py
    ARGS --sync ${PROJECT_SOURCE_DIR}/tools/style/sync-excludes.py
        --source-root ${PROJECT_SOURCE_DIR}
        --scratch ${CMAKE_CURRENT_BINARY_DIR}/style-excludes-fixtures
    COUNT 2
    LABELS audit
    TIMEOUT 90
)

# Every registered sharded test covers its discovered tests exactly once, with
# consistent counts and consecutive indices.
uml_add_tooling_test(
    NAME tooling-shard-coverage
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/test_tooling_shard_coverage.py
        --ctest ${CMAKE_CTEST_COMMAND}
        --build-dir ${CMAKE_BINARY_DIR}
    LABELS audit
    TIMEOUT 120
)

# The licensing rule is by location (LICENSES/README.md): every source file
# carries an SPDX header with an identifier allowed where it lives, none uses a
# deprecated identifier, and LICENSE and LICENSES/ hold the text of every
# identifier in use. The fixtures mutate a header, a text and an exception.
uml_add_tooling_test(
    NAME repository-license-headers
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/test_license_headers.py
        --checker
            ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/check_license_headers.py
        --source-root ${PROJECT_SOURCE_DIR}
    LABELS audit
    TIMEOUT 90
)

# One shared adb server serves every first-party script, which names its guest
# with -s: a private server outlives a killed script and keeps retrying the
# host's USB devices. The fixtures show the checker finds each of the three
# ways to pick or stop a server, honours the allowlist rule by rule, and
# rejects an entry that matches nothing; the tree must then be clean.
uml_add_tooling_test(
    NAME repository-adb-shared-server
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/test_adb_server_policy.py
        --checker
            ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/check_adb_server_policy.py
        --source-root ${PROJECT_SOURCE_DIR}
    LABELS audit
    TIMEOUT 120
)

uml_add_tooling_shards(
    NAME engine-kind-link-audit
    SCRIPT ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/test_engine_kind_link_audit.py
    ARGS --cmake ${CMAKE_COMMAND}
        --audit ${PROJECT_SOURCE_DIR}/scripts/audit-cmake-file-api.cmake
    COUNT 3
    LABELS audit;cpu
    TIMEOUT 240
)

# The x86-64 JIT is built for a macOS tree and for the iOS device runtime of the
# x86_64 slice. The real iOS runtime presets refuse it everywhere else (the
# Simulator, and the arm64 Linux and Android runtimes), build it for the device
# runtime of the slice unasked, and leave it off for the Simulator's.
uml_add_tooling_test(
    NAME x86-64-jit-configure-scope
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/test_x86_jit_configure_scope.py
        --cmake ${CMAKE_COMMAND}
        --source ${PROJECT_SOURCE_DIR}
    LABELS audit;cpu
    TIMEOUT 240
)

# Every Apple product builds at the toolchain's one deployment target, so a
# tree that caches another target, or is handed one, must fail to configure.
uml_add_tooling_test(
    NAME apple-deployment-floor
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/test_apple_deployment_floor.py
        --cmake ${CMAKE_COMMAND}
        --toolchain ${PROJECT_SOURCE_DIR}/cmake/toolchains/Apple.cmake
    LABELS audit
    TIMEOUT 120
)

# An Xcode update installs another SDK or rewrites the selected one. A tree
# configured before it must reconfigure at its next build and take its SDK
# libraries and frameworks from the SDK installed now.
uml_add_tooling_test(
    NAME apple-sdk-update
    COMMAND ${Python3_EXECUTABLE} -B
        ${PROJECT_SOURCE_DIR}/tests/tooling/cmake/test_apple_sdk_update.py
        --cmake ${CMAKE_COMMAND}
        --make-program ${CMAKE_MAKE_PROGRAM}
        --toolchain ${PROJECT_SOURCE_DIR}/cmake/toolchains/Apple.cmake
        --repository ${PROJECT_SOURCE_DIR}
    LABELS audit
    TIMEOUT 120
)
