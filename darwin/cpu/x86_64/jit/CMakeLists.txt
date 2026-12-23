# SPDX-License-Identifier: GPL-2.0-or-later

# The x86-64 JIT: FEXCore embedded behind the static MMU. The macOS prefix and
# the iOS device prefix carry FEXCore, so only a configuration that builds the
# x86-64 guest and has one may create this target (UML_BUILD_X86_64_JIT). Its
# engine kind lets it link the shared x86 target and the executable-memory
# owner, never the gadget engine.
add_library(
    uml_x86_64_jit
    OBJECT
    code_memory.cpp
    fex_engine.cpp
    jit_cache_geometry.cpp
    jit_memory_preparation.cpp
    translated_code_files.cpp
    translated_code_store.cpp
)
uml_declare_architecture_target(uml_x86_64_jit cpu native)
target_link_libraries(
    uml_x86_64_jit
    PUBLIC uml_x86_64_target
    PRIVATE UML::CpuContract uml_cpu_executable_memory UML::PublishedFigures UML::ThirdPartyFEXCore
)
target_include_directories(uml_x86_64_jit PUBLIC ${PROJECT_SOURCE_DIR}/darwin)
# The macOS x86-64 product runs the JIT with an iOS device's sizes and rules
# on either route to its memory (jit_cache_geometry.cpp).
if(UML_TARGET_MACOS AND UML_X86_64_JIT_RUNTIME)
    target_compile_definitions(uml_x86_64_jit PRIVATE UML_X86_JIT_DEVICE_SIZES=1)
endif()
if(UML_X86_TRANSLATED_CODE_MEASUREMENT)
    # Compose the test declarations into the measurement compilation only.
    set_property(
        SOURCE fex_engine.cpp jit_cache_geometry.cpp
        APPEND
        PROPERTY
            COMPILE_OPTIONS
                -include
                "${PROJECT_SOURCE_DIR}/tests/support/x86_64/translated_code_store_observer.hpp"
    )
    target_compile_definitions(
        uml_x86_64_jit
        PRIVATE
            UML_X86_TRANSLATED_CODE_MEASUREMENT=1
            UML_X86_TRANSLATED_CODE_REFERENCE=$<BOOL:${UML_X86_TRANSLATED_CODE_REFERENCE}>
    )
endif()
