# SPDX-License-Identifier: GPL-2.0-or-later

# Ahead-of-time native code for the Android image's own arm64 libraries
# (docs/architecture.md, "Ahead-of-time code"). The product wraps the blob of
# a release artifact (tools/aot/release_artifact.py), which names the release
# it was built from and the tools that built it, and generates nothing
# (UML_AOT_SOURCE is "artifact"). A build that qualifies a release, or
# measures a variant, generates the blob from the release named by
# UML_AOT_IMAGE instead (UML_AOT_SOURCE is "image"). Neither is committed.

# The size of a Linux task stack, from the kernel configuration the guests
# are built with: the diagnostics sampler and the stack-budget test measure
# against it.
set(_uml_aot_kernel_fragment ${PROJECT_SOURCE_DIR}/kernel/common/config/darwin-uml.fragment)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_uml_aot_kernel_fragment})
file(
    STRINGS ${_uml_aot_kernel_fragment}
    _uml_aot_stack_order
    REGEX "^CONFIG_KERNEL_STACK_ORDER=[0-9]+$"
)
if(NOT _uml_aot_stack_order MATCHES "^CONFIG_KERNEL_STACK_ORDER=([0-9]+)$")
    message(FATAL_ERROR "${_uml_aot_kernel_fragment} sets no CONFIG_KERNEL_STACK_ORDER")
endif()
math(EXPR _uml_aot_kernel_stack_bytes "4096 << ${CMAKE_MATCH_1}")
set_property(GLOBAL PROPERTY UML_AOT_KERNEL_STACK_BYTES ${_uml_aot_kernel_stack_bytes})

# How many units the diagnostics report keeps counters for: the number in the
# header that sizes the tables, so that the check below cannot differ from them.
set(_uml_aot_diagnostics_header ${CMAKE_CURRENT_SOURCE_DIR}/aot_diagnostics.hpp)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_uml_aot_diagnostics_header})
file(
    STRINGS ${_uml_aot_diagnostics_header}
    _uml_aot_library_slots_line
    REGEX "^inline constexpr std::size_t library_slots = [0-9]+"
)
if(NOT _uml_aot_library_slots_line MATCHES "= ([0-9]+)")
    message(FATAL_ERROR "${_uml_aot_diagnostics_header} sets no library_slots")
endif()
set(_uml_aot_library_slots ${CMAKE_MATCH_1})

set(_uml_aot_dir ${CMAKE_CURRENT_BINARY_DIR})
set(_uml_aot_tools ${PROJECT_SOURCE_DIR}/tools/aot)
set(_uml_aot_image_dir ${_uml_aot_dir}/image)
set(_uml_aot_blob ${_uml_aot_dir}/blob.bin)
set(_uml_aot_manifest ${_uml_aot_dir}/manifest.json)
set(_uml_aot_fw_parent "${PROJECT_BINARY_DIR}/lib")
set(_uml_aot_fw_dir "${_uml_aot_fw_parent}/UmlArm64Aot.framework")

# An iOS framework states the lowest system that loads it, as the platform's
# validation requires of every embedded framework.
set(_uml_aot_plist_minimum)
if(NOT UML_TARGET_MACOS)
    if(NOT CMAKE_OSX_DEPLOYMENT_TARGET)
        message(FATAL_ERROR "UmlArm64Aot needs the Apple deployment target for its Info.plist")
    endif()
    set(_uml_aot_plist_minimum
        "	<key>MinimumOSVersion</key>
	<string>${CMAKE_OSX_DEPLOYMENT_TARGET}</string>
"
    )
endif()
file(MAKE_DIRECTORY "${_uml_aot_fw_dir}")
file(
    WRITE "${_uml_aot_fw_dir}/Info.plist"
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>
<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">
<plist version=\"1.0\">
<dict>
	<key>CFBundleExecutable</key>
	<string>UmlArm64Aot</string>
	<key>CFBundleIdentifier</key>
	<string>org.uml-darwin.arm64-aot</string>
	<key>CFBundleInfoDictionaryVersion</key>
	<string>6.0</string>
	<key>CFBundleName</key>
	<string>UmlArm64Aot</string>
	<key>CFBundlePackageType</key>
	<string>FMWK</string>
	<key>CFBundleShortVersionString</key>
	<string>1.0</string>
	<key>CFBundleVersion</key>
	<string>1</string>
${_uml_aot_plist_minimum}</dict>
</plist>
"
)

set(_uml_aot_tool_sources
    ${_uml_aot_tools}/a64decode.py
    ${_uml_aot_tools}/asm.py
    ${_uml_aot_tools}/elf64.py
    ${_uml_aot_tools}/rewrite.py
)

set(_uml_aot_guest_release "${UML_AOT_GUEST_RELEASE}")
set(_uml_aot_guest_image_dir "${_uml_aot_dir}/guest-image")
if(UML_AOT_SOURCE STREQUAL "image")
    set(_uml_aot_guest_release "${UML_AOT_IMAGE}")
    set(_uml_aot_guest_image_dir "${_uml_aot_image_dir}")
endif()
if(_uml_aot_guest_release)
    if(
        NOT IS_DIRECTORY "${_uml_aot_guest_release}"
        OR NOT EXISTS "${_uml_aot_guest_release}/release-manifest.json"
    )
        message(FATAL_ERROR "The AOT guest release must name an accepted Android release directory")
    endif()
    if(NOT UML_AOT_FSCK_EROFS OR NOT EXISTS "${UML_AOT_FSCK_EROFS}")
        message(FATAL_ERROR "UML_AOT_FSCK_EROFS must name an fsck.erofs that decodes Zstandard")
    endif()
    execute_process(
        COMMAND "${UML_AOT_FSCK_EROFS}" --help
        OUTPUT_VARIABLE _uml_aot_fsck_help
        ERROR_VARIABLE _uml_aot_fsck_help_err
        RESULT_VARIABLE _uml_aot_fsck_status
    )
    if(NOT _uml_aot_fsck_help MATCHES "zstd" AND NOT _uml_aot_fsck_help_err MATCHES "zstd")
        message(
            FATAL_ERROR
            "UML_AOT_FSCK_EROFS (${UML_AOT_FSCK_EROFS}) cannot read the "
            "release's Zstandard-compressed EROFS images: its --help does not "
            "list zstd among the algorithms it checks. Use an fsck.erofs built "
            "with libzstd, such as the one the Android build produces "
            "(tools/aot/README.md, \"Tools\")."
        )
    endif()
    set(_uml_aot_extract
        ${Python3_EXECUTABLE}
        -B
        ${_uml_aot_tools}/extract_image.py
        --release
        "${_uml_aot_guest_release}"
        --fsck-erofs
        "${UML_AOT_FSCK_EROFS}"
    )
    set(_uml_aot_extract_inputs
        ${_uml_aot_tools}/extract_image.py
        "${_uml_aot_guest_release}/release-manifest.json"
        "${_uml_aot_guest_release}/guest/partition-layout.json"
    )
    set(_uml_aot_guest_stamp "${_uml_aot_guest_image_dir}/identity.json")
    add_custom_command(
        OUTPUT "${_uml_aot_guest_stamp}"
        COMMAND ${_uml_aot_extract} --out "${_uml_aot_guest_image_dir}"
        DEPENDS ${_uml_aot_extract_inputs} "${UML_AOT_FSCK_EROFS}"
        COMMENT "Unpacking the Android system partition for AOT"
        VERBATIM
    )
    add_custom_target(uml_aot_guest_image DEPENDS "${_uml_aot_guest_stamp}")
    uml_declare_architecture_target(uml_aot_guest_image cpu shared)
    set_property(GLOBAL PROPERTY UML_AOT_GUEST_ROOT "${_uml_aot_guest_image_dir}/root")
    set_property(GLOBAL PROPERTY UML_AOT_GUEST_RELEASE_DIR "${_uml_aot_guest_release}")
endif()

if(UML_AOT_SOURCE STREQUAL "image")
    if(NOT UML_AOT_LIBRARIES)
        message(FATAL_ERROR "UML_AOT_LIBRARIES is empty")
    endif()
    file(READ "${UML_AOT_IMAGE}/release-manifest.json" _uml_aot_release_json)
    string(JSON _uml_aot_release_id GET "${_uml_aot_release_json}" release_id)
    # The blob names the release it is made from, by its ID and the digests of
    # its manifest and of its system partition, and runs only with it.
    file(SHA256 "${UML_AOT_IMAGE}/release-manifest.json" _uml_aot_release_manifest_sha256)
    file(READ "${UML_AOT_IMAGE}/guest/partition-layout.json" _uml_aot_layout_json)
    string(JSON _uml_aot_partitions GET "${_uml_aot_layout_json}" system_disk partitions)
    string(JSON _uml_aot_partition_count LENGTH "${_uml_aot_partitions}")
    set(_uml_aot_system_sha256)
    math(EXPR _uml_aot_partition_last "${_uml_aot_partition_count} - 1")
    foreach(_index RANGE ${_uml_aot_partition_last})
        string(JSON _name GET "${_uml_aot_partitions}" ${_index} name)
        if(_name STREQUAL "system")
            string(JSON _uml_aot_system_sha256 GET "${_uml_aot_partitions}" ${_index} sha256)
        endif()
    endforeach()
    if(NOT _uml_aot_system_sha256)
        message(
            FATAL_ERROR
            "${UML_AOT_IMAGE}/guest/partition-layout.json has no system "
            "partition digest"
        )
    endif()
    set_property(
        DIRECTORY
        APPEND
        PROPERTY
            CMAKE_CONFIGURE_DEPENDS
                "${UML_AOT_IMAGE}/release-manifest.json"
                "${UML_AOT_IMAGE}/guest/partition-layout.json"
    )

    set(_uml_aot_library_args)
    foreach(_library IN LISTS UML_AOT_LIBRARIES UML_AOT_BOOT_CODE)
        list(APPEND _uml_aot_library_args --library "${_library}")
    endforeach()

    set(_uml_aot_trees "${_uml_aot_guest_stamp}")
    set(_uml_aot_mount_args)

    # A library outside the system partition comes from its own partition (a
    # path under /vendor, /product, /system_ext or /odm) or from an APEX (a path
    # under /apex/<name>); each is unpacked once.
    set(_uml_aot_seen)
    foreach(_library IN LISTS UML_AOT_LIBRARIES)
        if(_library MATCHES "^/apex/([^/]+)/")
            set(_name "${CMAKE_MATCH_1}")
            set(_key "apex-${_name}")
            if(NOT _key IN_LIST _uml_aot_seen)
                list(APPEND _uml_aot_seen "${_key}")
                set(_dir ${_uml_aot_image_dir}/${_key})
                add_custom_command(
                    OUTPUT ${_dir}/identity.json
                    COMMAND
                        ${_uml_aot_extract} --apex ${_name} --system-root ${_uml_aot_image_dir}/root
                        --out ${_dir}
                    DEPENDS ${_uml_aot_extract_inputs} ${_uml_aot_image_dir}/identity.json
                    COMMENT "Unpacking the ${_name} APEX for AOT"
                    VERBATIM
                )
                list(APPEND _uml_aot_trees ${_dir}/identity.json)
                list(APPEND _uml_aot_mount_args --mount "/apex/${_name}=${_dir}/root")
            endif()
        elseif(_library MATCHES "^/(vendor|product|system_ext|odm)/")
            set(_name "${CMAKE_MATCH_1}")
            set(_key "partition-${_name}")
            if(NOT _key IN_LIST _uml_aot_seen)
                list(APPEND _uml_aot_seen "${_key}")
                set(_dir ${_uml_aot_image_dir}/${_key})
                add_custom_command(
                    OUTPUT ${_dir}/identity.json
                    COMMAND ${_uml_aot_extract} --partition ${_name} --out ${_dir}
                    DEPENDS ${_uml_aot_extract_inputs} ${_uml_aot_image_dir}/identity.json
                    COMMENT "Unpacking the ${_name} partition for AOT"
                    VERBATIM
                )
                list(APPEND _uml_aot_trees ${_dir}/identity.json)
                list(APPEND _uml_aot_mount_args "--mount" "/${_name}=${_dir}/root")
            endif()
        endif()
    endforeach()

elseif(UML_AOT_SOURCE STREQUAL "fixture")
    file(MAKE_DIRECTORY "${_uml_aot_image_dir}/root")
    set(_uml_aot_release_id "test-fixtures")
    string(REPEAT "0" 64 _uml_aot_release_manifest_sha256)
    set(_uml_aot_system_sha256 "${_uml_aot_release_manifest_sha256}")
    set(UML_AOT_LIBRARIES "")
    set(UML_AOT_BOOT_CODE "")
endif()

if(NOT UML_AOT_SOURCE STREQUAL "artifact")
    # A diagnostics build also rewrites a small library of its own, whose control
    # flow the differential test needs and no release library is certain to have.
    set(_uml_aot_generated_args)
    set(_uml_aot_generated_files)
    if(UML_AOT_DIAGNOSTICS)
        # Count the instructions each entry starts, to measure the budget's bound.
        # The default layout is the product's.
        if(UML_AOT_COUNT_RETIRED)
            list(APPEND _uml_aot_generated_args --count-retired)
        endif()
        set(_uml_aot_fixture ${_uml_aot_dir}/fixture/libaotfixture.so)
        set(_uml_aot_oat_fixture ${_uml_aot_dir}/fixture/boot-fixture.oat)
        add_custom_command(
            OUTPUT ${_uml_aot_fixture} ${_uml_aot_oat_fixture}
            COMMAND
                ${Python3_EXECUTABLE} -B ${_uml_aot_tools}/fixture.py --out ${_uml_aot_fixture}
                --oat-out ${_uml_aot_oat_fixture}
            DEPENDS ${_uml_aot_tools}/fixture.py
            COMMENT "Generating the AOT test libraries"
            VERBATIM
        )
        list(
            APPEND _uml_aot_generated_args
            --generated
            "/aot-test/libaotfixture.so=${_uml_aot_fixture}"
            --i8mm-dispatched
            "/aot-test/libaotfixture.so"
            --generated
            "/aot-test/boot-fixture.oat=${_uml_aot_oat_fixture}"
        )
        list(APPEND _uml_aot_generated_files ${_uml_aot_fixture} ${_uml_aot_oat_fixture})
        # The report's per-library tables hold library_slots units: the
        # libraries named and the two fixtures are known now (the boot images
        # a pattern matches only once the rewriter has run), and the units
        # written are counted after it.
        list(LENGTH UML_AOT_LIBRARIES _uml_aot_named_libraries)
        math(EXPR _uml_aot_named_units "${_uml_aot_named_libraries} + 2")
        if(_uml_aot_named_units GREATER _uml_aot_library_slots)
            message(
                FATAL_ERROR
                "UML_AOT_LIBRARIES names ${_uml_aot_named_libraries} "
                "libraries and the build adds two fixtures, more than the "
                "${_uml_aot_library_slots} units the diagnostics report keeps "
                "counters for: raise library_slots in "
                "${_uml_aot_diagnostics_header}"
            )
        endif()
    endif()

    # Rewrite the libraries into one position-independent blob.
    add_custom_command(
        OUTPUT
            ${_uml_aot_blob}
            ${_uml_aot_manifest}
            ${_uml_aot_dir}/functions.txt
            ${_uml_aot_dir}/libraries.txt
            ${_uml_aot_dir}/steps.txt
            ${_uml_aot_dir}/sites.txt
            ${_uml_aot_dir}/i8mm_sites.txt
            ${_uml_aot_dir}/i8mm_excluded.txt
            ${_uml_aot_dir}/licences.json
        COMMAND
            ${Python3_EXECUTABLE} -B ${_uml_aot_tools}/rewrite.py --root ${_uml_aot_image_dir}/root
            ${_uml_aot_mount_args} ${_uml_aot_library_args} ${_uml_aot_generated_args} --release-id
            "${_uml_aot_release_id}" --release-manifest-sha256 "${_uml_aot_release_manifest_sha256}"
            --system-partition-sha256 "${_uml_aot_system_sha256}" --out ${_uml_aot_dir}
        DEPENDS
            ${_uml_aot_trees}
            ${_uml_aot_tool_sources}
            ${_uml_aot_generated_files}
            ${PROJECT_SOURCE_DIR}/tests/unit/arm64/a64_instruction_decode_partitions.tsv
            ${PROJECT_SOURCE_DIR}/darwin/cpu/arm64/layout/assembly_offsets.h
        COMMENT "Rewriting the AOT libraries"
        VERBATIM
    )
else()
    # The product: the blob an artifact carries, checked here and again
    # whenever it or the tools it names change.
    set(_uml_aot_artifact_json "${UML_AOT_ARTIFACT_DIR}/artifact.json")
    set(_uml_aot_blob "${UML_AOT_ARTIFACT_DIR}/blob.bin")
    set(_uml_aot_manifest "${UML_AOT_ARTIFACT_DIR}/manifest.json")
    file(READ "${_uml_aot_artifact_json}" _uml_aot_artifact_text)
    string(JSON _uml_aot_release_id GET "${_uml_aot_artifact_text}" release release_id)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_uml_aot_artifact_json}")
    set(_uml_aot_verify_args --artifact "${UML_AOT_ARTIFACT_DIR}")
    if(UML_AOT_ARTIFACT_ACCEPTED)
        list(APPEND _uml_aot_verify_args --accepted "${UML_AOT_ARTIFACT_ACCEPTED}")
    endif()
    if(UML_AOT_GUEST_RELEASE)
        list(APPEND _uml_aot_verify_args --release "${UML_AOT_GUEST_RELEASE}")
    endif()
    set(_uml_aot_verify
        ${Python3_EXECUTABLE}
        -B
        ${_uml_aot_tools}/release_artifact.py
        verify
        ${_uml_aot_verify_args}
    )
    set(_uml_aot_artifact_stamp ${_uml_aot_dir}/artifact-verified.stamp)
    add_custom_command(
        OUTPUT ${_uml_aot_artifact_stamp}
        COMMAND ${_uml_aot_verify}
        COMMAND ${CMAKE_COMMAND} -E touch ${_uml_aot_artifact_stamp}
        DEPENDS
            ${_uml_aot_extract_inputs}
            "${_uml_aot_blob}"
            "${_uml_aot_artifact_json}"
            "${_uml_aot_manifest}"
            "${UML_AOT_ARTIFACT_DIR}/licences.json"
            ${_uml_aot_tool_sources}
            ${_uml_aot_tools}/release_artifact.py
            ${_uml_aot_tools}/libraries.txt
            ${_uml_aot_tools}/extract_image.py
            ${_uml_aot_tools}/licences.py
            ${PROJECT_SOURCE_DIR}/tests/unit/arm64/a64_instruction_decode_partitions.tsv
            ${PROJECT_SOURCE_DIR}/darwin/cpu/arm64/layout/assembly_offsets.h
        COMMENT "Checking the AOT artifact"
        VERBATIM
    )
    add_custom_target(uml_aot_artifact_verified DEPENDS ${_uml_aot_artifact_stamp})
    uml_declare_architecture_target(uml_aot_artifact_verified cpu shared)
endif()

add_library(uml_arm64_aot_framework SHARED aot_blob.S)
uml_declare_architecture_target(uml_arm64_aot_framework cpu shared)
set_source_files_properties(
    aot_blob.S
    PROPERTIES COMPILE_DEFINITIONS "AOT_BLOB=\"${_uml_aot_blob}\"" OBJECT_DEPENDS ${_uml_aot_blob}
)
if(NOT UML_AOT_SOURCE STREQUAL "artifact")
    target_sources(
        uml_arm64_aot_framework
        PRIVATE
            ${_uml_aot_blob}
            ${_uml_aot_dir}/functions.txt
            ${_uml_aot_dir}/libraries.txt
            ${_uml_aot_dir}/steps.txt
            ${_uml_aot_dir}/sites.txt
    )
    set_source_files_properties(
        ${_uml_aot_blob}
        ${_uml_aot_dir}/functions.txt
        ${_uml_aot_dir}/libraries.txt
        ${_uml_aot_dir}/steps.txt
        ${_uml_aot_dir}/sites.txt
        PROPERTIES GENERATED TRUE HEADER_FILE_ONLY TRUE
    )
    if(UML_AOT_DIAGNOSTICS)
        # Nothing links the framework of a diagnostics build before the units
        # the rewriter wrote are known to fit the report's tables.
        set(_uml_aot_slots_stamp ${_uml_aot_dir}/library-slots-checked.stamp)
        add_custom_command(
            OUTPUT ${_uml_aot_slots_stamp}
            COMMAND
                ${CMAKE_COMMAND} -DLIBRARIES=${_uml_aot_dir}/libraries.txt
                -DSLOTS=${_uml_aot_library_slots} -P
                ${CMAKE_CURRENT_SOURCE_DIR}/check_library_slots.cmake
            COMMAND ${CMAKE_COMMAND} -E touch ${_uml_aot_slots_stamp}
            DEPENDS
                ${_uml_aot_dir}/libraries.txt
                ${CMAKE_CURRENT_SOURCE_DIR}/check_library_slots.cmake
                ${_uml_aot_diagnostics_header}
            COMMENT "Checking the AOT units against the diagnostics tables"
            VERBATIM
        )
        add_custom_target(uml_aot_library_slots_checked DEPENDS ${_uml_aot_slots_stamp})
        uml_declare_architecture_target(uml_aot_library_slots_checked cpu
            shared
        )
        add_dependencies(uml_arm64_aot_framework uml_aot_library_slots_checked)
    endif()
else()
    add_dependencies(uml_arm64_aot_framework uml_aot_artifact_verified)
endif()
set_target_properties(
    uml_arm64_aot_framework
    PROPERTIES
        LINKER_LANGUAGE C
        PREFIX ""
        SUFFIX ""
        OUTPUT_NAME "UmlArm64Aot"
        LIBRARY_OUTPUT_DIRECTORY "${_uml_aot_fw_dir}"
        BUILD_WITH_INSTALL_NAME_DIR TRUE
        INSTALL_NAME_DIR "@rpath/UmlArm64Aot.framework"
)
add_custom_command(
    TARGET uml_arm64_aot_framework
    POST_BUILD
    COMMAND /usr/bin/codesign --force --sign - "${_uml_aot_fw_dir}"
    COMMENT "Code-signing UmlArm64Aot.framework"
    VERBATIM
)

set_property(GLOBAL PROPERTY UML_AOT_FRAMEWORK_DIR "${_uml_aot_fw_dir}")
set_property(GLOBAL PROPERTY UML_AOT_FRAMEWORK_TARGET "uml_arm64_aot_framework")
set_property(GLOBAL PROPERTY UML_AOT_MANIFEST "${_uml_aot_manifest}")
set_property(GLOBAL PROPERTY UML_AOT_SOURCE "${UML_AOT_SOURCE}")
set_property(GLOBAL PROPERTY UML_AOT_RELEASE_ID "${_uml_aot_release_id}")
set_property(GLOBAL PROPERTY UML_AOT_ARTIFACT_DIR "${UML_AOT_ARTIFACT_DIR}")
if(NOT UML_AOT_SOURCE STREQUAL "artifact")
    # What the tests that read the generated tables and the unpacked image
    # need; an artifact carries none of it.
    set_property(GLOBAL PROPERTY UML_AOT_IMAGE_ROOT "${_uml_aot_image_dir}/root")
    set_property(GLOBAL PROPERTY UML_AOT_FUNCTIONS "${_uml_aot_dir}/functions.txt")
    set_property(GLOBAL PROPERTY UML_AOT_LIBRARY_FILES "${_uml_aot_dir}/libraries.txt")
    set_property(GLOBAL PROPERTY UML_AOT_SITES "${_uml_aot_dir}/sites.txt")
    set_property(GLOBAL PROPERTY UML_AOT_STEPS "${_uml_aot_dir}/steps.txt")
    set_property(GLOBAL PROPERTY UML_AOT_I8MM_SITES "${_uml_aot_dir}/i8mm_sites.txt")
    set_property(GLOBAL PROPERTY UML_AOT_I8MM_EXCLUDED "${_uml_aot_dir}/i8mm_excluded.txt")
    set_property(GLOBAL PROPERTY UML_AOT_BOOT_CODE "${UML_AOT_BOOT_CODE}")
endif()

# The part an arm64 executor links: the binder and the entry call. Every AOT
# target is shared CPU code, which either engine kind may link and which links
# no engine. The product target is compiled with no counter, report or test
# switch in any configuration. A diagnostics build links a second compilation
# of the same source with them instead (UML_AOT_RUNTIME_TARGET names the one a
# composition links); tests that exercise the switches use only that one.
function(_uml_aot_add_runtime TARGET DIAGNOSTICS)
    add_library(${TARGET} OBJECT aot_runtime.cpp aot_cross_access.cpp)
    uml_declare_architecture_target(${TARGET} cpu shared)
    target_link_libraries(${TARGET} PRIVATE UML::BridgeAbi UML::CpuContract UML::MemoryContract)
    # The variant a test links beside a blob of its own carries the framework's
    # symbols itself.
    if(NOT "${ARGN}" STREQUAL "STAND_IN")
        target_link_libraries(${TARGET} PUBLIC uml_arm64_aot_framework)
    endif()
    target_include_directories(${TARGET} PRIVATE ${PROJECT_SOURCE_DIR}/darwin)
    target_compile_definitions(
        ${TARGET}
        PRIVATE
            UML_AOT_DIAGNOSTICS=${DIAGNOSTICS}
            UML_MEMORY_COUNT_AUDIT=${DIAGNOSTICS}
            UML_AOT_KERNEL_STACK_BYTES=${_uml_aot_kernel_stack_bytes}
            UML_AOT_INSTANCE_CAPACITY=${UML_AOT_INSTANCE_CAPACITY}
            UML_AOT_PAGE_STATE_RING=${UML_AOT_PAGE_STATE_RING}
    )
endfunction()

_uml_aot_add_runtime(uml_arm64_aot_runtime 0)
if(UML_AOT_DIAGNOSTICS)
    _uml_aot_add_runtime(uml_arm64_aot_runtime_diagnostics 1)
    set_property(GLOBAL PROPERTY UML_AOT_RUNTIME_TARGET uml_arm64_aot_runtime_diagnostics)
else()
    set_property(GLOBAL PROPERTY UML_AOT_RUNTIME_TARGET uml_arm64_aot_runtime)
endif()

if(UML_BUILD_UNIT_TESTS AND UML_TARGET_MACOS AND NOT UML_AOT_DIAGNOSTICS)
    # The test of an illegal instruction in rewritten code runs on any host: it
    # links the runtime compiled to take the all-zero word for an I8MM form, and
    # a small blob of the test fixture library whose six I8MM words are that
    # word (tests/support/aot/aot_native_sites.py). Neither reaches a product.
    set(_uml_aot_illegal_dir ${_uml_aot_dir}/illegal-test)
    set(_uml_aot_illegal_support ${PROJECT_SOURCE_DIR}/tests/support/aot/aot_native_sites.py)
    set(_uml_aot_illegal_library ${_uml_aot_illegal_dir}/libaotfixture.so)
    set(_uml_aot_illegal_sites ${_uml_aot_illegal_dir}/i8mm_sites.txt)
    set(_uml_aot_illegal_plain ${_uml_aot_illegal_dir}/blob.bin)
    set(_uml_aot_illegal_blob ${_uml_aot_illegal_dir}/blob-stand-in.bin)
    string(REPEAT "0" 64 _uml_aot_illegal_digest)
    file(MAKE_DIRECTORY ${_uml_aot_illegal_dir}/root)
    add_custom_command(
        OUTPUT ${_uml_aot_illegal_library}
        COMMAND
            ${Python3_EXECUTABLE} -B ${_uml_aot_tools}/fixture.py --out ${_uml_aot_illegal_library}
        DEPENDS ${_uml_aot_tools}/fixture.py
        COMMENT "Generating the AOT test library for the illegal instruction test"
        VERBATIM
    )
    add_custom_command(
        OUTPUT ${_uml_aot_illegal_plain} ${_uml_aot_illegal_sites}
        COMMAND
            ${Python3_EXECUTABLE} -B ${_uml_aot_tools}/rewrite.py --root
            ${_uml_aot_illegal_dir}/root --generated
            "/aot-test/libaotfixture.so=${_uml_aot_illegal_library}" --i8mm-dispatched
            "/aot-test/libaotfixture.so" --release-id test-fixtures --release-manifest-sha256
            ${_uml_aot_illegal_digest} --system-partition-sha256 ${_uml_aot_illegal_digest} --out
            ${_uml_aot_illegal_dir}
        DEPENDS
            ${_uml_aot_illegal_library}
            ${_uml_aot_tool_sources}
            ${PROJECT_SOURCE_DIR}/tests/unit/arm64/a64_instruction_decode_partitions.tsv
            ${PROJECT_SOURCE_DIR}/darwin/cpu/arm64/layout/assembly_offsets.h
        COMMENT "Rewriting the AOT test library for the illegal instruction test"
        VERBATIM
    )
    add_custom_command(
        OUTPUT ${_uml_aot_illegal_blob}
        COMMAND
            ${Python3_EXECUTABLE} -B ${_uml_aot_illegal_support} stand-in --blob
            ${_uml_aot_illegal_plain} --sites ${_uml_aot_illegal_sites} --out
            ${_uml_aot_illegal_blob}
        DEPENDS ${_uml_aot_illegal_support} ${_uml_aot_illegal_plain} ${_uml_aot_illegal_sites}
        COMMENT "Standing the zero word in for the I8MM words of the test blob"
        VERBATIM
    )
    add_custom_target(
        uml_aot_illegal_test_inputs
        DEPENDS ${_uml_aot_illegal_library} ${_uml_aot_illegal_sites} ${_uml_aot_illegal_blob}
    )
    uml_declare_architecture_target(uml_aot_illegal_test_inputs cpu shared)
    configure_file(aot_blob.S ${_uml_aot_illegal_dir}/aot_blob_stand_in.S COPYONLY)
    set_source_files_properties(
        ${_uml_aot_illegal_dir}/aot_blob_stand_in.S
        PROPERTIES
            COMPILE_DEFINITIONS "AOT_BLOB=\"${_uml_aot_illegal_blob}\""
            OBJECT_DEPENDS ${_uml_aot_illegal_blob}
    )
    add_library(uml_arm64_aot_illegal_test_blob OBJECT ${_uml_aot_illegal_dir}/aot_blob_stand_in.S)
    uml_declare_architecture_target(uml_arm64_aot_illegal_test_blob cpu shared)
    # The same fixture blob as it is, for the product's own runtime on the
    # host the test runs on.
    configure_file(aot_blob.S ${_uml_aot_illegal_dir}/aot_blob_host.S COPYONLY)
    set_source_files_properties(
        ${_uml_aot_illegal_dir}/aot_blob_host.S
        PROPERTIES
            COMPILE_DEFINITIONS "AOT_BLOB=\"${_uml_aot_illegal_plain}\""
            OBJECT_DEPENDS ${_uml_aot_illegal_plain}
    )
    add_library(uml_arm64_aot_illegal_host_blob OBJECT ${_uml_aot_illegal_dir}/aot_blob_host.S)
    uml_declare_architecture_target(uml_arm64_aot_illegal_host_blob cpu shared)
    _uml_aot_add_runtime(uml_arm64_aot_runtime_illegal_test 0 STAND_IN)
    target_compile_definitions(
        uml_arm64_aot_runtime_illegal_test
        # Four slots of entries, so that a test holds them all.
        PRIVATE UML_AOT_ILLEGAL_STAND_IN=1 UML_AOT_ENTRANT_BITS=2
    )
    set_property(GLOBAL PROPERTY UML_AOT_ILLEGAL_TEST_DIR "${_uml_aot_illegal_dir}")
endif()
