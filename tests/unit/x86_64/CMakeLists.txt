# SPDX-License-Identifier: GPL-2.0-or-later

if(TARGET uml_x86_64_test_cpuid)
    set(_unit_cpuid uml_x86_64_test_cpuid)
    set(_expected_cpuid_profile "UML_X86_CPUID_EXPECTED_PROFILE=\"${UML_X86_CPUID_TEST_PROFILE}\"")
else()
    set(_unit_cpuid uml_x86_64_cpuid)
endif()

# Link the real installable archive, independently of the selected unit object.
add_executable(uml_x86_64_cpuid_archive_tests x86_64_cpuid_archive_tests.cpp)
target_include_directories(uml_x86_64_cpuid_archive_tests PRIVATE ${PROJECT_SOURCE_DIR}/darwin)
target_link_libraries(uml_x86_64_cpuid_archive_tests PRIVATE $<TARGET_FILE:uml_emulator>)
add_dependencies(uml_x86_64_cpuid_archive_tests uml_emulator)
uml_add_unit_test(
    NAME x86-64-cpuid-archive-baseline
    COMMAND uml_x86_64_cpuid_archive_tests
    LABELS cpu;x86-64
)
uml_add_unit_test(
    NAME x86-64-cpuid-kernel-capability-words
    COMMAND uml_x86_64_cpuid_archive_tests
        "${PROJECT_SOURCE_DIR}/kernel/mainline-6.18/slices/x86_64/patches/series/arm64-describe-the-emulated-x86-CPU-in-proc-cpuinfo.patch"
    LABELS cpu;x86-64
)

# uml_add_x86_64_test_binary(<target> <source> [GADGETS] [JIT] [REGION] [TEST_CLOCK]
#     [UNPREPARED] [RUNNER] [LIBRARIES <libraries>...]
#     [DEFINITIONS <definitions>...] [DEPENDS <targets>...])
#
# Builds <target> from <source> on the x86 shared target, with the gadget
# engine for GADGETS and the FEXCore JIT for JIT, then any LIBRARIES. A RUNNER
# lands in bin/ for the tooling tests and, with JIT, sees the arm64 tests'
# register oracle, which checks FEXCore's emitted code. REGION, with JIT, takes
# the executable memory from the owner's region route, as an iOS device and the
# macOS product do, in place of a MAP_JIT window: the binary prepares one region
# before main (jit_region_prepare.cpp), whose executable mapping is
# read-execute for good and is written only through its alias, and links the
# macOS product's own owner object. UNPREPARED, with REGION, leaves the
# preparation to the test, which makes the process's one region itself and so
# takes the owner with the region test's hooks.
function(uml_add_x86_64_test_binary TARGET SOURCE)
    cmake_parse_arguments(
        PARSE_ARGV 2
        _x86
        "GADGETS;JIT;REGION;UNPREPARED;RUNNER;TEST_CLOCK"
        ""
        "LIBRARIES;DEFINITIONS;DEPENDS"
    )
    add_executable(${TARGET} ${SOURCE})
    target_link_libraries(${TARGET} PRIVATE uml_x86_64_target ${_unit_cpuid})
    if(NOT _x86_TEST_CLOCK)
        target_link_libraries(${TARGET} PRIVATE uml_x86_64_timestamp)
    endif()
    if(_x86_GADGETS)
        target_link_libraries(${TARGET} PRIVATE uml_x86_64_gadgets)
    endif()
    if(_x86_REGION AND NOT _x86_JIT)
        message(FATAL_ERROR "${TARGET}: REGION needs JIT")
    endif()
    if(_x86_JIT AND _x86_REGION)
        if(_x86_UNPREPARED)
            set(_owner uml_cpu_executable_memory_region_test)
        else()
            set(_owner uml_cpu_executable_memory_self_region)
            target_sources(${TARGET} PRIVATE jit_region_prepare.cpp)
        endif()
        target_link_libraries(${TARGET} PRIVATE uml_x86_64_jit ${_owner} UML::ThirdPartyFEXCore)
    elseif(_x86_JIT)
        target_link_libraries(
            ${TARGET}
            PRIVATE uml_x86_64_jit uml_cpu_executable_memory UML::ThirdPartyFEXCore
        )
    endif()
    if(_x86_LIBRARIES)
        target_link_libraries(${TARGET} PRIVATE ${_x86_LIBRARIES})
    endif()
    target_link_libraries(${TARGET} PRIVATE UML::CpuContract)
    target_include_directories(${TARGET} PRIVATE ${PROJECT_SOURCE_DIR}/darwin)
    if(_x86_RUNNER)
        set_target_properties(
            ${TARGET}
            PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR}/bin
        )
        if(_x86_JIT)
            target_include_directories(${TARGET} PRIVATE ${PROJECT_SOURCE_DIR}/tests/unit/arm64)
        endif()
    endif()
    if(_x86_DEFINITIONS)
        target_compile_definitions(${TARGET} PRIVATE ${_x86_DEFINITIONS})
    endif()
    if(_x86_DEPENDS)
        add_dependencies(${TARGET} ${_x86_DEPENDS})
    endif()
endfunction()

uml_add_x86_64_test_binary(
    uml_x86_64_gadget_bootstrap_tests
    x86_64_gadget_bootstrap_tests.cpp
    GADGETS
    LIBRARIES uml_test_allocation_failure
    DEFINITIONS ${_expected_cpuid_profile}
)
uml_add_unit_test(
    NAME x86-64-gadget-bootstrap
    COMMAND uml_x86_64_gadget_bootstrap_tests
    LABELS cpu;x86-64
)

# What translated code reads a link by: the {stream, count} pair and the
# guest bounds in front of the stream.
uml_add_x86_64_test_binary(
    uml_x86_64_gadget_link_layout_tests
    x86_64_gadget_link_layout_tests.cpp
    GADGETS
)
uml_add_unit_test(
    NAME x86-64-gadget-link-layout
    COMMAND uml_x86_64_gadget_link_layout_tests
    LABELS cpu;x86-64
)

# What a cached translation is: a body in the address space's arena, and a
# program that is a view of it.
uml_add_x86_64_test_binary(uml_x86_64_gadget_body_tests x86_64_gadget_body_tests.cpp GADGETS)
uml_add_unit_test(
    NAME x86-64-gadget-bodies
    COMMAND uml_x86_64_gadget_body_tests
    LABELS cpu;x86-64;tsan
)

# The same suite with every executor keeping its translations to itself
# (DARWIN_UML_GADGET_SHARED_BODIES=0); the plain run shares them.
uml_add_unit_test(
    NAME x86-64-gadget-bootstrap-private
    COMMAND uml_x86_64_gadget_bootstrap_tests private
    LABELS cpu;x86-64
)

# Executors that share an address space's translations: what sharing does,
# the writer's protocol, and executors on their own threads.
uml_add_x86_64_test_binary(uml_x86_64_gadget_shared_tests x86_64_gadget_shared_tests.cpp GADGETS)
uml_add_unit_test(
    NAME x86-64-gadget-shared-bodies
    COMMAND uml_x86_64_gadget_shared_tests bodies
    LABELS cpu;x86-64
)
uml_add_unit_test(
    NAME x86-64-gadget-shared-store
    COMMAND uml_x86_64_gadget_shared_tests store
    LABELS cpu;x86-64
)
uml_add_unit_test(
    NAME x86-64-gadget-shared-concurrent
    COMMAND uml_x86_64_gadget_shared_tests concurrent
    LABELS cpu;x86-64;tsan
)
uml_add_unit_test(
    NAME x86-64-gadget-shared-bound
    COMMAND uml_x86_64_gadget_shared_tests bound
    LABELS cpu;x86-64;tsan
)

# The gadget engine over a frame that more than one address maps, on the real
# static MMU: a store through another address reaches the translation, the
# write entry's tag follows the frame's holders, and a flush or a failed
# registration leaves nothing runnable unregistered.
uml_add_x86_64_test_binary(
    uml_x86_64_gadget_alias_tests
    x86_64_gadget_alias_tests.cpp
    GADGETS
    LIBRARIES UML::MemoryTestComponent
)
set_property(TARGET uml_x86_64_gadget_alias_tests PROPERTY UML_TEST_OBSERVE_GUEST_FETCH ON)
target_include_directories(
    uml_x86_64_gadget_alias_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/darwin/memory ${PROJECT_SOURCE_DIR}/darwin/memory/mmu
)
uml_add_unit_test(
    NAME x86-64-gadget-alias
    COMMAND uml_x86_64_gadget_alias_tests
    LABELS cpu;x86-64
)
foreach(_save_case IN ITEMS save-alias save-data)
    uml_add_unit_test(
        NAME x86-64-gadget-${_save_case}
        COMMAND uml_x86_64_gadget_alias_tests ${_save_case}
        LABELS cpu;x86-64
    )
endforeach()

# The guest code sampler as the product has it: off unless its variable is
# set, and the sample of a known loop and the page it ran from.
uml_add_x86_64_test_binary(uml_x86_64_gadget_sampler_tests x86_64_gadget_sampler_tests.cpp GADGETS)
uml_add_unit_test(
    NAME x86-64-guest-sampler-off
    COMMAND uml_x86_64_gadget_sampler_tests off
    LABELS cpu;x86-64
)
uml_add_unit_test(
    NAME x86-64-guest-sampler-samples
    COMMAND uml_x86_64_gadget_sampler_tests on
    LABELS cpu;x86-64
)

# The sampler's own logic, on the build of it that has test controls
# (uml_x86_64_guest_sampler_test_variant): the run a stopped carrier is in,
# what a sample is tagged with, the profile file, and the bounds of its
# tables. The variant is linked alone, never beside the product sampler.
uml_add_x86_64_test_binary(
    uml_x86_64_guest_sampler_core_tests
    x86_64_guest_sampler_core_tests.cpp
    LIBRARIES uml_x86_64_guest_sampler_test_variant
)
foreach(
    _uml_sampler_mode
    IN
    ITEMS
        digest
        settings
        bounded
        worker-start
        dump
        order
        attribution
        content
        retranslation
        history
        observers
        protection
        tables
        carriers
)
    uml_add_unit_test(
        NAME x86-64-guest-sampler-${_uml_sampler_mode}
        COMMAND uml_x86_64_guest_sampler_core_tests ${_uml_sampler_mode}
        LABELS cpu;x86-64
    )
endforeach()
unset(_uml_sampler_mode)

# The cache's handling of destroyed address-space generations alone, cheap
# enough for the sanitizer trees.
uml_add_unit_test(
    NAME x86-64-gadget-dead-generations
    COMMAND uml_x86_64_gadget_bootstrap_tests dead-generations
    LABELS cpu;x86-64
)

# The cache's set index alone: it is header-only, so the test links no gadget
# object.
add_executable(uml_x86_64_gadget_cache_index_tests x86_64_gadget_cache_index_tests.cpp)
target_link_libraries(uml_x86_64_gadget_cache_index_tests PRIVATE UML::CpuContract)
target_include_directories(uml_x86_64_gadget_cache_index_tests PRIVATE ${PROJECT_SOURCE_DIR}/darwin)
uml_add_unit_test(
    NAME x86-64-gadget-cache-index
    COMMAND uml_x86_64_gadget_cache_index_tests
    LABELS cpu;x86-64
)

# How a single rounds to a half, which VCVTPS2PH's flags follow, against an
# independent derivation, over every finite single.
uml_add_x86_64_test_binary(
    uml_x86_64_half_round_tests
    x86_64_half_round_tests.cpp
    LIBRARIES UML::ThirdPartySoftFloat
)
uml_add_unit_test(
    NAME x86-64-half-round
    COMMAND uml_x86_64_half_round_tests
    LABELS cpu;x86-64
    PROCESSORS 4
)

# What the model decides in integers -- whether a square root is exact, and
# whether an integer fits the float it converts to -- against SoftFloat's flags.
uml_add_x86_64_test_binary(
    uml_x86_64_fp_model_tests
    x86_64_fp_model_tests.cpp
    LIBRARIES UML::ThirdPartySoftFloat
)
uml_add_unit_test(
    NAME x86-64-fp-model
    COMMAND uml_x86_64_fp_model_tests
    LABELS cpu;x86-64
    PROCESSORS 4
)

uml_add_x86_64_test_binary(uml_x86_64_sse_exactness_tests x86_64_sse_exactness_tests.cpp GADGETS)
uml_add_unit_test(
    NAME x86-64-sse-exactness
    COMMAND uml_x86_64_sse_exactness_tests
    LABELS cpu;x86-64
)

# The flags an Intel Xeon leaves in a masked MXCSR, against the engine's
# ordinary path.
uml_add_x86_64_test_binary(
    uml_x86_64_masked_flags_tests
    x86_64_masked_flags_tests.cpp
    GADGETS
    DEPENDS uml_x86_64_masked_flags
)
uml_add_unit_test(
    NAME x86-64-masked-flags
    COMMAND uml_x86_64_masked_flags_tests "${UML_X86_64_MASKED_FLAGS}"
    LABELS cpu;x86-64
)
# The same cases through the gadget engine's checked path, which corrects
# the flags the ordinary path leaves.
uml_add_unit_test(
    NAME x86-64-masked-flags-checked
    COMMAND uml_x86_64_masked_flags_tests --checked "${UML_X86_64_MASKED_FLAGS}"
    LABELS cpu;x86-64
)

uml_add_x86_64_test_binary(uml_x86_64_code_page_registry_tests code_page_registry_tests.cpp)
uml_add_unit_test(
    NAME x86-64-code-page-registry
    COMMAND uml_x86_64_code_page_registry_tests
    LABELS cpu;x86-64
)

# K instruction traces and complementary FEX assembly programs are normalized
# into source tables. CMake generates the pack without either upstream project
# or an x86 assembler; the ordinary unit test consumes only that pack.
set(_corpus "${UML_X86_64_INSTRUCTION_CORPUS}")
uml_add_x86_64_test_binary(
    uml_x86_64_fex_asm_runner
    fex_asm_runner.cpp
    GADGETS
    RUNNER
    DEPENDS uml_x86_64_instruction_corpus
)
uml_add_unit_test(
    NAME x86-64-instruction-corpus
    COMMAND uml_x86_64_fex_asm_runner "${_corpus}"
    LABELS cpu;x86-64
    TIMEOUT 900
)
# The same corpus with every call into the address space leaving garbage in the
# registers a C++ function does not preserve, which holds each gadget to
# keeping its values across a translation that misses.
uml_add_unit_test(
    NAME x86-64-instruction-corpus-clobbered-calls
    COMMAND uml_x86_64_fex_asm_runner --clobber-calls "${_corpus}"
    LABELS cpu;x86-64
    TIMEOUT 900
)
# The instructions a run retires before each kind of stop, which the JIT
# runner checks against the same counts. The rows that name the flags, x87
# status or MXCSR a faulting store must leave hold the gadget engine to them
# and pin the JIT's known gap.
uml_add_unit_test(
    NAME x86-64-retirement
    COMMAND uml_x86_64_fex_asm_runner --retirement
    LABELS cpu;x86-64
)

# The same corpus through the x86-64 JIT. The engine does not yet implement
# every instruction class the gadget engine does; each record it fails names
# its known class in the exclusion list, and a record that starts passing
# fails the run until its row is removed.
#
# Every JIT row runs on two routes to executable memory. The ordinary route is
# a MAP_JIT window, written inside the thread's write window, which the unit
# trees' JIT still takes. The `-region` rows (target suffix `_region`) take
# their memory from the owner's region route, as an iOS device does once a
# debugger has blessed one region and as the macOS product does by itself:
# it stays read-execute, a write to its executable address, a protection
# change of it or an access past it stops the test, and every write goes
# through the alias.
if(TARGET uml_x86_64_jit)
    uml_add_x86_64_test_binary(
        uml_x86_64_translated_code_store_tests
        x86_64_translated_code_store_tests.cpp
        JIT
    )
    uml_add_unit_test(
        NAME x86-64-translated-code-store
        COMMAND uml_x86_64_translated_code_store_tests
        LABELS cpu;x86-64
        TIMEOUT 30
    )
    uml_add_x86_64_test_binary(
        uml_x86_64_translated_code_files_tests
        x86_64_translated_code_files_tests.cpp
        JIT
    )
    uml_add_unit_test(
        NAME x86-64-translated-code-files
        COMMAND uml_x86_64_translated_code_files_tests
        LABELS cpu;x86-64
        TIMEOUT 120
    )
    uml_add_x86_64_test_binary(
        uml_x86_64_timestamp_tests
        x86_64_timestamp_tests.cpp
        GADGETS
        JIT
        TEST_CLOCK
    )
    target_include_directories(
        uml_x86_64_timestamp_tests
        PRIVATE ${PROJECT_SOURCE_DIR}/tests/unit/arm64
    )
    foreach(_timestamp_frequency IN ITEMS 24000000 1000000000)
        uml_add_unit_test(
            NAME x86-64-timestamp-units-${_timestamp_frequency}
            COMMAND uml_x86_64_timestamp_tests ${_timestamp_frequency}
            LABELS cpu;x86-64
        )
    endforeach()
    # The jump the JIT restarts a compile with, from the installed header and
    # library alone.
    add_executable(uml_x86_64_jit_restart_jump_tests x86_64_jit_restart_jump_tests.cpp)
    target_link_libraries(uml_x86_64_jit_restart_jump_tests PRIVATE UML::ThirdPartyFEXCore)
    uml_add_unit_test(
        NAME x86-64-jit-restart-jump
        COMMAND uml_x86_64_jit_restart_jump_tests
        LABELS cpu;x86-64
    )
    # The translator's container allocator, from the installed header and
    # library alone.
    add_executable(uml_x86_64_jit_container_alloc_tests x86_64_jit_container_alloc_tests.cpp)
    target_link_libraries(uml_x86_64_jit_container_alloc_tests PRIVATE UML::ThirdPartyFEXCore)
    uml_add_unit_test(
        NAME x86-64-jit-container-alloc
        COMMAND uml_x86_64_jit_container_alloc_tests
        LABELS cpu;x86-64
    )
    set(_exclusions "${CMAKE_CURRENT_SOURCE_DIR}/jit_corpus_exclusions.tsv")
    foreach(_route IN ITEMS ordinary region)
        if(_route STREQUAL "region")
            set(_t "_region")
            set(_n "-region")
            set(_region REGION)
            set(_prepared_by_test REGION UNPREPARED)
            set(_route_define UML_X86_JIT_REGION=1)
            # The scan reads each unit once, so no segment may start over under
            # it: the region route's engines have a small pool by default, and
            # one of this size holds the whole corpus and fits its region.
            set(_scan_buffer --code-pool-bytes 58720256)
        else()
            set(_t "")
            set(_n "")
            set(_region "")
            set(_prepared_by_test "")
            set(_route_define UML_X86_JIT_REGION=0)
            set(_scan_buffer "")
        endif()
        uml_add_x86_64_test_binary(
            uml_x86_64_fex_asm_jit_runner${_t}
            fex_asm_runner.cpp
            JIT
            ${_region}
            RUNNER
            DEFINITIONS UML_FEX_ASM_JIT=1
            DEPENDS uml_x86_64_instruction_corpus
        )
        if(UML_X86_TRANSLATED_CODE_REFERENCE)
            target_compile_definitions(
                uml_x86_64_fex_asm_jit_runner${_t}
                PRIVATE UML_X86_TRANSLATED_CODE_REFERENCE=1
            )
            uml_add_unit_test(
                NAME x86-64-jit-store-reference-corpus${_n}
                COMMAND "${CMAKE_COMMAND}" -E env DARWIN_UML_X86_TRANSLATED_CODE_REFERENCE=1
                $<TARGET_FILE:uml_x86_64_fex_asm_jit_runner${_t}> --translated-store
                --code-pool-bytes 524288 --require-wraps 1 --exclusions "${_exclusions}" "${_corpus}"
                LABELS cpu;x86-64
                TIMEOUT 300
            )
        endif()
        uml_add_unit_test(
            NAME x86-64-jit-instruction-corpus${_n}
            COMMAND uml_x86_64_fex_asm_jit_runner${_t} --exclusions "${_exclusions}"
                "${_corpus}"
            LABELS cpu;x86-64
            TIMEOUT 300
        )
        # The same run from a code-size estimate of one byte per IR node: every
        # unit past the first buffer's baseline outgrows it and restarts with a
        # larger one, with the same results.
        uml_add_unit_test(
            NAME x86-64-jit-code-buffer-growth${_n}
            COMMAND uml_x86_64_fex_asm_jit_runner${_t} --exclusions "${_exclusions}"
                --code-size-per-node 1 --require-growth "${_corpus}"
            LABELS cpu;x86-64
            TIMEOUT 300
        )
        # The same run from a code pool small enough that it fills over and
        # over: each time it is full, a segment starts over inside the same
        # memory, as the one executable region of a device requires, with the
        # same results. The run fails unless fifty segments were given up.
        uml_add_unit_test(
            NAME x86-64-jit-code-buffer-wrap${_n}
            COMMAND uml_x86_64_fex_asm_jit_runner${_t} --exclusions "${_exclusions}"
                --code-pool-bytes 262144 --require-wraps 50 "${_corpus}"
            LABELS cpu;x86-64
            TIMEOUT 300
        )
        # And from segments so small that some units do not fit one: the engine
        # compiles each from fewer of its instructions, with the same
        # results.
        uml_add_unit_test(
            NAME x86-64-jit-code-buffer-split${_n}
            COMMAND uml_x86_64_fex_asm_jit_runner${_t} --exclusions "${_exclusions}"
                --code-pool-bytes 65536 --require-splits 20 "${_corpus}"
            LABELS cpu;x86-64
            TIMEOUT 300
        )
        # No block FEXCore emits for the corpus names x18, which Darwin clears
        # when it interrupts a thread.
        uml_add_unit_test(
            NAME x86-64-jit-emitted-registers${_n}
            COMMAND uml_x86_64_fex_asm_jit_runner${_t} --exclusions "${_exclusions}"
                --emitted-registers ${_scan_buffer} "${_corpus}"
            LABELS cpu;x86-64
            TIMEOUT 300
        )
        # XE's differential harness through the JIT, against the gadget engine's
        # oracle under every MXCSR rounding, DAZ and FTZ setting, with #XM for a
        # denormal operand, and against the gadget engine under MXCSRs that
        # unmask other exceptions.
        uml_add_x86_64_test_binary(
            uml_x86_64_sse_exactness_jit_tests${_t}
            x86_64_sse_exactness_tests.cpp
            GADGETS
            JIT
            ${_region}
            DEFINITIONS UML_SSE_EXACTNESS_JIT=1 UML_X86_64_SSE_LOOP_JIT=1
        )
        uml_add_unit_test(
            NAME x86-64-jit-sse-exactness${_n}
            COMMAND uml_x86_64_sse_exactness_jit_tests${_t}
            LABELS cpu;x86-64
        )
        # The masked flags through the JIT.
        uml_add_x86_64_test_binary(
            uml_x86_64_masked_flags_jit_tests${_t}
            x86_64_masked_flags_tests.cpp
            GADGETS
            JIT
            ${_region}
            DEFINITIONS UML_X86_64_SSE_LOOP_JIT=1
            DEPENDS uml_x86_64_masked_flags
        )
        uml_add_unit_test(
            NAME x86-64-jit-masked-flags${_n}
            COMMAND uml_x86_64_masked_flags_jit_tests${_t} "${UML_X86_64_MASKED_FLAGS}"
            LABELS cpu;x86-64
        )
        uml_add_unit_test(
            NAME x86-64-jit-retirement${_n}
            COMMAND uml_x86_64_fex_asm_jit_runner${_t} --retirement
            LABELS cpu;x86-64
        )
        # Tiered execution: the corpus and the retirement counts again from every
        # handover of the gadget engine to the JIT, at every instruction boundary
        # of a short case and a ladder of them in a long one, which must end as
        # either engine alone does.
        uml_add_x86_64_test_binary(
            uml_x86_64_fex_asm_switch_runner${_t}
            fex_asm_runner.cpp
            GADGETS
            JIT
            ${_region}
            RUNNER
            DEFINITIONS UML_FEX_ASM_JIT=1 UML_FEX_ASM_SWITCH=1
            DEPENDS uml_x86_64_instruction_corpus
        )
        uml_add_unit_test(
            NAME x86-64-tier-switch-corpus${_n}
            COMMAND uml_x86_64_fex_asm_switch_runner${_t}
                --exclusions "${CMAKE_CURRENT_SOURCE_DIR}/tier_switch_exclusions.tsv"
                --switch-sweep "${_corpus}"
            LABELS cpu;x86-64
            TIMEOUT 1800
        )
        uml_add_unit_test(
            NAME x86-64-tier-switch-retirement${_n}
            COMMAND uml_x86_64_fex_asm_switch_runner${_t} --switch-sweep --retirement
            LABELS cpu;x86-64
        )
        # Message passing between two engines on two host threads: a space that
        # orders stores never shows the flag without the data, and one that
        # does not shows it, so the check would see the order go missing.
        uml_add_x86_64_test_binary(
            uml_x86_64_jit_store_order_tests${_t}
            x86_64_jit_store_order_tests.cpp
            JIT
            ${_region}
        )
        uml_add_unit_test(
            NAME x86-64-jit-store-order${_n}
            COMMAND uml_x86_64_jit_store_order_tests${_t}
            LABELS cpu;x86-64
            PROCESSORS 2
            TIMEOUT 300
        )
        # An engine makes a gone address space's space over for the next one,
        # which must translate the new bytes, and a destroyed engine leaves no
        # FEXCore mapping behind.
        uml_add_x86_64_test_binary(
            uml_x86_64_jit_space_tests${_t}
            x86_64_jit_space_tests.cpp
            JIT
            ${_region}
        )
        uml_add_unit_test(
            NAME x86-64-jit-space-recycling${_n}
            COMMAND uml_x86_64_jit_space_tests${_t}
            LABELS cpu;x86-64
            TIMEOUT 300
        )
        # What the JIT's code map holds: each compiled block under the content
        # digest of its page, written by FEXCore's own writer.
        uml_add_x86_64_test_binary(
            uml_x86_64_jit_code_map_tests${_t}
            x86_64_jit_code_map_tests.cpp
            JIT
            ${_region}
        )
        uml_add_unit_test(
            NAME x86-64-jit-code-map${_n}
            COMMAND uml_x86_64_jit_code_map_tests${_t}
            LABELS cpu;x86-64
            TIMEOUT 300
        )
        # x86's protocol for code another processor changes: a store into
        # translated code publishes after it lands, and CPUID and IRET end the
        # run so the runtime hands over the changes before the code after them.
        uml_add_x86_64_test_binary(
            uml_x86_64_jit_code_change_tests${_t}
            x86_64_jit_code_change_tests.cpp
            JIT
            ${_region}
        )
        uml_add_unit_test(
            NAME x86-64-jit-code-change${_n}
            COMMAND uml_x86_64_jit_code_change_tests${_t}
            LABELS cpu;x86-64
            TIMEOUT 300
        )
        # The JIT over a frame that more than one address maps, on the real static
        # MMU: a store through another address reaches the compiled code, the
        # running unit leaves before such a store, and a failed registration
        # reports a fetch fault the kernel resolves.
        uml_add_x86_64_test_binary(
            uml_x86_64_jit_alias_tests${_t}
            x86_64_jit_alias_tests.cpp
            JIT
            ${_region}
            LIBRARIES UML::MemoryTestComponent UML::BridgeAbi
        )
        target_include_directories(
            uml_x86_64_jit_alias_tests${_t}
            PRIVATE ${PROJECT_SOURCE_DIR}/darwin/memory ${PROJECT_SOURCE_DIR}/darwin/memory/mmu
        )
        uml_add_unit_test(
            NAME x86-64-jit-alias${_n}
            COMMAND uml_x86_64_jit_alias_tests${_t}
            LABELS cpu;x86-64
            TIMEOUT 300
        )
        if(UML_X86_TRANSLATED_CODE_REFERENCE)
            target_compile_definitions(
                uml_x86_64_jit_alias_tests${_t}
                PRIVATE UML_X86_TRANSLATED_CODE_REFERENCE=1
            )
        endif()
        uml_add_unit_test(
            NAME x86-64-jit-translated-code${_n}
            COMMAND "${CMAKE_COMMAND}" -E env DARWIN_UML_X86_TRANSLATED_CODE_REFERENCE=1
            $<TARGET_FILE:uml_x86_64_jit_alias_tests${_t}> translated-code
        LABELS cpu;x86-64
        TIMEOUT 30
        )
        foreach(_save_case IN ITEMS save-alias save-data)
            uml_add_unit_test(
                NAME x86-64-jit-${_save_case}${_n}
                COMMAND uml_x86_64_jit_alias_tests${_t} ${_save_case}
                LABELS cpu;x86-64
            )
        endforeach()
        # The lookup cache's first level grows under indirect branches that keep
        # missing it, and a branch to guest address 0 afterwards is the guest's
        # fault.
        uml_add_x86_64_test_binary(
            uml_x86_64_jit_lookup_tests${_t}
            x86_64_jit_lookup_tests.cpp
            JIT
            ${_region}
        )
        uml_add_unit_test(
            NAME x86-64-jit-lookup${_n}
            COMMAND uml_x86_64_jit_lookup_tests${_t}
            LABELS cpu;x86-64
            TIMEOUT 300
        )
        # A unit of megabytes of host code: its cold paths, further from their
        # users than a short address reaches, return to the right place after the
        # unit moves into the code buffer, and a fixed buffer too small for it
        # runs it as shorter units.
        uml_add_x86_64_test_binary(
            uml_x86_64_jit_large_unit_tests${_t}
            x86_64_jit_large_unit_tests.cpp
            JIT
            ${_region}
        )
        uml_add_unit_test(
            NAME x86-64-jit-large-unit${_n}
            COMMAND uml_x86_64_jit_large_unit_tests${_t}
            LABELS cpu;x86-64
            TIMEOUT 300
        )
        # One pool of translated code for every address space, in pools small
        # enough to give segments up often.
        uml_add_x86_64_test_binary(
            uml_x86_64_jit_pool_tests${_t}
            x86_64_jit_pool_tests.cpp
            JIT
            ${_region}
        )
        uml_add_unit_test(
            NAME x86-64-jit-pool${_n}
            COMMAND uml_x86_64_jit_pool_tests${_t}
            LABELS cpu;x86-64;tsan
            TIMEOUT 300
        )
        if(UML_X86_CODE_POOL_CHECK)
            # Each mistake that the checker knows, made on purpose in a pool
            # small enough to turn often, with owner numbers that start over.
            foreach(_mistake RANGE 1 13)
                set(_test x86-64-jit-pool-mistake-${_mistake}${_n})
                uml_add_unit_test(
                    NAME ${_test}
                    COMMAND uml_x86_64_jit_pool_tests${_t}
                    LABELS cpu;x86-64
                    TIMEOUT 300
                )
                set_tests_properties(
                    ${_test}
                    PROPERTIES
                        ENVIRONMENT
                            "FEXCORE_CODE_POOL_SHAPE=16,64,3;FEXCORE_CODE_POOL_MISTAKE=${_mistake}"
                        PASS_REGULAR_EXPRESSION "code pool check failed"
                )
            endforeach()
        endif()
        # The guest state a dispatch leaves from inside a unit, and from units
        # all over the largest code pool.
        uml_add_x86_64_test_binary(
            uml_x86_64_jit_exit_state_tests${_t}
            x86_64_jit_exit_state_tests.cpp
            JIT
            ${_region}
        )
        uml_add_unit_test(
            NAME x86-64-jit-exit-state${_n}
            COMMAND uml_x86_64_jit_exit_state_tests${_t}
            LABELS cpu;x86-64
            TIMEOUT 300
        )
        # The prepared region is smaller than these buffers.
        if(NOT _region)
            foreach(_far_bytes IN ITEMS 134217728)
                uml_add_unit_test(
                    NAME x86-64-jit-exit-state-far-${_far_bytes}
                    COMMAND uml_x86_64_jit_exit_state_tests far ${_far_bytes}
                    LABELS cpu;x86-64
                    TIMEOUT 600
                )
            endforeach()
        endif()
        # Guest accesses through the software TLB: across pages that lie apart
        # in host memory, at constant displacements, after a page's host memory
        # changes, and a mask one block must not take from another.
        uml_add_x86_64_test_binary(
            uml_x86_64_jit_access_tests${_t}
            x86_64_jit_access_tests.cpp
            JIT
            ${_region}
        )
        uml_add_unit_test(
            NAME x86-64-jit-access${_n}
            COMMAND uml_x86_64_jit_access_tests${_t}
            LABELS cpu;x86-64
            TIMEOUT 300
        )
        # The sizes a host sets for the code buffer and the lookup cache are
        # checked in a release build, and a bad one stops the process with a
        # message.
        uml_add_x86_64_test_binary(
            uml_x86_64_jit_host_size_tests${_t}
            x86_64_jit_host_size_tests.cpp
            JIT
            ${_region}
        )
        uml_add_unit_test(
            NAME x86-64-jit-host-sizes${_n}
            COMMAND uml_x86_64_jit_host_size_tests${_t}
            LABELS cpu;x86-64
            TIMEOUT 300
        )
        # What a vCPU hands the JIT before each run: the stuck participants are
        # settled first, before either early return.
        uml_add_x86_64_test_binary(
            uml_x86_64_jit_sync_tests${_t}
            x86_64_jit_sync_tests.cpp
            JIT
            ${_region}
            LIBRARIES UML::MemoryTestComponent UML::BridgeAbi
        )
        target_include_directories(
            uml_x86_64_jit_sync_tests${_t}
            PRIVATE ${PROJECT_SOURCE_DIR}/darwin/memory ${PROJECT_SOURCE_DIR}/darwin/memory/mmu
        )
        uml_add_unit_test(
            NAME x86-64-jit-sync${_n}
            COMMAND uml_x86_64_jit_sync_tests${_t}
            LABELS cpu;x86-64
        )
        # CPUID through the JIT answers every leaf and subleaf as cpuid.hpp does,
        # AVX-VNNI's included.
        uml_add_x86_64_test_binary(
            uml_x86_64_jit_cpuid_tests${_t}
            x86_64_jit_cpuid_tests.cpp
            JIT
            ${_region}
            DEFINITIONS ${_expected_cpuid_profile}
        )
        uml_add_unit_test(
            NAME x86-64-jit-cpuid${_n}
            COMMAND uml_x86_64_jit_cpuid_tests${_t}
            LABELS cpu;x86-64
            TIMEOUT 300
        )
        # LDMXCSR and POPF end a dispatch exactly when they leave another
        # floating-point mode than the space's, in every mode.
        uml_add_x86_64_test_binary(
            uml_x86_64_jit_fp_mode_tests${_t}
            x86_64_jit_fp_mode_tests.cpp
            JIT
            ${_region}
        )
        uml_add_unit_test(
            NAME x86-64-jit-fp-mode${_n}
            COMMAND uml_x86_64_jit_fp_mode_tests${_t}
            LABELS cpu;x86-64
        )
        # 64-bit mode ignores 0x66 on a near branch.
        uml_add_x86_64_test_binary(
            uml_x86_64_jit_branch_size_tests${_t}
            x86_64_jit_branch_size_tests.cpp
            JIT
            ${_region}
        )
        uml_add_unit_test(
            NAME x86-64-jit-branch-size${_n}
            COMMAND uml_x86_64_jit_branch_size_tests${_t}
            LABELS cpu;x86-64
        )
        # VPDPBUSD and its relatives under every lowering the host can run.
        uml_add_x86_64_test_binary(
            uml_x86_64_jit_vnni_tests${_t}
            x86_64_jit_vnni_tests.cpp
            JIT
            ${_region}
        )
        uml_add_unit_test(
            NAME x86-64-jit-vnni${_n}
            COMMAND uml_x86_64_jit_vnni_tests${_t}
            LABELS cpu;x86-64
            TIMEOUT 300
        )
        # The ES string forms under the address-size prefix in compatibility
        # mode, which wrap at 64 KiB.
        uml_add_x86_64_test_binary(
            uml_x86_64_jit_address_size_tests${_t}
            x86_64_jit_address_size_tests.cpp
            JIT
            ${_region}
        )
        uml_add_unit_test(
            NAME x86-64-jit-address-size${_n}
            COMMAND uml_x86_64_jit_address_size_tests${_t}
            LABELS cpu;x86-64
        )
        # REP STOS and REP MOVS against their element-by-element definition,
        # with faults between elements and fills over translated code.
        uml_add_x86_64_test_binary(
            uml_x86_64_jit_string_tests${_t}
            x86_64_jit_string_tests.cpp
            JIT
            ${_region}
        )
        uml_add_unit_test(
            NAME x86-64-jit-string${_n}
            COMMAND uml_x86_64_jit_string_tests${_t}
            LABELS cpu;x86-64
        )
        # FS and GS limits in compatibility mode, over one engine so that the
        # translations of earlier descriptors are still there.
        uml_add_x86_64_test_binary(
            uml_x86_64_jit_segment_limit_tests${_t}
            x86_64_jit_segment_limit_tests.cpp
            JIT
            ${_region}
        )
        uml_add_unit_test(
            NAME x86-64-jit-segment-limit${_n}
            COMMAND uml_x86_64_jit_segment_limit_tests${_t}
            LABELS cpu;x86-64
        )
        # The gather encodings that raise #UD, and one that loads.
        uml_add_x86_64_test_binary(
            uml_x86_64_jit_gather_tests${_t}
            x86_64_jit_gather_tests.cpp
            JIT
            ${_region}
        )
        uml_add_unit_test(
            NAME x86-64-jit-gather${_n}
            COMMAND uml_x86_64_jit_gather_tests${_t}
            LABELS cpu;x86-64
        )
        # What one whole-process budget gives every engine on an iOS device, each
        # named limit at its edges, the budget published once and the engines
        # admitted to the region's capacity. The region variant takes the
        # process's one region from the test.
        uml_add_x86_64_test_binary(
            uml_x86_64_jit_geometry_tests${_t}
            x86_64_jit_geometry_tests.cpp
            JIT
            ${_prepared_by_test}
            DEFINITIONS ${_route_define}
        )
        uml_add_unit_test(
            NAME x86-64-jit-geometry${_n}
            COMMAND uml_x86_64_jit_geometry_tests${_t}
            LABELS cpu;x86-64
        )
        # The preparation of the executable memory as one step, over a registry
        # and a region the test steers: a second preparation that asks while the
        # first wires its region, a debugger that is not there, and what a commit
        # holds. It touches neither the process's registry nor its region, so one
        # route runs it.
        if(_route STREQUAL "ordinary")
            uml_add_x86_64_test_binary(
                uml_x86_64_jit_preparation_tests
                x86_64_jit_preparation_tests.cpp
                JIT
            )
            uml_add_unit_test(
                NAME x86-64-jit-preparation
                COMMAND uml_x86_64_jit_preparation_tests
                LABELS cpu;x86-64
            )
        endif()
        # The runtime's seam to the JIT and the context that dispatches to it
        # (the runtime's test variant, built with the x86-64 product's macros: the
        # unit builds define them off), on the region route with the region left to
        # the test.
        if(_route STREQUAL "region")
            uml_add_x86_64_test_binary(
                uml_x86_64_jit_seam_tests
                x86_64_jit_seam_tests.cpp
                JIT
                REGION
                UNPREPARED
                LIBRARIES
                    UML::MemoryTestComponent
                    UML::BridgeAbi
                    UML::RuntimeContract
                    UML::Descriptor
                    UML::RunRouting
                    UML::HostEnvironment
                    UML::MemoryHeap
                    uml_cpu_engine_factory
                    uml_static_guest_memory
            )
            target_sources(
                uml_x86_64_jit_seam_tests
                PRIVATE $<TARGET_OBJECTS:uml_runtime_x86_jit_test_variant>
            )
            target_compile_options(
                uml_x86_64_jit_seam_tests
                PRIVATE
                    -UDARWIN_UML_X86_64_JIT
                    -DDARWIN_UML_X86_64_JIT=1
                    -UDARWIN_UML_X86_64_USERSPACE_ONLY
                    -DDARWIN_UML_X86_64_USERSPACE_ONLY=1
            )
            target_include_directories(
                uml_x86_64_jit_seam_tests
                PRIVATE ${PROJECT_SOURCE_DIR}/darwin/memory ${PROJECT_SOURCE_DIR}/darwin/memory/mmu
            )
            uml_add_unit_test(
                NAME x86-64-jit-seam
                COMMAND uml_x86_64_jit_seam_tests
                LABELS cpu;x86-64
            )
            # The end of an engine through the seam's deleter under Guard Malloc,
            # run directly because a protected launcher drops the variable. A
            # binary with AddressSanitizer or ThreadSanitizer is killed at launch
            # under it (both replace malloc), so such a tree has no such test.
            if(
                EXISTS /usr/lib/libgmalloc.dylib
                AND NOT CMAKE_CXX_FLAGS MATCHES "-fsanitize=[^ ]*(address|thread)"
            )
                uml_add_unit_test(
                    NAME x86-64-jit-seam-guard-malloc
                    COMMAND uml_x86_64_jit_seam_tests
                    LABELS cpu;x86-64
                    TIMEOUT 300
                )
                set_property(
                    TEST x86-64-jit-seam-guard-malloc
                    APPEND
                    PROPERTY ENVIRONMENT "DYLD_INSERT_LIBRARIES=/usr/lib/libgmalloc.dylib"
                )
            endif()
        endif()
        # The pages an engine writes through the alias and the blocks it keeps for
        # its next context. The region variant prepares a region from a budget and
        # runs engines past every figure of its geometry: more address spaces than
        # contexts, more code than a buffer holds, more blocks than the first level
        # of the lookup cache has entries.
        uml_add_x86_64_test_binary(
            uml_x86_64_jit_code_memory_tests${_t}
            x86_64_jit_code_memory_tests.cpp
            JIT
            ${_prepared_by_test}
            DEFINITIONS ${_route_define}
        )
        uml_add_unit_test(
            NAME x86-64-jit-code-memory${_n}
            COMMAND uml_x86_64_jit_code_memory_tests${_t}
            LABELS cpu;x86-64
            TIMEOUT 300
        )
        # The same binary under Guard Malloc, which a region engine's end must
        # survive: the pages it wrote are given back as its blocks go, and nothing
        # of it is read after it is freed. The binary runs directly, since a
        # protected launcher such as nice drops DYLD_INSERT_LIBRARIES. An
        # AddressSanitizer or ThreadSanitizer tree has no such test, as above.
        if(
            _n STREQUAL "-region"
            AND EXISTS /usr/lib/libgmalloc.dylib
            AND NOT CMAKE_CXX_FLAGS MATCHES "-fsanitize=[^ ]*(address|thread)"
        )
            uml_add_unit_test(
                NAME x86-64-jit-code-memory-region-guard-malloc
                COMMAND uml_x86_64_jit_code_memory_tests${_t}
                LABELS cpu;x86-64
                TIMEOUT 300
            )
            set_property(
                TEST x86-64-jit-code-memory-region-guard-malloc
                APPEND
                PROPERTY ENVIRONMENT "DYLD_INSERT_LIBRARIES=/usr/lib/libgmalloc.dylib"
            )
        endif()
    endforeach()
endif()
