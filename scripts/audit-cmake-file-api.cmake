# SPDX-License-Identifier: GPL-2.0-or-later

if(NOT DEFINED BUILD_ROOT)
    message(FATAL_ERROR "BUILD_ROOT is required")
endif()
cmake_path(ABSOLUTE_PATH BUILD_ROOT NORMALIZE OUTPUT_VARIABLE BUILD_ROOT)

set(REPLY_ROOT "${BUILD_ROOT}/.cmake/api/v1/reply")
set(ARCHITECTURE_MANIFEST "${BUILD_ROOT}/uml-architecture-targets.tsv")
file(GLOB INDEX_FILES LIST_DIRECTORIES false "${REPLY_ROOT}/index-*.json")
if(NOT INDEX_FILES)
    message(FATAL_ERROR "CMake File API reply is missing below ${REPLY_ROOT}; reconfigure first")
endif()
list(SORT INDEX_FILES)
list(GET INDEX_FILES -1 INDEX_FILE)
file(READ "${INDEX_FILE}" INDEX_JSON)

string(
    JSON CODEMODEL_FILE
    ERROR_VARIABLE CODEMODEL_ERROR
    GET "${INDEX_JSON}"
    reply
    codemodel-v2
    jsonFile
)
if(CODEMODEL_ERROR)
    message(FATAL_ERROR "CMake File API codemodel reply is unavailable: ${CODEMODEL_ERROR}")
endif()
file(READ "${REPLY_ROOT}/${CODEMODEL_FILE}" CODEMODEL_JSON)
string(JSON CONFIGURATION_COUNT LENGTH "${CODEMODEL_JSON}" configurations)
if(CONFIGURATION_COUNT LESS 1)
    message(FATAL_ERROR "CMake File API codemodel has no configurations")
endif()
string(JSON SOURCE_ROOT GET "${CODEMODEL_JSON}" paths source)

string(JSON CACHE_FILE ERROR_VARIABLE CACHE_ERROR GET "${INDEX_JSON}" reply cache-v2 jsonFile)
if(CACHE_ERROR)
    message(
        FATAL_ERROR
        "CMake File API cache reply is unavailable: ${CACHE_ERROR}; "
        "reconfigure first"
    )
endif()
file(READ "${REPLY_ROOT}/${CACHE_FILE}" CACHE_JSON)
# A tree that names no platform is held to the iOS rules.
set(APPLE_PLATFORM "unset")
set(GPU_SOFTWARE_RENDERER_CACHE "")
# A tree that names no slice is held to the arm64 rules.
set(MAINLINE_KERNEL_SLICE "unset")
set(X86_64_JIT_CACHE "")
set(KERNARIUM_RUNTIME_CACHE "")
string(JSON CACHE_ENTRY_COUNT LENGTH "${CACHE_JSON}" entries)
foreach(INDEX RANGE 0 ${CACHE_ENTRY_COUNT})
    if(INDEX EQUAL CACHE_ENTRY_COUNT)
        break()
    endif()
    string(JSON CACHE_ENTRY_NAME GET "${CACHE_JSON}" entries ${INDEX} name)
    if(CACHE_ENTRY_NAME STREQUAL "UML_APPLE_PLATFORM")
        string(JSON APPLE_PLATFORM GET "${CACHE_JSON}" entries ${INDEX} value)
    elseif(CACHE_ENTRY_NAME STREQUAL "UML_GPU_SOFTWARE_RENDERER")
        string(JSON GPU_SOFTWARE_RENDERER_CACHE GET "${CACHE_JSON}" entries ${INDEX} value)
    elseif(CACHE_ENTRY_NAME STREQUAL "UML_MAINLINE_KERNEL_SLICE")
        string(JSON MAINLINE_KERNEL_SLICE GET "${CACHE_JSON}" entries ${INDEX} value)
    elseif(CACHE_ENTRY_NAME STREQUAL "UML_BUILD_X86_64_JIT")
        string(JSON X86_64_JIT_CACHE GET "${CACHE_JSON}" entries ${INDEX} value)
    elseif(CACHE_ENTRY_NAME STREQUAL "UML_BUILD_KERNARIUM_RUNTIME")
        string(JSON KERNARIUM_RUNTIME_CACHE GET "${CACHE_JSON}" entries ${INDEX} value)
    endif()
endforeach()

if(NOT EXISTS "${ARCHITECTURE_MANIFEST}")
    message(FATAL_ERROR "Architecture target manifest is missing: ${ARCHITECTURE_MANIFEST}")
endif()
# uml_write_architecture_manifest() writes one row per target from the
# declarations uml_declare_architecture_target() has validated, so each row's
# layer and engine kind are trusted once it has its five fields.
file(STRINGS "${ARCHITECTURE_MANIFEST}" ARCHITECTURE_ROWS)
set(ARCHITECTURE_TARGETS)
set(ARCHITECTURE_LAYERS)
set(ARCHITECTURE_KINDS)
set(ARCHITECTURE_ENGINE_KINDS)
set(ARCHITECTURE_DECLARED_DEPENDENCIES)
foreach(ROW IN LISTS ARCHITECTURE_ROWS)
    if(ROW MATCHES "^#" OR ROW STREQUAL "")
        continue()
    endif()
    string(REPLACE "\t" ";" FIELDS "${ROW}")
    list(LENGTH FIELDS FIELD_COUNT)
    if(NOT FIELD_COUNT EQUAL 5)
        message(FATAL_ERROR "Malformed architecture manifest row: ${ROW}")
    endif()
    list(
        POP_FRONT FIELDS
        TARGET
        LAYER
        KIND
        ENGINE_KIND
        DEPENDENCIES
    )
    list(APPEND ARCHITECTURE_TARGETS "${TARGET}")
    list(APPEND ARCHITECTURE_LAYERS "${LAYER}")
    list(APPEND ARCHITECTURE_KINDS "${KIND}")
    list(APPEND ARCHITECTURE_ENGINE_KINDS "${ENGINE_KIND}")
    list(APPEND ARCHITECTURE_DECLARED_DEPENDENCIES "${DEPENDENCIES}")
endforeach()

function(uml_architecture_layer TARGET OUTPUT)
    list(FIND ARCHITECTURE_TARGETS "${TARGET}" TARGET_INDEX)
    if(TARGET_INDEX EQUAL -1)
        set(${OUTPUT} "" PARENT_SCOPE)
        return()
    endif()
    list(GET ARCHITECTURE_LAYERS ${TARGET_INDEX} TARGET_LAYER)
    set(${OUTPUT} "${TARGET_LAYER}" PARENT_SCOPE)
endfunction()

# The layer direction of AGENTS.md: the layers each layer may link besides
# itself. API and platform link nothing else.
set(UML_LAYER_EDGES_memory platform)
set(UML_LAYER_EDGES_cpu memory platform)
set(UML_LAYER_EDGES_device memory platform)
set(UML_LAYER_EDGES_runtime cpu memory device platform)
set(UML_LAYER_EDGES_emulator api runtime device)
set(UML_LAYER_EDGES_app api emulator device)

function(uml_architecture_edge_allowed FROM TO OUTPUT)
    # list(FIND), not if(IN_LIST): a script run with cmake -P sets no policy
    # version, so CMP0057 is unset and IN_LIST is not an operator.
    list(FIND UML_LAYER_EDGES_${FROM} "${TO}" EDGE_AT)
    if(FROM STREQUAL TO OR NOT EDGE_AT EQUAL -1)
        set(${OUTPUT} TRUE PARENT_SCOPE)
    else()
        set(${OUTPUT} FALSE PARENT_SCOPE)
    endif()
endfunction()

function(uml_architecture_engine_kind TARGET OUTPUT)
    list(FIND ARCHITECTURE_TARGETS "${TARGET}" ENGINE_INDEX)
    if(NOT ENGINE_INDEX EQUAL -1)
        list(GET ARCHITECTURE_ENGINE_KINDS ${ENGINE_INDEX} ENGINE_KIND)
        # "-" marks a target outside the CPU layer.
        if(NOT ENGINE_KIND STREQUAL "-")
            set(${OUTPUT} "${ENGINE_KIND}" PARENT_SCOPE)
            return()
        endif()
    endif()
    set(${OUTPUT} "" PARENT_SCOPE)
endfunction()

function(uml_architecture_engine_edge_allowed FROM_TARGET TO_TARGET OUTPUT)
    uml_architecture_engine_kind("${FROM_TARGET}" FROM_ENGINE_KIND)
    uml_architecture_engine_kind("${TO_TARGET}" TO_ENGINE_KIND)
    if(NOT FROM_ENGINE_KIND OR NOT TO_ENGINE_KIND OR FROM_ENGINE_KIND STREQUAL "mixed")
        set(${OUTPUT} TRUE PARENT_SCOPE)
        return()
    endif()
    if(FROM_ENGINE_KIND STREQUAL "shared")
        set(ALLOWED_KIND "shared")
    else()
        set(ALLOWED_KIND "^(shared|${FROM_ENGINE_KIND})$")
    endif()
    if(TO_ENGINE_KIND MATCHES "${ALLOWED_KIND}")
        set(${OUTPUT} TRUE PARENT_SCOPE)
    else()
        set(${OUTPUT} FALSE PARENT_SCOPE)
    endif()
endfunction()

string(JSON TARGET_COUNT LENGTH "${CODEMODEL_JSON}" configurations 0 targets)
set(TARGET_IDS)
set(TARGET_NAMES)
set(TARGET_FILES)
foreach(INDEX RANGE 0 ${TARGET_COUNT})
    if(INDEX EQUAL TARGET_COUNT)
        break()
    endif()
    string(
        JSON TARGET_ID
        GET "${CODEMODEL_JSON}"
        configurations
        0
        targets
        ${INDEX}
        id
    )
    string(
        JSON TARGET_NAME
        GET "${CODEMODEL_JSON}"
        configurations
        0
        targets
        ${INDEX}
        name
    )
    string(
        JSON TARGET_FILE
        GET "${CODEMODEL_JSON}"
        configurations
        0
        targets
        ${INDEX}
        jsonFile
    )
    list(APPEND TARGET_IDS "${TARGET_ID}")
    list(APPEND TARGET_NAMES "${TARGET_NAME}")
    list(APPEND TARGET_FILES "${TARGET_FILE}")
endforeach()

# Depth-first search over the declared dependency lists in the global
# properties UML_DECLARED_AUDIT_DEPS_<target>; reaching a target that is still
# active closes a cycle.
function(uml_audit_cycle_visit NODE PATH)
    get_property(STATE GLOBAL PROPERTY "UML_DECLARED_AUDIT_STATE_${NODE}")
    set(NODE_PATH ${PATH} "${NODE}")
    if(STATE STREQUAL "active")
        string(REPLACE ";" " -> " CYCLE_TEXT "${NODE_PATH}")
        message(FATAL_ERROR "Declared architecture target dependency cycle: ${CYCLE_TEXT}")
    endif()
    if(STATE STREQUAL "done")
        return()
    endif()
    set_property(GLOBAL PROPERTY "UML_DECLARED_AUDIT_STATE_${NODE}" active)
    get_property(DEPENDENCIES GLOBAL PROPERTY "UML_DECLARED_AUDIT_DEPS_${NODE}")
    foreach(DEPENDENCY IN LISTS DEPENDENCIES)
        uml_audit_cycle_visit("${DEPENDENCY}" "${NODE_PATH}")
    endforeach()
    set_property(GLOBAL PROPERTY "UML_DECLARED_AUDIT_STATE_${NODE}" done)
endfunction()

# Completeness in the other direction, every Darwin target declared, is
# enforced at configure time by uml_write_architecture_manifest(), which walks
# every configured target of every type.

# Audit every declared first-party edge, including pure interface contracts,
# which CMake's codemodel omits. The manifest is emitted from the configured
# targets' LINK_LIBRARIES properties, not handwritten data.
foreach(
    TARGET_NAME
    TARGET_LAYER
    TARGET_KIND
    DEPENDENCY_TEXT
    IN
    ZIP_LISTS
        ARCHITECTURE_TARGETS
        ARCHITECTURE_LAYERS
        ARCHITECTURE_KINDS
        ARCHITECTURE_DECLARED_DEPENDENCIES
)
    if(TARGET_KIND STREQUAL "codemodel")
        list(FIND TARGET_NAMES "${TARGET_NAME}" TARGET_INDEX)
        if(TARGET_INDEX EQUAL -1)
            message(
                FATAL_ERROR
                "Declared architecture target is absent from the CMake File API: ${TARGET_NAME}"
            )
        endif()
    endif()
    set(DEPENDENCY_NAMES)
    if(NOT DEPENDENCY_TEXT STREQUAL "-")
        string(REPLACE "," ";" DECLARED_DEPENDENCIES "${DEPENDENCY_TEXT}")
        foreach(DEPENDENCY IN LISTS DECLARED_DEPENDENCIES)
            if(NOT DEPENDENCY MATCHES "^link@([A-Za-z0-9_.+-]+)$")
                message(
                    FATAL_ERROR
                    "Malformed architecture dependency for ${TARGET_NAME}: ${DEPENDENCY}"
                )
            endif()
            set(DEPENDENCY_NAME "${CMAKE_MATCH_1}")
            uml_architecture_layer("${DEPENDENCY_NAME}" DEPENDENCY_LAYER)
            uml_architecture_edge_allowed(
                "${TARGET_LAYER}" "${DEPENDENCY_LAYER}" EDGE_ALLOWED
            )
            if(NOT EDGE_ALLOWED)
                message(
                    FATAL_ERROR
                    "Forbidden declared link architecture edge: "
                    "${TARGET_NAME} (${TARGET_LAYER}) -> "
                    "${DEPENDENCY_NAME} (${DEPENDENCY_LAYER})"
                )
            endif()
            list(APPEND DEPENDENCY_NAMES "${DEPENDENCY_NAME}")
        endforeach()
    endif()
    set_property(GLOBAL PROPERTY "UML_DECLARED_AUDIT_DEPS_${TARGET_NAME}" "${DEPENDENCY_NAMES}")
endforeach()

# Search the declared graph for cycles. It carries the interface libraries
# the codemodel omits, and CMake has already refused any other cycle or, for
# static libraries, ordered it into a chain in the codemodel.
foreach(TARGET_NAME IN LISTS ARCHITECTURE_TARGETS)
    uml_audit_cycle_visit("${TARGET_NAME}" "")
endforeach()

# An engine links its own kind or shared code, shared code links only shared
# code, and a neutral interface carrier must not conceal an engine-to-engine
# dependency. Check everything reachable from every declared engine owner,
# direct dependencies included, after the layer and cycle audits have
# established a well-formed graph. File API dependencies provide the same
# protection for concrete configured targets; this traversal additionally
# covers pure interface chains omitted from the codemodel.
function(uml_audit_engine_reachability ROOT NODE PATH)
    get_property(VISITED GLOBAL PROPERTY "UML_ENGINE_REACHABILITY_${ROOT}_${NODE}")
    if(VISITED)
        return()
    endif()
    set_property(GLOBAL PROPERTY "UML_ENGINE_REACHABILITY_${ROOT}_${NODE}" TRUE)

    uml_architecture_engine_kind("${NODE}" NODE_ENGINE_KIND)
    uml_architecture_engine_edge_allowed(
        "${ROOT}" "${NODE}" REACHABILITY_ALLOWED
    )
    if(NODE_ENGINE_KIND AND NOT REACHABILITY_ALLOWED)
        if(PATH)
            set(EDGE_PATH "${PATH};${NODE}")
        else()
            set(EDGE_PATH "${NODE}")
        endif()
        string(REPLACE ";" " -> " EDGE_TEXT "${EDGE_PATH}")
        message(FATAL_ERROR "Forbidden cross-engine transitive dependency edge: ${EDGE_TEXT}")
    endif()

    get_property(DEPENDENCIES GLOBAL PROPERTY "UML_DECLARED_AUDIT_DEPS_${NODE}")
    if(PATH)
        set(NEXT_PATH "${PATH};${NODE}")
    else()
        set(NEXT_PATH "${NODE}")
    endif()
    foreach(DEPENDENCY IN LISTS DEPENDENCIES)
        uml_audit_engine_reachability(
            "${ROOT}" "${DEPENDENCY}" "${NEXT_PATH}"
        )
    endforeach()
endfunction()

foreach(TARGET_NAME IN LISTS ARCHITECTURE_TARGETS)
    uml_architecture_engine_kind("${TARGET_NAME}" TARGET_ENGINE_KIND)
    if(TARGET_ENGINE_KIND)
        uml_audit_engine_reachability(
            "${TARGET_NAME}" "${TARGET_NAME}" ""
        )
    endif()
endforeach()

# The x86-64 JIT embeds FEXCore. It is in two products: a macOS tree, and the
# iOS device runtime of the x86_64 slice. Every other tree - the iOS Simulator
# with any slice, the arm64 Linux and Android runtimes of the iOS device, and a
# tree that names no platform or no slice - has no JIT target, compiles none of
# its sources or the runtime seam, compiles no source that includes the engine,
# does not select it in the cache, compiles with DARWIN_UML_X86_64_JIT at 0
# and links no FEXCore. The source-tree audit lets nothing but the engine and
# the seam include the engine's headers, so these rules keep it out of every
# other iOS product. Within the iOS device tree the JIT has one final target,
# KernariumRuntime.
if(
    APPLE_PLATFORM STREQUAL "macos"
    OR (APPLE_PLATFORM STREQUAL "ios" AND MAINLINE_KERNEL_SLICE STREQUAL "x86_64")
)
    set(X86_64_JIT_SCOPE TRUE)
else()
    set(X86_64_JIT_SCOPE FALSE)
endif()
set(X86_64_JIT_PREFIX
    "x86-64 JIT outside macOS and the iOS device x86_64 runtime, in a UML_APPLE_PLATFORM=${APPLE_PLATFORM} configuration of the ${MAINLINE_KERNEL_SLICE} kernel slice:"
)
if(NOT X86_64_JIT_SCOPE AND X86_64_JIT_CACHE)
    message(FATAL_ERROR "${X86_64_JIT_PREFIX} cache UML_BUILD_X86_64_JIT is ${X86_64_JIT_CACHE}")
endif()
# The x86-64 JIT's definition is 0 outside the JIT products; a bare definition
# means 1, and the generator expression writes 0 or 1.
function(uml_audit_x86_jit_definition PREFIX TARGET_NAME TARGET_JSON)
    string(JSON GROUP_COUNT ERROR_VARIABLE GROUP_ERROR LENGTH "${TARGET_JSON}" compileGroups)
    if(GROUP_ERROR)
        set(GROUP_COUNT 0)
    endif()
    foreach(GROUP_INDEX RANGE 0 ${GROUP_COUNT})
        if(GROUP_INDEX EQUAL GROUP_COUNT)
            break()
        endif()
        string(
            JSON DEFINE_COUNT
            ERROR_VARIABLE DEFINE_ERROR
            LENGTH "${TARGET_JSON}"
            compileGroups
            ${GROUP_INDEX}
            defines
        )
        if(DEFINE_ERROR)
            continue()
        endif()
        foreach(DEFINE_INDEX RANGE 0 ${DEFINE_COUNT})
            if(DEFINE_INDEX EQUAL DEFINE_COUNT)
                break()
            endif()
            string(
                JSON DEFINE
                GET "${TARGET_JSON}"
                compileGroups
                ${GROUP_INDEX}
                defines
                ${DEFINE_INDEX}
                define
            )
            # A bare definition means 1; the generator expression writes 0
            # or 1.
            if(DEFINE MATCHES "^DARWIN_UML_X86_64_JIT(=(.*))?$")
                set(DEFINE_VALUE "${CMAKE_MATCH_2}")
                if(NOT DEFINE_VALUE STREQUAL "0")
                    message(FATAL_ERROR "${PREFIX} ${TARGET_NAME} compiles with ${DEFINE}")
                endif()
            endif()
        endforeach()
    endforeach()
endfunction()

# No link fragment of a target names FEXCore. Only executables and shared
# libraries carry link fragments; a static slice is covered by the source rules
# and the packaged-product check.
function(uml_audit_x86_jit_fexcore_link PREFIX TARGET_NAME TARGET_JSON)
    string(
        JSON FRAGMENT_COUNT
        ERROR_VARIABLE FRAGMENT_ERROR
        LENGTH "${TARGET_JSON}"
        link
        commandFragments
    )
    if(FRAGMENT_ERROR)
        return()
    endif()
    foreach(FRAGMENT_INDEX RANGE 0 ${FRAGMENT_COUNT})
        if(FRAGMENT_INDEX EQUAL FRAGMENT_COUNT)
            break()
        endif()
        string(JSON FRAGMENT GET "${TARGET_JSON}" link commandFragments ${FRAGMENT_INDEX} fragment)
        if(FRAGMENT MATCHES "FEXCore")
            message(FATAL_ERROR "${PREFIX} ${TARGET_NAME} links FEXCore: ${FRAGMENT}")
        endif()
    endforeach()
endfunction()

# What makes a target carry the x86-64 JIT: it compiles with the definition
# on, links FEXCore, or compiles one of the JIT's own sources. OUTPUT is what
# says so, or empty.
function(uml_x86_jit_carrier_reason TARGET_JSON OUTPUT)
    set(${OUTPUT} "" PARENT_SCOPE)
    string(JSON GROUP_COUNT ERROR_VARIABLE GROUP_ERROR LENGTH "${TARGET_JSON}" compileGroups)
    if(GROUP_ERROR)
        set(GROUP_COUNT 0)
    endif()
    foreach(GROUP_INDEX RANGE 0 ${GROUP_COUNT})
        if(GROUP_INDEX EQUAL GROUP_COUNT)
            break()
        endif()
        string(
            JSON DEFINE_COUNT
            ERROR_VARIABLE DEFINE_ERROR
            LENGTH "${TARGET_JSON}"
            compileGroups
            ${GROUP_INDEX}
            defines
        )
        if(DEFINE_ERROR)
            continue()
        endif()
        foreach(DEFINE_INDEX RANGE 0 ${DEFINE_COUNT})
            if(DEFINE_INDEX EQUAL DEFINE_COUNT)
                break()
            endif()
            string(
                JSON DEFINE
                GET "${TARGET_JSON}"
                compileGroups
                ${GROUP_INDEX}
                defines
                ${DEFINE_INDEX}
                define
            )
            if(DEFINE MATCHES "^DARWIN_UML_X86_64_JIT(=(.*))?$")
                if(NOT CMAKE_MATCH_2 STREQUAL "0")
                    set(${OUTPUT} "compiles with ${DEFINE}" PARENT_SCOPE)
                    return()
                endif()
            endif()
        endforeach()
    endforeach()
    string(
        JSON FRAGMENT_COUNT
        ERROR_VARIABLE FRAGMENT_ERROR
        LENGTH "${TARGET_JSON}"
        link
        commandFragments
    )
    if(NOT FRAGMENT_ERROR)
        foreach(FRAGMENT_INDEX RANGE 0 ${FRAGMENT_COUNT})
            if(FRAGMENT_INDEX EQUAL FRAGMENT_COUNT)
                break()
            endif()
            string(
                JSON FRAGMENT
                GET "${TARGET_JSON}"
                link
                commandFragments
                ${FRAGMENT_INDEX}
                fragment
            )
            if(FRAGMENT MATCHES "FEXCore")
                set(${OUTPUT} "links FEXCore: ${FRAGMENT}" PARENT_SCOPE)
                return()
            endif()
        endforeach()
    endif()
    string(JSON SOURCE_COUNT ERROR_VARIABLE SOURCE_ERROR LENGTH "${TARGET_JSON}" sources)
    if(SOURCE_ERROR)
        return()
    endif()
    foreach(SOURCE_INDEX RANGE 0 ${SOURCE_COUNT})
        if(SOURCE_INDEX EQUAL SOURCE_COUNT)
            break()
        endif()
        string(JSON SOURCE_PATH GET "${TARGET_JSON}" sources ${SOURCE_INDEX} path)
        cmake_path(
            ABSOLUTE_PATH SOURCE_PATH
            BASE_DIRECTORY "${SOURCE_ROOT}"
            NORMALIZE
            OUTPUT_VARIABLE SOURCE_FILE
        )
        cmake_path(IS_PREFIX SOURCE_ROOT "${SOURCE_FILE}" NORMALIZE SOURCE_IN_TREE)
        if(SOURCE_IN_TREE)
            file(RELATIVE_PATH SOURCE_PATH "${SOURCE_ROOT}" "${SOURCE_FILE}")
            if(SOURCE_PATH MATCHES "^darwin/(cpu/x86_64/jit/|runtime/x86_jit_runtime\\.cpp$)")
                set(${OUTPUT} "compiles ${SOURCE_PATH}" PARENT_SCOPE)
                return()
            endif()
        endif()
    endforeach()
endfunction()

# The binaries the iOS device x86_64 tree builds besides KernariumRuntime: an
# executable, a shared library or module, and a static framework, whose
# archive is a final binary of its own as the framework it is packaged as.
function(uml_x86_jit_final_target TARGET_JSON OUTPUT)
    string(JSON TARGET_TYPE GET "${TARGET_JSON}" type)
    set(${OUTPUT} FALSE PARENT_SCOPE)
    if(TARGET_TYPE MATCHES "^(EXECUTABLE|SHARED_LIBRARY|MODULE_LIBRARY)$")
        set(${OUTPUT} TRUE PARENT_SCOPE)
        return()
    endif()
    if(NOT TARGET_TYPE STREQUAL "STATIC_LIBRARY")
        return()
    endif()
    string(JSON ARTIFACT_COUNT ERROR_VARIABLE ARTIFACT_ERROR LENGTH "${TARGET_JSON}" artifacts)
    if(ARTIFACT_ERROR)
        return()
    endif()
    foreach(ARTIFACT_INDEX RANGE 0 ${ARTIFACT_COUNT})
        if(ARTIFACT_INDEX EQUAL ARTIFACT_COUNT)
            break()
        endif()
        string(JSON ARTIFACT GET "${TARGET_JSON}" artifacts ${ARTIFACT_INDEX} path)
        if(ARTIFACT MATCHES "\\.framework/")
            set(${OUTPUT} TRUE PARENT_SCOPE)
            return()
        endif()
    endforeach()
endfunction()

# Everything a final target consumes, objects, archives and frameworks it
# links or takes the objects of, through every level of the file API's
# dependencies, carries none of the JIT: a JIT-enabled object library or
# archive that KernariumRuntime shares with a second final target puts the
# JIT in that target too.
function(uml_audit_x86_jit_consumed PREFIX FINAL_NAME FINAL_ID)
    set(PENDING "${FINAL_ID}")
    set(SEEN "${FINAL_ID}")
    list(LENGTH PENDING PENDING_COUNT)
    while(PENDING_COUNT GREATER 0)
        list(POP_FRONT PENDING CURRENT_ID)
        list(FIND TARGET_IDS "${CURRENT_ID}" CURRENT_INDEX)
        if(NOT CURRENT_INDEX EQUAL -1)
            list(GET TARGET_FILES ${CURRENT_INDEX} CURRENT_FILE)
            file(READ "${REPLY_ROOT}/${CURRENT_FILE}" CURRENT_JSON)
            if(NOT CURRENT_ID STREQUAL FINAL_ID)
                uml_x86_jit_carrier_reason("${CURRENT_JSON}" CARRIER_REASON)
                if(CARRIER_REASON)
                    list(GET TARGET_NAMES ${CURRENT_INDEX} CURRENT_NAME)
                    message(
                        FATAL_ERROR
                        "${PREFIX} ${FINAL_NAME} consumes ${CURRENT_NAME}, "
                        "which ${CARRIER_REASON}"
                    )
                endif()
            endif()
            string(
                JSON DEPENDENCY_COUNT
                ERROR_VARIABLE DEPENDENCY_ERROR
                LENGTH "${CURRENT_JSON}"
                dependencies
            )
            if(NOT DEPENDENCY_ERROR)
                foreach(DEPENDENCY_INDEX RANGE 0 ${DEPENDENCY_COUNT})
                    if(DEPENDENCY_INDEX EQUAL DEPENDENCY_COUNT)
                        break()
                    endif()
                    string(
                        JSON DEPENDENCY_ID
                        GET "${CURRENT_JSON}"
                        dependencies
                        ${DEPENDENCY_INDEX}
                        id
                    )
                    list(FIND SEEN "${DEPENDENCY_ID}" DEPENDENCY_SEEN)
                    if(DEPENDENCY_SEEN EQUAL -1)
                        list(APPEND SEEN "${DEPENDENCY_ID}")
                        list(APPEND PENDING "${DEPENDENCY_ID}")
                    endif()
                endforeach()
            endif()
        endif()
        list(LENGTH PENDING PENDING_COUNT)
    endwhile()
endfunction()

# The iOS device x86_64 tree is a JIT product, but a single one: its final
# targets (an executable, a shared library or framework, a module, a static
# framework) other than KernariumRuntime, installed or not, neither link
# FEXCore nor compile with the JIT on, and consume no target that does. The
# targets that feed KernariumRuntime alone (objects, archives, interface
# libraries) are the JIT's own.
function(uml_audit_ios_x86_jit_final_consumers TARGET_NAME TARGET_ID TARGET_JSON)
    uml_x86_jit_final_target("${TARGET_JSON}" TARGET_IS_FINAL)
    if(NOT TARGET_IS_FINAL OR TARGET_NAME STREQUAL "KernariumRuntime")
        return()
    endif()
    set(PREFIX
        "x86-64 JIT in a final target other than KernariumRuntime of the iOS device x86_64 tree:"
    )
    uml_audit_x86_jit_definition("${PREFIX}" "${TARGET_NAME}" "${TARGET_JSON}")
    uml_audit_x86_jit_fexcore_link("${PREFIX}" "${TARGET_NAME}" "${TARGET_JSON}")
    uml_audit_x86_jit_consumed("${PREFIX}" "${TARGET_NAME}" "${TARGET_ID}")
endfunction()

function(uml_audit_x86_jit_scope TARGET_NAME TARGET_JSON)
    set(PREFIX "${X86_64_JIT_PREFIX}")
    if(TARGET_NAME STREQUAL "uml_x86_64_jit")
        message(FATAL_ERROR "${PREFIX} target ${TARGET_NAME}")
    endif()
    uml_audit_x86_jit_definition("${PREFIX}" "${TARGET_NAME}" "${TARGET_JSON}")
    string(JSON SOURCE_COUNT ERROR_VARIABLE SOURCE_ERROR LENGTH "${TARGET_JSON}" sources)
    if(SOURCE_ERROR)
        set(SOURCE_COUNT 0)
    endif()
    foreach(SOURCE_INDEX RANGE 0 ${SOURCE_COUNT})
        if(SOURCE_INDEX EQUAL SOURCE_COUNT)
            break()
        endif()
        string(
            JSON COMPILE_GROUP
            ERROR_VARIABLE COMPILE_GROUP_ERROR
            GET "${TARGET_JSON}"
            sources
            ${SOURCE_INDEX}
            compileGroupIndex
        )
        if(COMPILE_GROUP_ERROR)
            continue()
        endif()
        string(JSON SOURCE_PATH GET "${TARGET_JSON}" sources ${SOURCE_INDEX} path)
        cmake_path(
            ABSOLUTE_PATH SOURCE_PATH
            BASE_DIRECTORY "${SOURCE_ROOT}"
            NORMALIZE
            OUTPUT_VARIABLE SOURCE_FILE
        )
        cmake_path(IS_PREFIX SOURCE_ROOT "${SOURCE_FILE}" NORMALIZE SOURCE_IN_TREE)
        if(SOURCE_IN_TREE)
            file(RELATIVE_PATH SOURCE_PATH "${SOURCE_ROOT}" "${SOURCE_FILE}")
            if(SOURCE_PATH MATCHES "^darwin/(cpu/x86_64/jit/|runtime/x86_jit_runtime\\.cpp$)")
                message(FATAL_ERROR "${PREFIX} ${TARGET_NAME} compiles ${SOURCE_PATH}")
            endif()
        endif()
        if(NOT EXISTS "${SOURCE_FILE}")
            continue()
        endif()
        file(READ "${SOURCE_FILE}" SOURCE_TEXT)
        string(
            REGEX MATCH "(^|\n)[ \t]*#[ \t]*(include|import)[ \t]*[<\"][^>\"\n]*cpu/x86_64/jit/"
            JIT_INCLUDE
            "${SOURCE_TEXT}"
        )
        if(JIT_INCLUDE)
            message(
                FATAL_ERROR
                "${PREFIX} ${TARGET_NAME} compiles ${SOURCE_PATH}, which "
                "includes cpu/x86_64/jit/"
            )
        endif()
    endforeach()
    uml_audit_x86_jit_fexcore_link("${PREFIX}" "${TARGET_NAME}" "${TARGET_JSON}")
endfunction()

# The x86-64 gadget engine and the numeric libraries only it links (SoftFloat
# and FEX's 128-bit functions) are in two products: a macOS tree, and the iOS
# runtime of the x86_64 slice. Every other iOS tree, the arm64 Linux and
# Android runtimes among them, has no engine target, compiles no engine source,
# builds no x86-64 guest (DARWIN_UML_X86_64_GUEST and
# DARWIN_UML_X86_64_USERSPACE_ONLY stay 0) and links neither library.
function(uml_audit_ios_x86_engine_scope TARGET_NAME TARGET_JSON)
    set(PREFIX
        "x86-64 engine in a UML_APPLE_PLATFORM=${APPLE_PLATFORM} configuration of the ${MAINLINE_KERNEL_SLICE} kernel slice:"
    )
    if(TARGET_NAME MATCHES "^uml_x86_64_(target|gadgets)$")
        message(FATAL_ERROR "${PREFIX} target ${TARGET_NAME}")
    endif()
    string(JSON GROUP_COUNT ERROR_VARIABLE GROUP_ERROR LENGTH "${TARGET_JSON}" compileGroups)
    if(GROUP_ERROR)
        set(GROUP_COUNT 0)
    endif()
    foreach(GROUP_INDEX RANGE 0 ${GROUP_COUNT})
        if(GROUP_INDEX EQUAL GROUP_COUNT)
            break()
        endif()
        string(
            JSON DEFINE_COUNT
            ERROR_VARIABLE DEFINE_ERROR
            LENGTH "${TARGET_JSON}"
            compileGroups
            ${GROUP_INDEX}
            defines
        )
        if(DEFINE_ERROR)
            continue()
        endif()
        foreach(DEFINE_INDEX RANGE 0 ${DEFINE_COUNT})
            if(DEFINE_INDEX EQUAL DEFINE_COUNT)
                break()
            endif()
            string(
                JSON DEFINE
                GET "${TARGET_JSON}"
                compileGroups
                ${GROUP_INDEX}
                defines
                ${DEFINE_INDEX}
                define
            )
            # A bare definition means 1; the generator expression writes 0
            # or 1.
            if(DEFINE MATCHES "^DARWIN_UML_X86_64_(GUEST|USERSPACE_ONLY)(=(.*))?$")
                set(DEFINE_VALUE "${CMAKE_MATCH_3}")
                if(NOT DEFINE_VALUE STREQUAL "0")
                    message(FATAL_ERROR "${PREFIX} ${TARGET_NAME} compiles with ${DEFINE}")
                endif()
            endif()
        endforeach()
    endforeach()
    string(JSON SOURCE_COUNT ERROR_VARIABLE SOURCE_ERROR LENGTH "${TARGET_JSON}" sources)
    if(SOURCE_ERROR)
        set(SOURCE_COUNT 0)
    endif()
    foreach(SOURCE_INDEX RANGE 0 ${SOURCE_COUNT})
        if(SOURCE_INDEX EQUAL SOURCE_COUNT)
            break()
        endif()
        string(
            JSON COMPILE_GROUP
            ERROR_VARIABLE COMPILE_GROUP_ERROR
            GET "${TARGET_JSON}"
            sources
            ${SOURCE_INDEX}
            compileGroupIndex
        )
        if(COMPILE_GROUP_ERROR)
            continue()
        endif()
        string(JSON SOURCE_PATH GET "${TARGET_JSON}" sources ${SOURCE_INDEX} path)
        cmake_path(
            ABSOLUTE_PATH SOURCE_PATH
            BASE_DIRECTORY "${SOURCE_ROOT}"
            NORMALIZE
            OUTPUT_VARIABLE SOURCE_FILE
        )
        cmake_path(IS_PREFIX SOURCE_ROOT "${SOURCE_FILE}" NORMALIZE SOURCE_IN_TREE)
        if(SOURCE_IN_TREE)
            file(RELATIVE_PATH SOURCE_PATH "${SOURCE_ROOT}" "${SOURCE_FILE}")
            if(SOURCE_PATH MATCHES "^darwin/cpu/x86_64/")
                message(FATAL_ERROR "${PREFIX} ${TARGET_NAME} compiles ${SOURCE_PATH}")
            endif()
        endif()
    endforeach()
    # Only executables and shared libraries carry link fragments; a static
    # slice is covered by the source rules and the packaged-product check.
    string(
        JSON FRAGMENT_COUNT
        ERROR_VARIABLE FRAGMENT_ERROR
        LENGTH "${TARGET_JSON}"
        link
        commandFragments
    )
    if(FRAGMENT_ERROR)
        return()
    endif()
    foreach(FRAGMENT_INDEX RANGE 0 ${FRAGMENT_COUNT})
        if(FRAGMENT_INDEX EQUAL FRAGMENT_COUNT)
            break()
        endif()
        string(JSON FRAGMENT GET "${TARGET_JSON}" link commandFragments ${FRAGMENT_INDEX} fragment)
        if(FRAGMENT MATCHES "(softfloat_3e|cephes_128bit)")
            message(FATAL_ERROR "${PREFIX} ${TARGET_NAME} links ${FRAGMENT}")
        endif()
    endforeach()
endfunction()

# The iOS runtime of the x86_64 slice is the one consumer of the x86-64 engine's
# archives, and installs none of them: a tree that installs a target would
# hand the engine to an installed consumer as a second public product.
function(uml_audit_ios_x86_runtime_installs TARGET_NAME TARGET_JSON)
    string(JSON INSTALL_PREFIX ERROR_VARIABLE INSTALL_ERROR GET "${TARGET_JSON}" install prefix)
    if(NOT INSTALL_ERROR)
        message(
            FATAL_ERROR
            "x86-64 runtime tree of UML_APPLE_PLATFORM=${APPLE_PLATFORM} "
            "installs target ${TARGET_NAME}"
        )
    endif()
endfunction()

# The software GPU renderer is the iOS Simulator's alone: the Simulator has no
# Metal 4 device for KosmicKrisp, so its product renders on the CPU, and no
# other product may fall back to that. Outside an ios-simulator configuration
# the build may not select it (UML_GPU_SOFTWARE_RENDERER), no target may compile
# with it, and no target may link a library of a software GPU prefix, which is
# the prefix that carries the Simulator's platform contract, or the
# Simulator's Vulkan driver, lavapipe, by any name. The one exception is the
# unit test variant that compiles the device as the Simulator does; only its
# own test may link it.
set(GPU_SOFTWARE_TEST_VARIANT uml_gpu_protocol_device_software_test_variant)
set(GPU_SOFTWARE_TEST_VARIANT_USER uml_gpu_device_software_variant_tests)
set(GPU_SOFTWARE_RENDERER_CONTRACT "share/uml-dependencies/ios-simulator-gpu-software-arm64.tsv")
if(NOT APPLE_PLATFORM STREQUAL "ios-simulator" AND GPU_SOFTWARE_RENDERER_CACHE)
    message(
        FATAL_ERROR
        "Simulator-only software GPU renderer in a "
        "UML_APPLE_PLATFORM=${APPLE_PLATFORM} configuration: cache "
        "UML_GPU_SOFTWARE_RENDERER is ${GPU_SOFTWARE_RENDERER_CACHE}"
    )
endif()
# A driver may forward each word in its own File API fragment. Shell-split
# the original link line once, then keep each linker operand intact.
function(uml_link_names_framework_by_name LINK_LINE NAME RESULT)
    separate_arguments(WORDS UNIX_COMMAND "${LINK_LINE}")
    string(TOLOWER "${NAME}" EXPECTED_NAME)
    set(FORWARD_NEXT FALSE)
    set(EXPECT_FRAMEWORK FALSE)
    set(SKIP_OPERAND FALSE)
    foreach(WORD IN LISTS WORDS)
        string(REPLACE ";" "\\;" ARGUMENTS "${WORD}")
        if(FORWARD_NEXT)
            set(FORWARD_NEXT FALSE)
        elseif(WORD STREQUAL "-Xlinker")
            set(FORWARD_NEXT TRUE)
            continue()
        elseif(WORD STREQUAL "-Xclang-linker")
            # This prefix forwards a driver word, which may itself use -Wl.
            continue()
        elseif(ARGUMENTS MATCHES "^-Wl,(.*)$")
            string(REPLACE "," ";" ARGUMENTS "${CMAKE_MATCH_1}")
        endif()
        foreach(ARGUMENT IN LISTS ARGUMENTS)
            if(EXPECT_FRAMEWORK)
                # ld accepts a framework operand as name[,suffix].
                string(REGEX REPLACE ",.*$" "" FRAMEWORK "${ARGUMENT}")
                string(TOLOWER "${FRAMEWORK}" FRAMEWORK)
                if(FRAMEWORK STREQUAL EXPECTED_NAME)
                    set(${RESULT} TRUE PARENT_SCOPE)
                    return()
                endif()
                set(EXPECT_FRAMEWORK FALSE)
            elseif(SKIP_OPERAND)
                set(SKIP_OPERAND FALSE)
            elseif(
                ARGUMENT
                    MATCHES
                    "^-(weak_|needed_|reexport_|upward_|merge_|delay_|assert_weak_)?framework$"
            )
                set(EXPECT_FRAMEWORK TRUE)
            elseif(
                ARGUMENT
                    MATCHES
                    "^-(rpath|install_name|bundle_loader|force_load|L|F|weak_library|reexport_library)$"
            )
                set(SKIP_OPERAND TRUE)
            endif()
        endforeach()
    endforeach()
    set(${RESULT} FALSE PARENT_SCOPE)
endfunction()

function(uml_audit_simulator_only_software_renderer TARGET_NAME TARGET_JSON)
    set(PREFIX
        "Simulator-only software GPU renderer in a UML_APPLE_PLATFORM=${APPLE_PLATFORM} configuration:"
    )
    string(JSON GROUP_COUNT ERROR_VARIABLE GROUP_ERROR LENGTH "${TARGET_JSON}" compileGroups)
    if(GROUP_ERROR)
        set(GROUP_COUNT 0)
    endif()
    foreach(GROUP_INDEX RANGE 0 ${GROUP_COUNT})
        if(GROUP_INDEX EQUAL GROUP_COUNT)
            break()
        endif()
        string(
            JSON DEFINE_COUNT
            ERROR_VARIABLE DEFINE_ERROR
            LENGTH "${TARGET_JSON}"
            compileGroups
            ${GROUP_INDEX}
            defines
        )
        if(DEFINE_ERROR)
            continue()
        endif()
        foreach(DEFINE_INDEX RANGE 0 ${DEFINE_COUNT})
            if(DEFINE_INDEX EQUAL DEFINE_COUNT)
                break()
            endif()
            string(
                JSON DEFINE
                GET "${TARGET_JSON}"
                compileGroups
                ${GROUP_INDEX}
                defines
                ${DEFINE_INDEX}
                define
            )
            # A bare definition means 1; the generator expression writes 0
            # or 1.
            if(DEFINE MATCHES "^UML_GPU_SOFTWARE_RENDERER(=(.*))?$")
                set(DEFINE_VALUE "${CMAKE_MATCH_2}")
                if(
                    NOT DEFINE_VALUE STREQUAL "0"
                    AND NOT TARGET_NAME STREQUAL GPU_SOFTWARE_TEST_VARIANT
                )
                    message(FATAL_ERROR "${PREFIX} ${TARGET_NAME} compiles with ${DEFINE}")
                endif()
            endif()
        endforeach()
    endforeach()
    string(
        JSON FRAGMENT_COUNT
        ERROR_VARIABLE FRAGMENT_ERROR
        LENGTH "${TARGET_JSON}"
        link
        commandFragments
    )
    if(FRAGMENT_ERROR)
        return()
    endif()
    set(LINK_LINE "")
    foreach(FRAGMENT_INDEX RANGE 0 ${FRAGMENT_COUNT})
        if(FRAGMENT_INDEX EQUAL FRAGMENT_COUNT)
            break()
        endif()
        string(JSON FRAGMENT GET "${TARGET_JSON}" link commandFragments ${FRAGMENT_INDEX} fragment)
        string(APPEND LINK_LINE " ${FRAGMENT}")
        # lavapipe, wherever it comes from: its framework by path or by
        # name, or the driver library itself.
        if(FRAGMENT MATCHES "Lavapipe\\.framework/Lavapipe" OR FRAGMENT MATCHES "libvulkan_lvp")
            message(FATAL_ERROR "${PREFIX} ${TARGET_NAME} links ${FRAGMENT}")
        endif()
        # A prefix library is <prefix>/lib/libX.a or
        # <prefix>/Frameworks/X.framework/X.
        if(FRAGMENT MATCHES "^(.+)/(lib/[^/]+|Frameworks/[^/]+\\.framework/[^/]+)$")
            set(FRAGMENT_PREFIX "${CMAKE_MATCH_1}")
            if(EXISTS "${FRAGMENT_PREFIX}/${GPU_SOFTWARE_RENDERER_CONTRACT}")
                message(FATAL_ERROR "${PREFIX} ${TARGET_NAME} links ${FRAGMENT}")
            endif()
        endif()
    endforeach()
    # A Swift link reply can put each forwarded word in its own fragment.
    uml_link_names_framework_by_name("${LINK_LINE}" Lavapipe LAVAPIPE_BY_NAME)
    if(LAVAPIPE_BY_NAME)
        string(STRIP "${LINK_LINE}" LINK_LINE)
        message(FATAL_ERROR "${PREFIX} ${TARGET_NAME} links ${LINK_LINE}")
    endif()
endfunction()

# The Simulator runtime's Vulkan provider is lavapipe and nothing else. The
# rule is anchored to the product, the KernariumRuntime framework of a
# Simulator configuration that builds it: that target must exist, its link
# must name the Lavapipe framework, and must not name KosmicKrisp.
function(uml_audit_simulator_vulkan_provider)
    set(PREFIX "Simulator Vulkan provider in a UML_APPLE_PLATFORM=${APPLE_PLATFORM} configuration:")
    list(FIND TARGET_NAMES KernariumRuntime RUNTIME_INDEX)
    if(RUNTIME_INDEX EQUAL -1)
        message(FATAL_ERROR "${PREFIX} there is no KernariumRuntime target")
    endif()
    list(GET TARGET_FILES ${RUNTIME_INDEX} RUNTIME_FILE)
    file(READ "${REPLY_ROOT}/${RUNTIME_FILE}" RUNTIME_JSON)
    string(
        JSON FRAGMENT_COUNT
        ERROR_VARIABLE FRAGMENT_ERROR
        LENGTH "${RUNTIME_JSON}"
        link
        commandFragments
    )
    if(FRAGMENT_ERROR)
        set(FRAGMENT_COUNT 0)
    endif()
    set(LINKS_LAVAPIPE FALSE)
    set(LINK_LINE "")
    foreach(FRAGMENT_INDEX RANGE 0 ${FRAGMENT_COUNT})
        if(FRAGMENT_INDEX EQUAL FRAGMENT_COUNT)
            break()
        endif()
        string(JSON FRAGMENT GET "${RUNTIME_JSON}" link commandFragments ${FRAGMENT_INDEX} fragment)
        string(APPEND LINK_LINE " ${FRAGMENT}")
        if(FRAGMENT MATCHES "KosmicKrisp\\.framework")
            message(FATAL_ERROR "${PREFIX} KernariumRuntime links ${FRAGMENT}")
        endif()
        if(FRAGMENT MATCHES "Lavapipe\\.framework/Lavapipe$")
            set(LINKS_LAVAPIPE TRUE)
        endif()
    endforeach()
    uml_link_names_framework_by_name("${LINK_LINE}" KosmicKrisp KOSMICKRISP_BY_NAME)
    if(KOSMICKRISP_BY_NAME)
        string(STRIP "${LINK_LINE}" LINK_LINE)
        message(FATAL_ERROR "${PREFIX} KernariumRuntime links ${LINK_LINE}")
    endif()
    if(NOT LINKS_LAVAPIPE)
        message(
            FATAL_ERROR
            "${PREFIX} KernariumRuntime does not link "
            "Lavapipe.framework/Lavapipe"
        )
    endif()
endfunction()
if(APPLE_PLATFORM STREQUAL "ios-simulator" AND KERNARIUM_RUNTIME_CACHE)
    uml_audit_simulator_vulkan_provider()
endif()

foreach(INDEX RANGE 0 ${TARGET_COUNT})
    if(INDEX EQUAL TARGET_COUNT)
        break()
    endif()
    list(GET TARGET_FILES ${INDEX} TARGET_FILE)
    file(READ "${REPLY_ROOT}/${TARGET_FILE}" TARGET_JSON)
    if(NOT X86_64_JIT_SCOPE)
        list(GET TARGET_NAMES ${INDEX} AUDITED_TARGET_NAME)
        uml_audit_x86_jit_scope("${AUDITED_TARGET_NAME}" "${TARGET_JSON}")
    endif()
    if(APPLE_PLATFORM STREQUAL "ios" AND MAINLINE_KERNEL_SLICE STREQUAL "x86_64")
        list(GET TARGET_NAMES ${INDEX} AUDITED_TARGET_NAME)
        list(GET TARGET_IDS ${INDEX} AUDITED_TARGET_ID)
        uml_audit_ios_x86_jit_final_consumers(
            "${AUDITED_TARGET_NAME}" "${AUDITED_TARGET_ID}" "${TARGET_JSON}"
        )
    endif()
    if(NOT APPLE_PLATFORM STREQUAL "macos" AND NOT MAINLINE_KERNEL_SLICE STREQUAL "x86_64")
        list(GET TARGET_NAMES ${INDEX} AUDITED_TARGET_NAME)
        uml_audit_ios_x86_engine_scope("${AUDITED_TARGET_NAME}" "${TARGET_JSON}")
    endif()
    if(NOT APPLE_PLATFORM STREQUAL "macos" AND MAINLINE_KERNEL_SLICE STREQUAL "x86_64")
        list(GET TARGET_NAMES ${INDEX} AUDITED_TARGET_NAME)
        uml_audit_ios_x86_runtime_installs(
            "${AUDITED_TARGET_NAME}" "${TARGET_JSON}"
        )
    endif()
    if(NOT APPLE_PLATFORM STREQUAL "ios-simulator")
        list(GET TARGET_NAMES ${INDEX} AUDITED_TARGET_NAME)
        uml_audit_simulator_only_software_renderer(
            "${AUDITED_TARGET_NAME}" "${TARGET_JSON}"
        )
    endif()
    string(
        JSON DEPENDENCY_COUNT
        ERROR_VARIABLE DEPENDENCY_ERROR
        LENGTH "${TARGET_JSON}"
        dependencies
    )
    if(NOT DEPENDENCY_ERROR)
        foreach(DEPENDENCY_INDEX RANGE 0 ${DEPENDENCY_COUNT})
            if(DEPENDENCY_INDEX EQUAL DEPENDENCY_COUNT)
                break()
            endif()
            string(JSON DEPENDENCY_ID GET "${TARGET_JSON}" dependencies ${DEPENDENCY_INDEX} id)
            list(FIND TARGET_IDS "${DEPENDENCY_ID}" DEPENDENCY_TARGET_INDEX)
            if(NOT DEPENDENCY_TARGET_INDEX EQUAL -1)
                list(GET TARGET_NAMES ${INDEX} DEPENDENT_TARGET_NAME)
                list(GET TARGET_NAMES ${DEPENDENCY_TARGET_INDEX} DEPENDENCY_TARGET_NAME)
                if(
                    DEPENDENCY_TARGET_NAME STREQUAL GPU_SOFTWARE_TEST_VARIANT
                    AND NOT DEPENDENT_TARGET_NAME STREQUAL GPU_SOFTWARE_TEST_VARIANT_USER
                )
                    message(
                        FATAL_ERROR
                        "Simulator-only software GPU renderer in a "
                        "UML_APPLE_PLATFORM=${APPLE_PLATFORM} configuration: "
                        "${DEPENDENT_TARGET_NAME} depends on "
                        "${DEPENDENCY_TARGET_NAME}"
                    )
                endif()
                uml_architecture_engine_edge_allowed(
                    "${DEPENDENT_TARGET_NAME}" "${DEPENDENCY_TARGET_NAME}"
                    CODEMODEL_ENGINE_EDGE_ALLOWED
                )
                if(NOT CODEMODEL_ENGINE_EDGE_ALLOWED)
                    message(
                        FATAL_ERROR
                        "Forbidden cross-engine configured dependency edge: "
                        "${DEPENDENT_TARGET_NAME} -> ${DEPENDENCY_TARGET_NAME}"
                    )
                endif()
                # File API dependencies include transitive static-link
                # archives. They remain authoritative for engine isolation:
                # interface carriers must not hide a concrete engine
                # dependency. The declared edges above keep the layer
                # direction without mistaking archive propagation for a
                # source-level architecture dependency.
            endif()
        endforeach()
    endif()
endforeach()

list(LENGTH ARCHITECTURE_TARGETS ARCHITECTURE_TARGET_TOTAL)
message(
    STATUS
    "CMake File API architecture audit passed: ${TARGET_COUNT} targets, "
    "${ARCHITECTURE_TARGET_TOTAL} layered targets, no forbidden edges or "
    "cycles, platform ${APPLE_PLATFORM}"
)
