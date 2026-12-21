# SPDX-License-Identifier: GPL-2.0-or-later
#
# This family manifest is included by the ARM64 unit-test directory.
# The static MMU a composition links: the audited compilation where the AOT
# runtime is the diagnostics one (darwin/memory/CMakeLists.txt).
get_property(_uml_static_mmu GLOBAL PROPERTY UML_STATIC_MMU_TARGET)
# Compose ordinary tests from the production engine targets. Focused JIT
# diagnostic tests substitute the counter-enabled executor variant;
# common conformance stays on the ordinary runtime path.
set(UML_STATIC_RUNTIME_TEST_BASE_OBJECTS
    $<TARGET_OBJECTS:uml_host_topology>
    $<TARGET_OBJECTS:uml_run_routing>
    $<TARGET_OBJECTS:uml_static_runtime>
    $<TARGET_OBJECTS:uml_cpu_engine_factory>
    $<TARGET_OBJECTS:uml_arm64_gadget_engine>
    $<TARGET_OBJECTS:uml_arm64_jit_engine>
    $<TARGET_OBJECTS:uml_arm64_gadget_executor>
    $<TARGET_OBJECTS:uml_cpu_executable_memory>
    $<TARGET_OBJECTS:uml_arm64_jit>
    $<TARGET_OBJECTS:uml_arm64_aarch32_decoder>
    $<TARGET_OBJECTS:uml_arm64_aarch32_semantics>
    $<TARGET_OBJECTS:uml_arm64_jit_test_support>
    $<TARGET_OBJECTS:uml_static_guest_memory>
    $<TARGET_OBJECTS:uml_runtime_context>
)
if(TARGET uml_arm64_aot_framework)
    # The executor enters the ahead-of-time code of an accepted release.
    get_property(_uml_aot_runtime GLOBAL PROPERTY UML_AOT_RUNTIME_TARGET)
    list(APPEND UML_STATIC_RUNTIME_TEST_BASE_OBJECTS $<TARGET_OBJECTS:${_uml_aot_runtime}>)
endif()
if(TARGET uml_x86_64_gadgets)
    list(
        APPEND UML_STATIC_RUNTIME_TEST_BASE_OBJECTS
        $<TARGET_OBJECTS:uml_x86_64_target>
        $<TARGET_OBJECTS:uml_x86_64_cpuid>
        $<TARGET_OBJECTS:uml_x86_64_timestamp>
        $<TARGET_OBJECTS:uml_x86_64_gadgets>
    )
    # Static-runtime test binaries compose production OBJECT carriers
    # directly, so carry the x87 archives that would otherwise propagate
    # through the production component target.
    link_libraries(UML::ThirdPartyCephes128)
endif()
set(UML_STATIC_RUNTIME_TEST_OBJECTS
    ${UML_STATIC_RUNTIME_TEST_BASE_OBJECTS}
    $<TARGET_OBJECTS:uml_arm64_jit_executor>
)
set(UML_STATIC_RUNTIME_DIAGNOSTIC_TEST_OBJECTS
    ${UML_STATIC_RUNTIME_TEST_BASE_OBJECTS}
    $<TARGET_OBJECTS:uml_arm64_jit_diagnostics_executor>
)
# uml_add_arm64_unit_test() OBJECTS for tests that enter the static
# runtime, with and without the guest engine selector, and with the
# diagnostics executor.
set(UML_ARM64_RUNTIME_TEST_OBJECTS
    $<TARGET_OBJECTS:uml_runtime_guest_selector>
    $<TARGET_OBJECTS:uml_arm64_gadgets>
    $<TARGET_OBJECTS:uml_arm64_aarch32_decoder>
    $<TARGET_OBJECTS:uml_arm64_aarch32_semantics>
    $<TARGET_OBJECTS:uml_arm64_execution_helpers>
    $<TARGET_OBJECTS:${_uml_static_mmu}>
    ${UML_STATIC_RUNTIME_TEST_OBJECTS}
)
set(UML_ARM64_RUNTIME_DIAGNOSTIC_TEST_OBJECTS
    $<TARGET_OBJECTS:uml_runtime_guest_selector>
    $<TARGET_OBJECTS:uml_arm64_gadgets>
    $<TARGET_OBJECTS:uml_arm64_aarch32_decoder>
    $<TARGET_OBJECTS:uml_arm64_aarch32_semantics>
    $<TARGET_OBJECTS:uml_arm64_execution_helpers>
    $<TARGET_OBJECTS:${_uml_static_mmu}>
    ${UML_STATIC_RUNTIME_DIAGNOSTIC_TEST_OBJECTS}
)
set(UML_ARM64_STATIC_TEST_OBJECTS
    $<TARGET_OBJECTS:uml_arm64_gadgets>
    $<TARGET_OBJECTS:uml_arm64_aarch32_decoder>
    $<TARGET_OBJECTS:uml_arm64_aarch32_semantics>
    $<TARGET_OBJECTS:uml_arm64_execution_helpers>
    $<TARGET_OBJECTS:${_uml_static_mmu}>
    ${UML_STATIC_RUNTIME_TEST_OBJECTS}
)

if(UML_TARGET_MACOS AND NOT UML_AOT_DIAGNOSTICS)
    # This binary substitutes a synthetic binder and block for the blob and
    # its runtime. Reuse the production AOT adapters and executors when built.
    set(_aot_entry_test_objects ${UML_ARM64_STATIC_TEST_OBJECTS})
    if(TARGET uml_arm64_aot_framework)
        list(REMOVE_ITEM _aot_entry_test_objects $<TARGET_OBJECTS:${_uml_aot_runtime}>)
    else()
        list(
            TRANSFORM _aot_entry_test_objects
            REPLACE "(uml_arm64_(gadget|jit))_(engine|executor)>" "\\1_aot_test_\\3>"
        )
    endif()
    uml_add_arm64_unit_test(
        aot_code_synchronize
        WITHOUT_HARNESS
        TIMEOUT 30
        OBJECTS ${_aot_entry_test_objects}
    )
    target_link_libraries(uml_arm64_aot_code_synchronize_tests PRIVATE UML::CpuContract)
endif()

if(TARGET uml_arm64_aot_runtime_illegal_test)
    # The engines against a runtime that takes the zero word for an I8MM form
    # and a blob of the fixture library with that word where it has I8MM
    # forms, on any host: an illegal instruction in rewritten code ends in the
    # guest's, on both engines, and any other one is not answered.
    get_property(_uml_aot_illegal_dir GLOBAL PROPERTY UML_AOT_ILLEGAL_TEST_DIR)
    set(_aot_illegal_test_objects ${UML_ARM64_STATIC_TEST_OBJECTS})
    list(
        TRANSFORM _aot_illegal_test_objects
        REPLACE "uml_arm64_aot_runtime>" "uml_arm64_aot_runtime_illegal_test>"
    )
    list(APPEND _aot_illegal_test_objects $<TARGET_OBJECTS:uml_arm64_aot_illegal_test_blob>)
    uml_add_arm64_unit_test(
        aot_illegal
        WITHOUT_HARNESS
        TIMEOUT 60
        OBJECTS ${_aot_illegal_test_objects}
        ARGS ${_uml_aot_illegal_dir}/libaotfixture.so ${_uml_aot_illegal_dir}/i8mm_sites.txt
    )
    target_link_libraries(uml_arm64_aot_illegal_tests PRIVATE UML::CpuContract)
    add_dependencies(uml_arm64_aot_illegal_tests uml_aot_illegal_test_inputs)

    # The handler's decisions (the syndrome, the stack) and the table of the
    # entries it answers for, which has four slots in this runtime.
    uml_add_arm64_unit_test(
        aot_illegal_entries
        WITHOUT_HARNESS
        TIMEOUT 120
        OBJECTS ${_aot_illegal_test_objects}
        ARGS ${_uml_aot_illegal_dir}/libaotfixture.so ${_uml_aot_illegal_dir}/i8mm_sites.txt
    )
    target_link_libraries(uml_arm64_aot_illegal_entries_tests PRIVATE UML::CpuContract)
    add_dependencies(uml_arm64_aot_illegal_entries_tests uml_aot_illegal_test_inputs)

    # The product's runtime against the same blob as it is: the host decides.
    set(_aot_illegal_host_objects ${UML_ARM64_STATIC_TEST_OBJECTS})
    list(APPEND _aot_illegal_host_objects $<TARGET_OBJECTS:uml_arm64_aot_illegal_host_blob>)
    add_executable(uml_arm64_aot_illegal_host_tests arm64_aot_illegal_host_tests.cpp)
    uml_configure_arm64_unit_target(
        uml_arm64_aot_illegal_host_tests
        TRUE
        FALSE
        ${_aot_illegal_host_objects}
    )
    target_link_libraries(uml_arm64_aot_illegal_host_tests PRIVATE UML::CpuContract)
    add_dependencies(uml_arm64_aot_illegal_host_tests uml_aot_illegal_test_inputs)
    uml_add_unit_test(
        NAME arm64-aot-illegal-host
        COMMAND
            uml_arm64_aot_illegal_host_tests ${_uml_aot_illegal_dir}/libaotfixture.so
            ${_uml_aot_illegal_dir}/i8mm_sites.txt
        TIMEOUT 60
    )
endif()

if(TARGET uml_arm64_aot_framework)
    link_libraries(uml_arm64_aot_framework)
endif()

# The tests that read the AArch32 library-exit counters, with the
# semantic library variant that has them in place of the library.
set(UML_ARM64_COUNTING_RUNTIME_TEST_OBJECTS ${UML_ARM64_RUNTIME_TEST_OBJECTS})
list(
    TRANSFORM UML_ARM64_COUNTING_RUNTIME_TEST_OBJECTS
    REPLACE "uml_arm64_aarch32_semantics>" "uml_arm64_aarch32_semantics_exit_counting>"
)

# The instruction corpus is zlib-compressed. Reuse the checked private
# zlib when desktop dependencies are enabled; otherwise import only the
# same pinned archive without broadening production linkage.
if(TARGET UML::ThirdPartyZlib)
    set(_uml_arm64_corpus_zlib UML::ThirdPartyZlib)
else()
    set(_uml_arm64_corpus_zlib_archive "${UML_DEPENDENCY_PREFIX}/lib/libz.a")
    set(_uml_arm64_corpus_zlib_include "${UML_DEPENDENCY_PREFIX}/include")
    if(
        NOT EXISTS "${_uml_arm64_corpus_zlib_archive}"
        OR NOT EXISTS "${_uml_arm64_corpus_zlib_include}/zlib.h"
    )
        message(FATAL_ERROR "the A64 instruction corpus requires the pinned private zlib")
    endif()
    add_library(uml_arm64_corpus_zlib STATIC IMPORTED)
    set_target_properties(
        uml_arm64_corpus_zlib
        PROPERTIES
            IMPORTED_LOCATION "${_uml_arm64_corpus_zlib_archive}"
            INTERFACE_INCLUDE_DIRECTORIES "${_uml_arm64_corpus_zlib_include}"
    )
    set(_uml_arm64_corpus_zlib uml_arm64_corpus_zlib)
endif()

# Focused tests that need engine hooks or host-private entry state run
# their cases through the production gadget and JIT engines with this
# harness.
add_library(
    uml_arm64_engine_test_support
    STATIC
    ${PROJECT_SOURCE_DIR}/tests/unit/arm64/arm64_engine_test_support.cpp
)
target_link_libraries(uml_arm64_engine_test_support PRIVATE UML::Emulator)
target_link_libraries(uml_arm64_engine_test_support PUBLIC UML::BridgeAbi)
target_include_directories(
    uml_arm64_engine_test_support
    PUBLIC ${PROJECT_SOURCE_DIR}/darwin ${PROJECT_SOURCE_DIR}/tests/unit/arm64
)

# The generated A64 instruction corpus runs through the production gadget
# and JIT engines in one process. tests/unit/arm64/corpus/README.md owns
# the pack format and its regeneration.
add_executable(
    uml_arm64_instruction_corpus_tests
    ${PROJECT_SOURCE_DIR}/tests/unit/arm64/instruction_corpus_runner.cpp
)
target_link_libraries(
    uml_arm64_instruction_corpus_tests
    PRIVATE UML::BridgeAbi UML::Emulator ${_uml_arm64_corpus_zlib}
)
target_include_directories(uml_arm64_instruction_corpus_tests PRIVATE ${PROJECT_SOURCE_DIR}/darwin)
add_dependencies(uml_arm64_instruction_corpus_tests uml_arm64_instruction_corpus)
uml_add_unit_test(NAME arm64-instruction-corpus
        COMMAND uml_arm64_instruction_corpus_tests
            ${UML_ARM64_INSTRUCTION_CORPUS}
)
# The same pack translated as for a host with FEAT_AFP and every feature
# implements_afp() needs, which selects the FEAT_AFP twins on any host.
# Without the hardware feature only the cases whose FPCR leaves FIZ, AH
# and NEP clear run, and the twins must match the base entries on them.
uml_add_unit_test(NAME arm64-instruction-corpus-afp-twins
        COMMAND uml_arm64_instruction_corpus_tests
            ${UML_ARM64_INSTRUCTION_CORPUS}
            --assume-host-feature afp --assume-host-feature fp16
            --assume-host-feature fhm --assume-host-feature bf16
            --assume-host-feature frintts --assume-host-feature fcma
            --assume-host-feature jscvt
)

# The diagnostics executor checks that the JIT entered a unit when the
# case's entry word lowers, alongside the corpus outcome checks.
add_executable(
    uml_arm64_instruction_corpus_jit_v2_tests
    ${PROJECT_SOURCE_DIR}/tests/unit/arm64/instruction_corpus_runner.cpp
    ${UML_ARM64_RUNTIME_DIAGNOSTIC_TEST_OBJECTS}
)
target_link_libraries(
    uml_arm64_instruction_corpus_jit_v2_tests
    PRIVATE UML::BridgeAbi UML::GadgetRegionLayout ${_uml_arm64_corpus_zlib}
)
target_include_directories(
    uml_arm64_instruction_corpus_jit_v2_tests
    PRIVATE
        ${PROJECT_SOURCE_DIR}/darwin
        ${PROJECT_SOURCE_DIR}/tests/unit/arm64
        ${PROJECT_SOURCE_DIR}/tests/unit/runtime
)
target_compile_definitions(
    uml_arm64_instruction_corpus_jit_v2_tests
    PRIVATE UML_JIT_RUNTIME_DIAGNOSTICS=1
)
add_dependencies(uml_arm64_instruction_corpus_jit_v2_tests uml_arm64_instruction_corpus)
uml_add_unit_test(NAME arm64-instruction-corpus-jit-v2
        COMMAND uml_arm64_instruction_corpus_jit_v2_tests
            ${UML_ARM64_INSTRUCTION_CORPUS} --engine jit-v2
)
set(_uml_a64_opcode_generator ${PROJECT_SOURCE_DIR}/tools/arm64-tests/opcode-witnesses.py)
set(_uml_a64_opcode_table ${CMAKE_CURRENT_BINARY_DIR}/a64-opcode-witnesses.txt)
add_custom_command(
    OUTPUT ${_uml_a64_opcode_table}
    COMMAND ${Python3_EXECUTABLE} -B ${_uml_a64_opcode_generator} ${_uml_a64_opcode_table}
    DEPENDS
        ${_uml_a64_opcode_generator}
        ${PROJECT_SOURCE_DIR}/tools/arm64-tests/build-unit-corpus.py
        ${PROJECT_SOURCE_DIR}/tests/unit/arm64/a64_instruction_allocations.tsv
        ${PROJECT_SOURCE_DIR}/tests/unit/arm64/a64_instruction_decode_partitions.tsv
    VERBATIM
)
add_custom_target(uml_a64_opcode_witnesses DEPENDS ${_uml_a64_opcode_table})
add_dependencies(uml_arm64_instruction_corpus_jit_v2_tests uml_a64_opcode_witnesses)
uml_add_unit_test(NAME arm64-opcode-outcome-equivalence TIMEOUT 60
        COMMAND uml_arm64_instruction_corpus_jit_v2_tests
            --opcode-table ${_uml_a64_opcode_table}
)
# A reservation on another virtual CPU must send stores through tracked
# units, with the same architectural outcomes.
uml_add_unit_test(NAME arm64-instruction-corpus-jit-v2-tracked
        COMMAND uml_arm64_instruction_corpus_jit_v2_tests
            ${UML_ARM64_INSTRUCTION_CORPUS} --engine jit-v2
            --hold-reservation
)
# Give MOPS copy cases synthetic monitors that collide with their stores
# at the slot's live version. Lane entry must step the slot past them.
# JIT copies must then advance the slot while preserving the stale monitor.
uml_add_unit_test(NAME arm64-instruction-corpus-jit-v2-monitor-in-step
        COMMAND uml_arm64_instruction_corpus_jit_v2_tests
            ${UML_ARM64_INSTRUCTION_CORPUS} --engine jit-v2
            --hold-reservation --monitor-in-step
            --record arm64-base-mops-copy
)

# A store-exclusive may fail without cause (a host interrupt ends the
# monitor the engines use), and a corpus case that discards the status
# runs once; the runner runs it again while the only difference from the
# pack is that its store wrote nothing. This lane makes that happen so the
# tolerance is measured and not left to the load a gate happens to run
# under: the host interrupts the guest's thread throughout, until a store
# has lost its reservation. The JIT's fused pair has no host instructions
# between, so a loss there is too rare for a bounded search.
uml_add_unit_test(NAME arm64-instruction-corpus-exclusive-interrupted
        TIMEOUT 300
        COMMAND uml_arm64_instruction_corpus_tests
            ${UML_ARM64_INSTRUCTION_CORPUS}
            --record arm64-tbi-memory --engine gadgets --interrupt
)
# What the retry must refuse, made on purpose in both lanes: the first
# attempt at each such case ends as a lost reservation, which is run again
# and passes, or as a loss with another register or a byte outside the
# store wrong, a store that wrote other bytes or some of its own, and
# (in every attempt) a store that never writes, which each fail.
uml_add_unit_test(NAME arm64-instruction-corpus-exclusive-injected
        COMMAND uml_arm64_instruction_corpus_tests
            ${UML_ARM64_INSTRUCTION_CORPUS}
            --record arm64-tbi-memory --inject
)

# A virtual CPU with FEAT_SME and without FEAT_SVE executes CNT, INC, DEC,
# RDVL, ADDVL and ADDPL outside streaming mode for a vector length of 16
# bytes, a deliberate departure from the architecture whose results are
# the project's (arm64-sm0-vl), and takes every other SVE word there as
# UNDEFINED (arm64-absent-sve). The records hold an SVL, so they run on
# any host with the SME profile assumed; the engines translate the family
# to plain A64.
uml_add_unit_test(NAME arm64-instruction-corpus-sm0-vl-profile
        COMMAND uml_arm64_instruction_corpus_tests
            ${UML_ARM64_INSTRUCTION_CORPUS}
            --record arm64-sm0-vl --record arm64-absent-sve
            --record arm64-absent-sme
            --assume-host-feature sme --assume-host-feature sme2
            --assume-host-feature sme_f64f64
            --assume-host-feature sme_i16i64 --assume-sme-svl 64
)

uml_add_unit_test(NAME arm64-instruction-corpus-sm0-vl-v2
        COMMAND uml_arm64_instruction_corpus_jit_v2_tests
            ${UML_ARM64_INSTRUCTION_CORPUS} --engine jit-v2
            --record arm64-sm0-vl --record arm64-absent-sve
            --record arm64-absent-sme
            --assume-host-feature sme --assume-host-feature sme2
            --assume-host-feature sme_f64f64
            --assume-host-feature sme_i16i64 --assume-sme-svl 64
)

uml_add_unit_test(NAME arm64-instruction-corpus-sme-native-v2
        COMMAND uml_arm64_instruction_corpus_jit_v2_tests
            ${UML_ARM64_INSTRUCTION_CORPUS} --engine jit-v2
            --record arm64-sme-native
)

# Neither the gadget region nor a JIT translation of the corpus names
# x18, which Darwin clears when it interrupts a thread. The scan
# translates through the JIT's test API.
target_sources(
    uml_arm64_instruction_corpus_tests
    PRIVATE $<TARGET_OBJECTS:uml_arm64_jit_test_support>
)
uml_add_unit_test(NAME arm64-emitted-registers
        COMMAND uml_arm64_instruction_corpus_tests
            ${UML_ARM64_INSTRUCTION_CORPUS}
            --emitted-registers
)

uml_add_arm64_unit_test(engine_test_support NAME arm64-engine-harness NO_OBJECTS)
uml_add_arm64_unit_test(deferred_fp_state NO_OBJECTS)

add_executable(
    uml_tlb_sync_range_tests
    ${PROJECT_SOURCE_DIR}/tests/unit/arm64/tlb_sync_range_tests.cpp
)
target_link_libraries(uml_tlb_sync_range_tests PRIVATE UML::BridgeAbi)
uml_add_unit_test(NAME uml-tlb-sync-ranges COMMAND uml_tlb_sync_range_tests)

uml_add_arm64_unit_test(gadget_tlb_layout WITHOUT_HARNESS NO_OBJECTS)

add_executable(
    uml_cpu_engine_contract_tests
    ${PROJECT_SOURCE_DIR}/tests/unit/arm64/cpu_engine_contract_tests.cpp
)
target_link_libraries(
    uml_cpu_engine_contract_tests
    PRIVATE UML::BridgeAbi UML::Emulator uml_test_allocation_failure
)
target_include_directories(
    uml_cpu_engine_contract_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/darwin ${PROJECT_SOURCE_DIR}/darwin/emulator
)
uml_add_unit_test(NAME cpu-engine-contract COMMAND uml_cpu_engine_contract_tests)

uml_add_arm64_unit_test(pc_alignment_contract WITHOUT_HARNESS NO_OBJECTS LABELS tsan)
target_link_libraries(uml_arm64_pc_alignment_contract_tests PRIVATE UML::Emulator)

uml_add_arm64_unit_test(floating_exception WITHOUT_HARNESS NO_OBJECTS)

uml_add_arm64_unit_test(floating_conversion WITHOUT_HARNESS NO_OBJECTS)

uml_add_arm64_unit_test(floating_trap_control)

uml_add_arm64_unit_test(
    floating_trap_runtime
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_RUNTIME_TEST_OBJECTS}
)
uml_add_arm64_unit_test(
    gadget_terminal_count
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_STATIC_TEST_OBJECTS}
)
target_compile_definitions(
    uml_arm64_gadget_terminal_count_tests
    PRIVATE
        UML_GADGET_CACHE_SLOTS=${UML_GADGET_CACHE_SLOT_COUNT}
        UML_GADGET_RESIDENT_GENERATIONS=${UML_GADGET_RESIDENT_GENERATIONS}
)
# Every memory transfer's fault names its instruction by the position in
# its operand; the executor turns that back into the PC.
uml_add_arm64_unit_test(
    gadget_memory_fault_position
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_STATIC_TEST_OBJECTS}
)
# The SME control core and the generated streaming forms, outside
# streaming mode through injected profiles, and in it on a host with
# FEAT_SME.
uml_add_arm64_unit_test(gadget_sme WITHOUT_HARNESS OBJECTS ${UML_ARM64_STATIC_TEST_OBJECTS})
target_link_libraries(uml_arm64_gadget_sme_tests PRIVATE uml_arm64_streaming_forms)

uml_add_arm64_unit_test(gadget_successor_hoist_structure WITHOUT_HARNESS)
uml_add_arm64_unit_test(
    static_runtime
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_STATIC_TEST_OBJECTS}
    LABELS tsan
)
uml_add_arm64_unit_test(
    static_boundary_state
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_STATIC_TEST_OBJECTS}
)
uml_add_arm64_unit_test(static_translation WITHOUT_HARNESS OBJECTS ${UML_ARM64_STATIC_TEST_OBJECTS})
uml_add_arm64_unit_test(tlb WITHOUT_HARNESS OBJECTS ${UML_ARM64_STATIC_TEST_OBJECTS})

# The executable-memory owner's window near the image.
uml_add_arm64_unit_test(
    jit_memory_window
    NAME arm64-jit-memory-window
    WITHOUT_HARNESS
    OBJECTS $<TARGET_OBJECTS:uml_cpu_executable_memory>
)

# The region an iOS device's debugger prepares, without a debugger: its
# mapping, alias and allocation, and the arena writing through the alias.
uml_add_arm64_unit_test(
    jit_debugger_region
    NAME arm64-jit-debugger-region
    WITHOUT_HARNESS
    OBJECTS
        $<TARGET_OBJECTS:uml_cpu_executable_memory_region_test>
        $<TARGET_OBJECTS:uml_arm64_jit_arena_region_test>
)
# What that region costs the process: its entries in the footprint at
# preparation and while eight executors fill their arenas (the process
# holds the region once), and the kernel that refuses to give the alias's
# entries back, or unwires the pages with them (the region works, is
# wired, charged twice and says so once).
uml_add_arm64_unit_test(
    jit_debugger_footprint
    NAME arm64-jit-debugger-footprint
    WITHOUT_HARNESS
    OBJECTS
        $<TARGET_OBJECTS:uml_cpu_executable_memory_region_test>
        $<TARGET_OBJECTS:uml_arm64_jit_arena_region_test>
)
uml_add_unit_test(NAME arm64-jit-debugger-footprint-refused
        COMMAND uml_arm64_jit_debugger_footprint_tests refused
)
uml_add_unit_test(NAME arm64-jit-debugger-footprint-refused-later
        COMMAND uml_arm64_jit_debugger_footprint_tests refused-later
)
uml_add_unit_test(NAME arm64-jit-debugger-footprint-unwired
        COMMAND uml_arm64_jit_debugger_footprint_tests unwired
)
# Words of pages already given back, rewritten by the v2 backend's links.
uml_add_unit_test(NAME arm64-jit-debugger-footprint-patched
        COMMAND uml_arm64_jit_debugger_footprint_tests patched
)
# The calls that give those pages back: one for each run of pages that
# follow each other.
uml_add_unit_test(NAME arm64-jit-debugger-footprint-patched-shapes
        COMMAND uml_arm64_jit_debugger_footprint_tests patched-shapes
)
# The request to the debugger when none serves it: the breakpoint is
# stepped over, P_TRACED is read right before it, and a trap that is not a
# request goes on.
uml_add_arm64_unit_test(
    jit_debugger_request
    NAME arm64-jit-debugger-request
    WITHOUT_HARNESS
    OBJECTS $<TARGET_OBJECTS:uml_cpu_executable_memory_region_test>
)
# A preparation whose check faults leaves every thread's signal mask as it
# was, and a fault that is not the stub's own (on another thread, or on the
# checking thread before the stub runs) is not the check's. Each runs in
# its own process: a preparation spends the region, and the check's
# handlers stay in until it ends.
uml_add_arm64_unit_test(
    jit_debugger_fault_mask
    NAME arm64-jit-debugger-fault-mask
    WITHOUT_HARNESS
    OBJECTS $<TARGET_OBJECTS:uml_cpu_executable_memory_region_test>
)
uml_add_arm64_unit_test(
    jit_debugger_fault_thread
    NAME arm64-jit-debugger-fault-thread
    WITHOUT_HARNESS
    OBJECTS $<TARGET_OBJECTS:uml_cpu_executable_memory_region_test>
)
uml_add_arm64_unit_test(
    jit_debugger_fault_early
    NAME arm64-jit-debugger-fault-early
    WITHOUT_HARNESS
    OBJECTS $<TARGET_OBJECTS:uml_cpu_executable_memory_region_test>
)
# A measurement build runs code in every page of a prepared region, so a
# debugger that leaves one unprepared fails the preparation. A preparation
# spends the region, so the missed page runs in its own process.
uml_add_arm64_unit_test(
    jit_debugger_every_page
    NAME arm64-jit-debugger-every-page
    WITHOUT_HARNESS
    OBJECTS $<TARGET_OBJECTS:uml_cpu_executable_memory_every_page_test>
)
uml_add_unit_test(NAME arm64-jit-debugger-every-page-missed
        COMMAND uml_arm64_jit_debugger_every_page_tests missed
)
# The size of that region from the JIT cache's geometry, and the
# preparation seam on a host without the route.
uml_add_arm64_unit_test(
    jit_memory_preparation
    NAME arm64-jit-memory-preparation
    WITHOUT_HARNESS
    NO_OBJECTS
)
target_link_libraries(uml_arm64_jit_memory_preparation_tests PRIVATE uml_cpu_jit_component)

# The same preparation seam with the test region owner in place of the
# macOS window, to exercise a size refusal before any debugger is asked.
get_target_property(_jit_region_objects uml_cpu_jit_component INTERFACE_SOURCES)
list(REMOVE_ITEM _jit_region_objects $<TARGET_OBJECTS:uml_cpu_executable_memory>)
uml_add_arm64_unit_test(
    jit_memory_preparation_region
    WITHOUT_HARNESS
    OBJECTS ${_jit_region_objects} $<TARGET_OBJECTS:uml_cpu_executable_memory_region_test>
)
target_link_libraries(
    uml_arm64_jit_memory_preparation_region_tests
    PRIVATE UML::CpuContract UML::MemoryComponent
)
# The pool's executors in a region of exactly the prepared size, for the
# phone's cache budget at each vCPU count and the whole cache at four. A
# region is prepared once in a process, so each pair is a case of its own.
foreach(
    _uml_region_pair
    IN
    ITEMS 160-1 192-2 224-3 256-4 272-4 272-5 272-6 304-7 304-8
)
    string(REPLACE "-" ";" _uml_region_args ${_uml_region_pair})
    uml_add_unit_test(
            NAME arm64-jit-memory-preparation-region-${_uml_region_pair}
            COMMAND uml_arm64_jit_memory_preparation_region_tests
                ${_uml_region_args}
    )
endforeach()

uml_add_arm64_unit_test(jit_cache_geometry WITHOUT_HARNESS NO_OBJECTS LABELS tsan)
target_link_libraries(uml_arm64_jit_cache_geometry_tests PRIVATE uml_cpu_jit_component)

# The measurement build's counters: the line sums the executors that are
# live and the ones that have gone.
uml_add_arm64_unit_test(
    jit_measurement
    WITHOUT_HARNESS
    OBJECTS $<TARGET_OBJECTS:uml_arm64_jit_measurement_probe>
)
target_compile_definitions(uml_arm64_jit_measurement_tests PRIVATE UML_JIT_MEASUREMENT=1)

# The executor's counters, on the measured copies of the JIT and its executor
# (darwin/cpu/CMakeLists.txt) in place of the product's, whatever this build's
# UML_JIT_MEASUREMENT is.
set(_uml_measured_runtime_test_objects ${UML_ARM64_RUNTIME_TEST_OBJECTS})
list(
    TRANSFORM _uml_measured_runtime_test_objects
    REPLACE "uml_arm64_jit(_executor)?>" "uml_arm64_jit_measured\\1>"
)
uml_add_arm64_unit_test(
    jit_measurement_executor
    WITHOUT_HARNESS
    OBJECTS ${_uml_measured_runtime_test_objects}
)
target_compile_definitions(uml_arm64_jit_measurement_executor_tests PRIVATE UML_JIT_MEASUREMENT=1)

uml_add_arm64_unit_test(
    jit_executor_pool
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_RUNTIME_DIAGNOSTIC_TEST_OBJECTS}
    LABELS tsan
)
uml_add_arm64_unit_test(single_step WITHOUT_HARNESS OBJECTS ${UML_ARM64_RUNTIME_TEST_OBJECTS})
uml_add_arm64_unit_test(
    jit_executor_pool_multislot
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_RUNTIME_DIAGNOSTIC_TEST_OBJECTS}
    LABELS tsan
)
foreach(JIT_POOL_TEST IN ITEMS executor_pool executor_pool_multislot)
    target_compile_definitions(
        uml_arm64_jit_${JIT_POOL_TEST}_tests
        PRIVATE UML_JIT_RUNTIME_DIAGNOSTICS=1
    )
endforeach()

# These keep their underscores in the test name: arm64-jit-cache_validation.
foreach(
    JIT_TEST
    IN
    ITEMS
        runtime
        capability
        cache_validation
        barrier_runtime
        illegal_runtime
        publication_gate
        reservation_alias
        exclusive_completion
        exclusive_run_fetch
        exclusive_run_contention
        reservation_life
        v2_fixup
        v2_runtime
        v2_compiler
        v2_plan
        v2_executor
        v2_memory
        v2_fp
        v2_ordered
        v2_system
        v2_exclusive
        v2_links
        v2_indirect
        v2_chain
        v2_superblock
        v2_smc_fuzz
        v2_budget
        v2_density
        v2_fallback
        v2_hint
        v2_exhaustion
        v2_cold
        v2_unfused
        v2_integer
        v2_mops
        v2_tracked
)
    set(_jit_test_objects ${UML_ARM64_RUNTIME_TEST_OBJECTS})
    if(
        JIT_TEST STREQUAL "cache_validation"
        OR JIT_TEST STREQUAL "v2_executor"
        OR JIT_TEST STREQUAL "v2_memory"
        OR JIT_TEST STREQUAL "v2_fp"
        OR JIT_TEST STREQUAL "v2_ordered"
        OR JIT_TEST STREQUAL "v2_system"
        OR JIT_TEST STREQUAL "v2_exclusive"
        OR JIT_TEST STREQUAL "v2_indirect"
        OR JIT_TEST STREQUAL "v2_chain"
        OR JIT_TEST STREQUAL "v2_superblock"
        OR JIT_TEST STREQUAL "v2_smc_fuzz"
        OR JIT_TEST STREQUAL "v2_budget"
        OR JIT_TEST STREQUAL "v2_fallback"
        OR JIT_TEST STREQUAL "v2_hint"
        OR JIT_TEST STREQUAL "v2_exhaustion"
        OR JIT_TEST STREQUAL "v2_cold"
        OR JIT_TEST STREQUAL "v2_unfused"
        OR JIT_TEST STREQUAL "v2_integer"
        OR JIT_TEST STREQUAL "v2_mops"
        OR JIT_TEST STREQUAL "exclusive_run_contention"
    )
        set(_jit_test_objects ${UML_ARM64_RUNTIME_DIAGNOSTIC_TEST_OBJECTS})
    endif()
    uml_add_arm64_unit_test(
        jit_${JIT_TEST}
        NAME arm64-jit-${JIT_TEST}
        WITHOUT_HARNESS
        OBJECTS ${_jit_test_objects}
    )
endforeach()
foreach(
    JIT_DIAGNOSTIC_TEST
    IN
    ITEMS
        cache_validation
        exclusive_run_contention
        v2_executor
        v2_memory
        v2_fp
        v2_ordered
        v2_system
        v2_exclusive
        v2_indirect
        v2_chain
        v2_superblock
        v2_smc_fuzz
        v2_budget
        v2_fallback
        v2_hint
        v2_exhaustion
        v2_cold
        v2_unfused
        v2_integer
        v2_mops
)
    target_compile_definitions(
        uml_arm64_jit_${JIT_DIAGNOSTIC_TEST}_tests
        PRIVATE UML_JIT_RUNTIME_DIAGNOSTICS=1
    )
endforeach()
set_property(TEST arm64-jit-v2_superblock APPEND PROPERTY ENVIRONMENT "UML_V2_ROW_PROGRAMS=400")
# Tiered v2 funding at the admission floor and representative budgets.
foreach(_uml_jit_tier IN ITEMS floor tiny compact phone)
    uml_add_unit_test(NAME arm64-jit-v2_budget-${_uml_jit_tier}
            COMMAND uml_arm64_jit_v2_budget_tests ${_uml_jit_tier}
    )
endforeach()
foreach(BUDGET_TEST IN ITEMS jit_cache_geometry jit_v2_budget jit_memory_preparation)
    target_compile_definitions(
        uml_arm64_${BUDGET_TEST}_tests
        PRIVATE UML_JIT_BUDGET_TEST_HAS_AOT=$<TARGET_EXISTS:uml_arm64_aot_framework>
    )
endforeach()
set_property(TEST arm64-jit-publication_gate APPEND PROPERTY LABELS tsan)

# The C entry points the guest kernel calls live in the guest selector.
uml_add_arm64_unit_test(
    advertised_features
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_RUNTIME_TEST_OBJECTS}
)

uml_add_arm64_unit_test(
    jit_chain_abi_runtime
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_RUNTIME_DIAGNOSTIC_TEST_OBJECTS}
)
target_compile_definitions(
    uml_arm64_jit_chain_abi_runtime_tests
    PRIVATE UML_JIT_RUNTIME_DIAGNOSTICS=1
)
target_sources(
    uml_arm64_jit_chain_abi_runtime_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/tests/unit/arm64/arm64_jit_chain_abi_probe.S
)
uml_add_arm64_unit_test(
    jit_exact_retirement_runtime
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_RUNTIME_TEST_OBJECTS}
)

uml_add_arm64_unit_test(
    jit_fp_link_runtime
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_RUNTIME_TEST_OBJECTS}
)

# Top-byte ignore selects a translation and strips inline (cpu/arm64/jit).
uml_add_arm64_unit_test(
    jit_top_byte_ignore
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_RUNTIME_TEST_OBJECTS}
)

# The arena of the JIT's compilations (cpu/arm64/jit/jit_compile_arena.hpp).
uml_add_arm64_unit_test(jit_compile_arena WITHOUT_HARNESS OBJECTS ${UML_ARM64_RUNTIME_TEST_OBJECTS})
target_link_libraries(uml_arm64_jit_compile_arena_tests PRIVATE uml_test_allocation_failure)

# The JIT's AArch32 support (cpu/arm64/jit/a32).
uml_add_arm64_unit_test(jit_a32_runtime WITHOUT_HARNESS OBJECTS ${UML_ARM64_RUNTIME_TEST_OBJECTS})
uml_add_arm64_unit_test(
    jit_a32_data_processing
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_COUNTING_RUNTIME_TEST_OBJECTS}
)
uml_add_arm64_unit_test(
    jit_a32_memory
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_COUNTING_RUNTIME_TEST_OBJECTS}
)
uml_add_arm64_unit_test(
    jit_a32_exclusive
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_COUNTING_RUNTIME_TEST_OBJECTS}
)
uml_add_arm64_unit_test(
    jit_a32_shared_exits
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_COUNTING_RUNTIME_TEST_OBJECTS}
)
uml_add_arm64_unit_test(
    jit_a32_acquire_release
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_COUNTING_RUNTIME_TEST_OBJECTS}
)
uml_add_arm64_unit_test(jit_a32_encoder WITHOUT_HARNESS NO_OBJECTS)
uml_add_arm64_unit_test(jit_a32_vector_encoder WITHOUT_HARNESS NO_OBJECTS)
uml_add_arm64_unit_test(jit_a32_control WITHOUT_HARNESS OBJECTS ${UML_ARM64_RUNTIME_TEST_OBJECTS})
# The executor's miss, tracked-store, single-step and fetch-fault paths
# in both instruction sets. Its blocks without a saved copy of their words
# need the diagnostics variant's saved-word capacity.
uml_add_arm64_unit_test(
    jit_executor_paths
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_RUNTIME_DIAGNOSTIC_TEST_OBJECTS}
)
target_compile_definitions(uml_arm64_jit_executor_paths_tests PRIVATE UML_JIT_RUNTIME_DIAGNOSTICS=1)
# What the executor does when a table of link records or a code arena is
# full, in each instruction set.
uml_add_arm64_unit_test(
    jit_unlinked_when_full
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_RUNTIME_DIAGNOSTIC_TEST_OBJECTS}
)
target_compile_definitions(
    uml_arm64_jit_unlinked_when_full_tests
    PRIVATE UML_JIT_RUNTIME_DIAGNOSTICS=1
)
# A chain of AArch32 blocks that fills a small code arena, which the
# executor clears and translates again.
uml_add_arm64_unit_test(
    jit_a32_cache_reset
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_RUNTIME_DIAGNOSTIC_TEST_OBJECTS}
)
target_compile_definitions(
    uml_arm64_jit_a32_cache_reset_tests
    PRIVATE UML_JIT_RUNTIME_DIAGNOSTICS=1
)
uml_add_arm64_unit_test(
    jit_a32_vector
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_COUNTING_RUNTIME_TEST_OBJECTS}
)
# The AArch32 instruction corpus (aarch32_corpus/README.md) on the JIT.
uml_add_arm64_unit_test(
    jit_a32_corpus
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_COUNTING_RUNTIME_TEST_OBJECTS}
    ARGS ${UML_ARM64_AARCH32_CORPUS}
)
add_dependencies(uml_arm64_jit_a32_corpus_tests uml_arm64_aarch32_corpus)
uml_add_arm64_unit_test(
    jit_a32_counts
    NAME arm64-jit-a32-counts
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_COUNTING_RUNTIME_TEST_OBJECTS}
    ARGS ${UML_ARM64_AARCH32_CORPUS}
)
target_compile_definitions(
    uml_arm64_jit_a32_counts_tests
    PRIVATE UML_JIT_MEASUREMENT=$<BOOL:${UML_JIT_MEASUREMENT}>
)
add_dependencies(uml_arm64_jit_a32_counts_tests uml_arm64_aarch32_corpus)
# The exclusive records with the host interrupting the guest's thread
# throughout. A store-exclusive may fail without cause (a host interrupt
# ends the monitor the JIT uses) and the corpus's single attempts must
# tolerate it; this lane makes that happen so the tolerance is measured
# and not left to the load a gate happens to run under. The spill suite
# is not in it: the JIT puts a pair on the host monitor only with
# register instructions between, so a store between sends the pair
# through its helper, which lost no reservation in that suite under this
# storm, and the run would only take longer.
uml_add_unit_test(NAME arm64-jit-a32-corpus-interrupted TIMEOUT 1200
        COMMAND uml_arm64_jit_a32_corpus_tests ${UML_ARM64_AARCH32_CORPUS}
            --record exclusive-qemu --passes 3000 --interrupt
)
# The same faults on purpose, as the gadgets' lane has them.
uml_add_unit_test(NAME arm64-jit-a32-corpus-injected
        COMMAND uml_arm64_jit_a32_corpus_tests ${UML_ARM64_AARCH32_CORPUS}
            --inject
)

# The JIT's SME support (cpu/arm64/jit, sme_support).
uml_add_arm64_unit_test(
    jit_sme_mode
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_RUNTIME_DIAGNOSTIC_TEST_OBJECTS}
)
target_compile_definitions(uml_arm64_jit_sme_mode_tests PRIVATE UML_JIT_RUNTIME_DIAGNOSTICS=1)
uml_add_arm64_unit_test(jit_sme_control WITHOUT_HARNESS OBJECTS ${UML_ARM64_RUNTIME_TEST_OBJECTS})
uml_add_arm64_unit_test(jit_sme_register WITHOUT_HARNESS OBJECTS ${UML_ARM64_RUNTIME_TEST_OBJECTS})
uml_add_arm64_unit_test(jit_sme_memory WITHOUT_HARNESS OBJECTS ${UML_ARM64_RUNTIME_TEST_OBJECTS})

uml_add_arm64_unit_test(
    jit_counter_runtime
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_RUNTIME_TEST_OBJECTS}
)

uml_add_arm64_unit_test(
    jit_tlb_miss_preservation
    OBJECTS ${UML_STATIC_RUNTIME_TEST_OBJECTS} $<TARGET_OBJECTS:uml_arm64_execution_helpers>
)

# Every inline TLB probe of both engines hits the entry the C++ fill
# path placed, in each way of its set, and misses another page.
uml_add_arm64_unit_test(tlb_probe_set WITHOUT_HARNESS OBJECTS ${UML_ARM64_RUNTIME_TEST_OBJECTS})

uml_add_arm64_unit_test(jit_sp_memory_run_runtime NO_OBJECTS)

uml_add_arm64_unit_test(jit_gpr_memory_run_runtime NO_OBJECTS)

uml_add_arm64_unit_test(jit_simd_memory_run_runtime NO_OBJECTS)

uml_add_arm64_unit_test(jit_mops_run_runtime NO_OBJECTS)

uml_add_arm64_unit_test(gadget_runtime WITHOUT_HARNESS)

# What the gadget-runtime tests link to drive an executor over a static
# address space. The static MMU and gadget objects precede the runtime's,
# unlike UML_ARM64_STATIC_TEST_OBJECTS.
set(UML_ARM64_GADGET_RUNTIME_TEST_OBJECTS
    $<TARGET_OBJECTS:${_uml_static_mmu}>
    $<TARGET_OBJECTS:uml_arm64_gadgets>
    $<TARGET_OBJECTS:uml_arm64_aarch32_decoder>
    $<TARGET_OBJECTS:uml_arm64_aarch32_semantics>
    $<TARGET_OBJECTS:uml_arm64_execution_helpers>
    ${UML_STATIC_RUNTIME_TEST_OBJECTS}
)
foreach(GADGET_RUNTIME_TEST IN ITEMS cache_validation inline_fallthrough)
    uml_add_arm64_unit_test(
        gadget_${GADGET_RUNTIME_TEST}
        WITHOUT_HARNESS
        OBJECTS ${UML_ARM64_GADGET_RUNTIME_TEST_OBJECTS}
    )
endforeach()
# Whether the component is on, decided once per process: on by default
# for the release its blob was made from, off by the environment, off for
# any other release, and a launch's own word beats the environment.
if(TARGET uml_arm64_aot_framework)
    uml_add_arm64_unit_test(
        aot_selection
        WITHOUT_HARNESS
        OBJECTS ${UML_ARM64_GADGET_RUNTIME_TEST_OBJECTS} $<TARGET_OBJECTS:uml_arm64_gadget_engine>
    )
    target_compile_definitions(
        uml_arm64_aot_selection_tests
        PRIVATE UML_AOT_DIAGNOSTICS=$<BOOL:${UML_AOT_DIAGNOSTICS}>
    )
    # The JIT component alone, with no gadget engine or factory, carries
    # the runtime and the framework (shared CPU code) and makes the choice.
    uml_add_arm64_unit_test(aot_selection_jit_component WITHOUT_HARNESS NO_OBJECTS)
    target_link_libraries(uml_arm64_aot_selection_jit_component_tests PRIVATE uml_cpu_jit_component)
    # The cross-library lookup against the scan it replaces, and the
    # table layout the generated code reads (tools/aot/rewrite.py).
    uml_add_arm64_unit_test(
        aot_cross_table
        WITHOUT_HARNESS
        NO_OBJECTS
        ARGS ${PROJECT_SOURCE_DIR}/tools/aot
    )
    target_link_libraries(uml_arm64_aot_cross_table_tests PRIVATE uml_cpu_jit_component)
    target_compile_definitions(
        uml_arm64_aot_cross_table_tests
        PRIVATE UML_AOT_DIAGNOSTICS=$<BOOL:${UML_AOT_DIAGNOSTICS}>
    )
    # Every I8MM word the blob carries as the host's own, found by its offset
    # in the blob (the sites its manifest lists).
    get_property(_uml_aot_manifest GLOBAL PROPERTY UML_AOT_MANIFEST)
    set(_uml_aot_native_sites_script ${PROJECT_SOURCE_DIR}/tests/support/aot/aot_native_sites.py)
    set(_uml_aot_native_sites ${CMAKE_CURRENT_BINARY_DIR}/aot-native-sites.txt)
    add_custom_command(
        OUTPUT ${_uml_aot_native_sites}
        COMMAND
            ${Python3_EXECUTABLE} -B ${_uml_aot_native_sites_script} sites --manifest
            ${_uml_aot_manifest} --out ${_uml_aot_native_sites}
        DEPENDS ${_uml_aot_native_sites_script} ${_uml_aot_manifest}
        COMMENT "Listing the native I8MM words of the AOT blob"
        VERBATIM
    )
    add_custom_target(uml_aot_native_sites DEPENDS ${_uml_aot_native_sites})
    uml_add_arm64_unit_test(
        aot_native_sites
        WITHOUT_HARNESS
        NO_OBJECTS
        ARGS ${_uml_aot_native_sites}
    )
    target_link_libraries(uml_arm64_aot_native_sites_tests PRIVATE uml_cpu_jit_component)
    add_dependencies(uml_arm64_aot_native_sites_tests uml_aot_native_sites)
endif()
# The differential harness drives the executor with the AOT component on
# and off and reads the diagnostics build's counters. It runs every
# function sample of every rewritten library, so its time grows with the
# set (a loaded host takes several times an idle one's).
if(TARGET uml_arm64_aot_framework AND UML_AOT_DIAGNOSTICS)
    # The engine adapter is in it for the rows that drive the production
    # entry (an interrupt token flipped during a native loop).
    uml_add_arm64_unit_test(
        aot_differential
        WITHOUT_HARNESS
        TIMEOUT 1800
        OBJECTS ${UML_ARM64_GADGET_RUNTIME_TEST_OBJECTS} $<TARGET_OBJECTS:uml_arm64_gadget_engine>
    )
    # The same binary against the JIT executor (`--executor jit`): the
    # fixture library alone, whose rows judge the host (the entry's store
    # publication, a step resolved by the JIT's block, a system call's
    # count, the FPCR read again, the stop and interrupt bounds), then
    # the host's rows and the one with two executors by themselves.
    # The binder's ring of page states and the bytes its tables map (the
    # charge a JIT run's budget pays), at three capacities.
    uml_add_unit_test(NAME arm64-aot-binder-ring
            COMMAND uml_arm64_aot_differential_tests
                --rows binder_page_states,a_ring_that_wraps
    )
    uml_add_unit_test(NAME arm64-aot-differential-jit
            TIMEOUT 1800
            COMMAND uml_arm64_aot_differential_tests
                --executor jit --fixture 1
    )
    uml_add_unit_test(NAME arm64-aot-jit-boundary
            COMMAND uml_arm64_aot_differential_tests --executor jit
                --rows a_system_call_retires,a_step_is_resolved,a_step_that_cannot_be_built,a_step_runs_one_block,an_fpcr_write,an_entry_is_refused,an_aarch32_key,a_pooled_executor,a_guest_in_an_sme_mode,a_stepped_fault_hint,a_series_of_entries,a_late_step
    )
    uml_add_unit_test(NAME arm64-aot-jit-exclusive
            COMMAND uml_arm64_aot_differential_tests --executor jit
                --rows an_unfused_reservation,a_reservation_and_a_long_copy,a_cut_sequence,atomics_are_shared
    )
    uml_add_unit_test(NAME arm64-aot-i8mm
            COMMAND uml_arm64_aot_differential_tests
                --rows i8mm_fixture_is_native,i8mm_runs_without_steps,i8mm_first_entry_of_a_boot_is_made,i8mm_without_the_extension_is_illegal,i8mm_incomplete_trace_is_refused
    )
    uml_add_unit_test(NAME arm64-aot-i8mm-jit
            COMMAND uml_arm64_aot_differential_tests --executor jit
                --rows i8mm_fixture_is_native,i8mm_runs_without_steps,i8mm_first_entry_of_a_boot_is_made,i8mm_without_the_extension_is_illegal,i8mm_incomplete_trace_is_refused
    )
    # The diagnostics runtime's reporter thread, and a process that ends
    # through exit() while it runs.
    uml_add_arm64_unit_test(
        aot_reporter
        WITHOUT_HARNESS
        OBJECTS ${UML_ARM64_GADGET_RUNTIME_TEST_OBJECTS} $<TARGET_OBJECTS:uml_arm64_gadget_engine>
    )
    get_property(_uml_aot_libraries GLOBAL PROPERTY UML_AOT_LIBRARY_FILES)
    get_property(_uml_aot_stack_bytes GLOBAL PROPERTY UML_AOT_KERNEL_STACK_BYTES)
    get_property(_uml_aot_functions GLOBAL PROPERTY UML_AOT_FUNCTIONS)
    get_property(_uml_aot_sites GLOBAL PROPERTY UML_AOT_SITES)
    get_property(_uml_aot_steps GLOBAL PROPERTY UML_AOT_STEPS)
    get_property(_uml_aot_i8mm_sites GLOBAL PROPERTY UML_AOT_I8MM_SITES)
    get_property(_uml_aot_i8mm_excluded GLOBAL PROPERTY UML_AOT_I8MM_EXCLUDED)
    # The JIT host's row that fails every allocation of a call in turn.
    target_link_libraries(uml_arm64_aot_differential_tests PRIVATE uml_test_allocation_failure)
    target_compile_definitions(
        uml_arm64_aot_differential_tests
        PRIVATE
            UML_AOT_DIAGNOSTICS=1
            UML_MEMORY_COUNT_AUDIT=1
            AOT_TEST_KERNEL_STACK_BYTES=${_uml_aot_stack_bytes}
            AOT_TEST_COUNT_RETIRED=$<BOOL:${UML_AOT_COUNT_RETIRED}>
            AOT_TEST_LIBRARIES="${_uml_aot_libraries}"
            AOT_TEST_FUNCTIONS="${_uml_aot_functions}"
            AOT_TEST_SITES="${_uml_aot_sites}"
            AOT_TEST_STEPS="${_uml_aot_steps}"
            AOT_TEST_I8MM_SITES="${_uml_aot_i8mm_sites}"
            AOT_TEST_I8MM_EXCLUDED="${_uml_aot_i8mm_excluded}"
    )
endif()
# The AArch32 gadget tests read the library-exit counters, which only the
# semantic library's counting variant has.
set(UML_ARM64_COUNTING_GADGET_RUNTIME_TEST_OBJECTS ${UML_ARM64_GADGET_RUNTIME_TEST_OBJECTS})
list(
    TRANSFORM UML_ARM64_COUNTING_GADGET_RUNTIME_TEST_OBJECTS
    REPLACE "uml_arm64_aarch32_semantics>" "uml_arm64_aarch32_semantics_exit_counting>"
)
uml_add_arm64_unit_test(
    gadget_a32_control
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_COUNTING_GADGET_RUNTIME_TEST_OBJECTS}
)
# The forms test reads the decoder's stored sample words.
uml_add_arm64_unit_test(
    gadget_a32_forms
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_COUNTING_GADGET_RUNTIME_TEST_OBJECTS}
    ARGS ${CMAKE_CURRENT_SOURCE_DIR}/aarch32_decoder
)
# The engine against the AArch32 corpus, at the level it implements.
uml_add_arm64_unit_test(
    gadget_a32_corpus
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_COUNTING_GADGET_RUNTIME_TEST_OBJECTS}
    ARGS ${UML_ARM64_AARCH32_CORPUS}
)
add_dependencies(uml_arm64_gadget_a32_corpus_tests uml_arm64_aarch32_corpus)
# The exclusive records with the host interrupting the guest's thread
# throughout. A store-exclusive may fail without cause (a host interrupt
# ends the monitor the gadgets use) and the corpus's single attempts must
# tolerate it; this lane makes that happen so the tolerance is measured
# and not left to the load a gate happens to run under. The spill suite
# is in it because its cases store between the pair, and the data a
# retry compares must hold that store. The sequences the gadgets
# translate together run under the same interrupts.
uml_add_unit_test(NAME arm64-gadget-a32-corpus-interrupted
        COMMAND uml_arm64_gadget_a32_corpus_tests ${UML_ARM64_AARCH32_CORPUS}
            --record exclusive-qemu,exclusive-spill-qemu,sequences-qemu
            --passes 200 --interrupt
)
# What the retry must refuse, made on purpose: the first attempt at
# chosen exclusive cases ends as a lost reservation with another
# register or TPIDRURO wrong, as a store that reports success and wrote
# nothing, or as an expected failure with a register wrong, or as a retry
# loop that retires something other than whole passes more, and each must
# fail unretried while a plain loss is retried and passes; a whole pass
# made on every attempt must fail at the attempt bound.
uml_add_unit_test(NAME arm64-gadget-a32-corpus-injected
        COMMAND uml_arm64_gadget_a32_corpus_tests ${UML_ARM64_AARCH32_CORPUS}
            --inject
)
target_compile_definitions(
    uml_arm64_gadget_cache_validation_tests
    PRIVATE UML_GADGET_CACHE_SLOTS=${UML_GADGET_CACHE_SLOT_COUNT}
)
# Executors sharing one address space's translations, from several
# threads at once.
uml_add_arm64_unit_test(
    gadget_shared_bodies
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_GADGET_RUNTIME_TEST_OBJECTS}
    LABELS tsan
)

# A shared address space bounds the freed arena it accumulates by renewal.
# The test links the executor variant that schedules renewals and exposes
# what a space holds, in place of the production one.
set(UML_ARM64_GADGET_STRESS_TEST_OBJECTS ${UML_ARM64_GADGET_RUNTIME_TEST_OBJECTS})
list(
    TRANSFORM UML_ARM64_GADGET_STRESS_TEST_OBJECTS
    REPLACE "uml_arm64_gadget_executor>" "uml_arm64_gadget_sweep_stress_executor>"
)
uml_add_arm64_unit_test(
    gadget_shared_bound
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_GADGET_STRESS_TEST_OBJECTS}
    LABELS tsan
)
target_compile_definitions(uml_arm64_gadget_shared_bound_tests PRIVATE UML_GADGET_SWEEP_STRESS=1)
target_link_libraries(uml_arm64_gadget_shared_bound_tests PRIVATE uml_test_allocation_failure)

uml_add_arm64_unit_test(
    gadget_retirement
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_GADGET_STRESS_TEST_OBJECTS}
    LABELS tsan
    TIMEOUT 60
)
target_compile_definitions(
    uml_arm64_gadget_retirement_tests
    PRIVATE
        UML_GADGET_SWEEP_STRESS=1
        UML_GADGET_RESIDENT_GENERATIONS=${UML_GADGET_RESIDENT_GENERATIONS}
)
uml_add_unit_test(NAME arm64-gadget-retirement-locks
        COMMAND uml_arm64_gadget_retirement_tests locks
        LABELS tsan TIMEOUT 60
)

foreach(SHAPE IN ITEMS overflow sparse duplicate)
    uml_add_unit_test(NAME arm64-gadget-retirement-${SHAPE}
            COMMAND uml_arm64_gadget_retirement_tests ${SHAPE}
            LABELS tsan TIMEOUT 60
    )
endforeach()

# Executors let go of the spaces of generations the MMU destroyed.
uml_add_arm64_unit_test(
    gadget_dead_space
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_GADGET_STRESS_TEST_OBJECTS}
    LABELS tsan
)
target_compile_definitions(uml_arm64_gadget_dead_space_tests PRIVATE UML_GADGET_SWEEP_STRESS=1)
target_link_libraries(uml_arm64_gadget_dead_space_tests PRIVATE uml_test_allocation_failure)

# The process's gadget-cache budget bounds what the executors' address
# spaces keep, from several threads at once.
uml_add_arm64_unit_test(
    gadget_budget
    WITHOUT_HARNESS
    OBJECTS ${UML_ARM64_GADGET_RUNTIME_TEST_OBJECTS}
    LABELS tsan
)
foreach(
    GADGET_RUNTIME_TEST
    IN
    ITEMS cache_validation shared_bodies shared_bound dead_space budget
)
    target_compile_definitions(
        uml_arm64_gadget_${GADGET_RUNTIME_TEST}_tests
        PRIVATE UML_GADGET_RESIDENT_GENERATIONS=${UML_GADGET_RESIDENT_GENERATIONS}
    )
endforeach()

# The body arena on its own, against a model of what it hands out.
uml_add_arm64_unit_test(gadget_body_arena WITHOUT_HARNESS NO_OBJECTS)

uml_add_arm64_unit_test(gadget_hot_path WITHOUT_HARNESS)
uml_add_arm64_unit_test(gadget_packed_immediate WITHOUT_HARNESS)
uml_add_arm64_unit_test(gadget_test_bit_branch WITHOUT_HARNESS)
uml_add_arm64_unit_test(gadget_nzcv_residency WITHOUT_HARNESS)
uml_add_arm64_unit_test(gadget_fp_environment WITHOUT_HARNESS)
uml_add_arm64_unit_test(gadget_afp_twin WITHOUT_HARNESS)

uml_add_arm64_unit_test(
    gadget_dependency
    NAME arm64-gadget-dependencies
    WITHOUT_HARNESS
    SOURCES
        ${CMAKE_CURRENT_SOURCE_DIR}/arm64_gadget_dependency_reference.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/arm64_gadget_dependency_memory_tests.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/arm64_gadget_bitfield_shift_tests.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/arm64_gadget_vector_dependency_tests.cpp
)
target_link_libraries(
    uml_arm64_gadget_dependency_tests
    PRIVATE UML::CpuContract uml_arm64_engine_test_support
)

# The test's exit hold must be registered before any destructor it
# outlasts: keep engine state lazy or in libraries linked after it.
uml_add_arm64_unit_test(gadget_exit WITHOUT_HARNESS)
uml_add_arm64_unit_test(gadget_link NAME arm64-gadget-links WITHOUT_HARNESS)
uml_add_arm64_unit_test(gadget_indirect_link NAME arm64-gadget-indirect-links WITHOUT_HARNESS)
uml_add_arm64_unit_test(gadget_run_head NAME arm64-gadget-run-heads WITHOUT_HARNESS)
uml_add_arm64_unit_test(gadget_prologue_head NAME arm64-gadget-prologue-heads WITHOUT_HARNESS)
uml_add_arm64_unit_test(gadget_move_head NAME arm64-gadget-move-heads WITHOUT_HARNESS)
uml_add_arm64_unit_test(gadget_same_base NAME arm64-gadget-same-base WITHOUT_HARNESS)
# The builder's list of what each instruction writes, against what
# every word of the architecture's decode table that the engine
# accepts changes.
uml_add_arm64_unit_test(
    gadget_same_base_writes
    NAME arm64-gadget-same-base-writes
    WITHOUT_HARNESS
    ARGS ${CMAKE_CURRENT_SOURCE_DIR}/a64_instruction_decode_partitions.tsv
)

add_executable(
    uml_gadget_record_table_tests
    ${PROJECT_SOURCE_DIR}/tests/unit/arm64/gadget_record_table_tests.cpp
)
target_link_libraries(uml_gadget_record_table_tests PRIVATE UML::MemoryHeap)
target_include_directories(uml_gadget_record_table_tests PRIVATE ${PROJECT_SOURCE_DIR}/darwin)
uml_add_unit_test(NAME gadget-record-table
		COMMAND uml_gadget_record_table_tests
)

# The window of address spaces a gadget cache holds, on its own.
add_executable(
    uml_gadget_generation_window_tests
    ${PROJECT_SOURCE_DIR}/tests/unit/arm64/gadget_generation_window_tests.cpp
)
target_include_directories(uml_gadget_generation_window_tests PRIVATE ${PROJECT_SOURCE_DIR}/darwin)
uml_add_unit_test(NAME gadget-generation-window
		COMMAND uml_gadget_generation_window_tests
)

# The process's byte budget for the gadget caches, on its own.
add_executable(
    uml_gadget_cache_budget_tests
    ${PROJECT_SOURCE_DIR}/tests/unit/arm64/gadget_cache_budget_tests.cpp
)
target_include_directories(uml_gadget_cache_budget_tests PRIVATE ${PROJECT_SOURCE_DIR}/darwin)
uml_add_unit_test(NAME gadget-cache-budget
		COMMAND uml_gadget_cache_budget_tests
		LABELS tsan
)

# The limbo a shared address space keeps its unpublished bodies in, on
# its own, with every allocation of a reclaim failed in turn.
add_executable(
    uml_gadget_shared_space_tests
    ${PROJECT_SOURCE_DIR}/tests/unit/arm64/gadget_shared_space_tests.cpp
)
target_include_directories(uml_gadget_shared_space_tests PRIVATE ${PROJECT_SOURCE_DIR}/darwin)
target_link_libraries(uml_gadget_shared_space_tests PRIVATE uml_test_allocation_failure)
uml_add_unit_test(NAME gadget-shared-space
		COMMAND uml_gadget_shared_space_tests
)

# What the gadget caches' census records and writes, on its own: it never
# fails the cache operation it records from, with every allocation it
# makes failed, and leaves the guest's floating-point state as it was.
add_executable(
    uml_gadget_cache_census_tests
    ${PROJECT_SOURCE_DIR}/tests/unit/arm64/gadget_cache_census_tests.cpp
)
target_include_directories(uml_gadget_cache_census_tests PRIVATE ${PROJECT_SOURCE_DIR}/darwin)
target_link_libraries(uml_gadget_cache_census_tests PRIVATE uml_test_allocation_failure)
uml_add_unit_test(NAME gadget-cache-census
		COMMAND uml_gadget_cache_census_tests
)
