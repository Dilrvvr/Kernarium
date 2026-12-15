# SPDX-License-Identifier: GPL-2.0-or-later

include_guard(GLOBAL)

# Each case keeps its own translation unit and runs in a separate CTest
# process. Generate the dispatcher from the cases the suite registers.
function(uml_add_unit_dispatcher TARGET)
    set(_source "${CMAKE_CURRENT_BINARY_DIR}/${TARGET}_main.cpp")
    add_executable(${TARGET} "${_source}")
    set_property(TARGET ${TARGET} PROPERTY UML_UNIT_DISPATCHER TRUE)
    file(
        GENERATE OUTPUT "${_source}"
        CONTENT
            "#include <cstdio>
#include <cstdlib>
#include <string_view>

$<TARGET_PROPERTY:${TARGET},UML_DISPATCH_DECLARATIONS>
int main(int argc, char** argv)
{
    if (argc != 2) {
        std::fprintf(stderr,
            \"${TARGET}: expected one selector, got %d (first selector: '%s')\\n\",
            argc - 1, argc > 1 ? argv[1] : \"<none>\");
        return EXIT_FAILURE;
    }
    const std::string_view test = argv[1];
$<TARGET_PROPERTY:${TARGET},UML_DISPATCH_CASES>
    std::fprintf(stderr, \"${TARGET}: unknown selector '%s'\\n\", argv[1]);
    return EXIT_FAILURE;
}
"
    )
endfunction()

function(uml_add_unit_dispatch_case TARGET TEST SOURCE)
    if(NOT ARGC EQUAL 3 OR "${SOURCE}" STREQUAL "")
        message(FATAL_ERROR "${TEST}: a dispatch case requires exactly one source")
    endif()
    if(NOT TARGET "${TARGET}")
        message(FATAL_ERROR "${TEST}: ${TARGET} is not a unit test dispatcher")
    endif()
    get_property(_dispatcher TARGET ${TARGET} PROPERTY UML_UNIT_DISPATCHER)
    if(NOT _dispatcher)
        message(FATAL_ERROR "${TEST}: ${TARGET} is not a unit test dispatcher")
    endif()
    get_property(_dispatch_tests GLOBAL PROPERTY UML_UNIT_DISPATCH_TESTS)
    get_property(_registered_tests GLOBAL PROPERTY UML_REGISTERED_TESTS)
    if("${TEST}" IN_LIST _dispatch_tests OR "${TEST}" IN_LIST _registered_tests)
        message(FATAL_ERROR "${TARGET}: duplicate test name ${TEST}")
    endif()
    string(MAKE_C_IDENTIFIER "uml_test_${TEST}" _entry)
    get_property(_entries TARGET ${TARGET} PROPERTY UML_DISPATCH_ENTRIES)
    if("${_entry}" IN_LIST _entries)
        message(FATAL_ERROR "${TARGET}: duplicate entry identifier ${_entry} for ${TEST}")
    endif()
    get_property(_definitions SOURCE "${SOURCE}" PROPERTY COMPILE_DEFINITIONS)
    foreach(_definition IN LISTS _definitions)
        if(_definition MATCHES "(^|:)main(=|$|>)")
            message(FATAL_ERROR "${TEST}: ${SOURCE} already defines the main macro")
        endif()
    endforeach()

    # Define a source-local main macro for the entire translation unit,
    # including its headers. It also replaces non-entry-point main tokens.
    set_property(SOURCE "${SOURCE}" APPEND PROPERTY COMPILE_DEFINITIONS "main=${_entry}")
    target_sources(${TARGET} PRIVATE "${SOURCE}")
    set_property(GLOBAL APPEND PROPERTY UML_UNIT_DISPATCH_TESTS "${TEST}")
    set_property(TARGET ${TARGET} APPEND PROPERTY UML_DISPATCH_ENTRIES "${_entry}")
    set_property(
        TARGET ${TARGET}
        APPEND_STRING
        PROPERTY UML_DISPATCH_DECLARATIONS "int ${_entry}();\n"
    )
    set_property(
        TARGET ${TARGET}
        APPEND_STRING
        PROPERTY UML_DISPATCH_CASES "    if (test == \"${TEST}\") return ${_entry}();\n"
    )
endfunction()
