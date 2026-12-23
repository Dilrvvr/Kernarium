# SPDX-License-Identifier: GPL-2.0-or-later

# The only owner of executable memory: JIT mappings, the per-thread write
# window, the region a debugger prepares on an iOS device, and
# instruction-cache publication. Its engine kind lets the JIT engines link it
# and keeps the gadget engines and shared CPU code, which stay data-only, from
# doing so.

add_library(uml_cpu_executable_memory OBJECT executable_memory.cpp)
uml_declare_architecture_target(uml_cpu_executable_memory cpu native)
# An iOS device reaches JIT memory through the region a debugger prepares
# (UML_IOS_DEBUGGER_JIT). The macOS x86-64 product writes through its MAP_JIT
# window; UML_X86_JIT_MACOS_REGION has it take the region instead, without a
# debugger, so that a Mac can run the device's route.
if(UML_IOS_DEBUGGER_JIT)
    target_compile_definitions(uml_cpu_executable_memory PRIVATE UML_JIT_MEMORY_REGION_ROUTE=1)
elseif(UML_TARGET_MACOS AND UML_X86_64_JIT_RUNTIME AND UML_X86_JIT_MACOS_REGION)
    target_compile_definitions(
        uml_cpu_executable_memory
        PRIVATE UML_JIT_MEMORY_REGION_ROUTE=1 UML_JIT_MEMORY_REGION_SELF=1
    )
endif()

if(UML_BUILD_UNIT_TESTS)
    # The same source with the region route and without a debugger, so a host
    # test can exercise the region's mapping, its alias and its allocation. It
    # never reaches a product.
    add_library(uml_cpu_executable_memory_region_test OBJECT executable_memory.cpp)
    uml_declare_architecture_target(uml_cpu_executable_memory_region_test
        cpu native
    )
    target_compile_definitions(
        uml_cpu_executable_memory_region_test
        PRIVATE UML_JIT_MEMORY_REGION_ROUTE=1 UML_JIT_MEMORY_REGION_TEST=1
    )

    # The object of a macOS build that takes the route (UML_X86_JIT_MACOS_REGION):
    # the region with no debugger and no test hooks, which the x86-64 JIT's
    # prepared region rows link.
    if(UML_TARGET_MACOS)
        add_library(uml_cpu_executable_memory_self_region OBJECT executable_memory.cpp)
        uml_declare_architecture_target(uml_cpu_executable_memory_self_region
            cpu native
        )
        target_compile_definitions(
            uml_cpu_executable_memory_self_region
            PRIVATE UML_JIT_MEMORY_REGION_ROUTE=1 UML_JIT_MEMORY_REGION_SELF=1
        )
    endif()

    # The same with a measurement build's check of every page.
    add_library(uml_cpu_executable_memory_every_page_test OBJECT executable_memory.cpp)
    uml_declare_architecture_target(uml_cpu_executable_memory_every_page_test
        cpu native
    )
    target_compile_definitions(
        uml_cpu_executable_memory_every_page_test
        PRIVATE UML_JIT_MEMORY_REGION_ROUTE=1 UML_JIT_MEMORY_REGION_TEST=1 UML_JIT_MEASUREMENT=1
    )
endif()
