# SPDX-License-Identifier: GPL-2.0-or-later
add_library(uml_x86_translated_code_observer STATIC translated_code_store_observer.cpp)
target_include_directories(uml_x86_translated_code_observer PRIVATE ${PROJECT_SOURCE_DIR}/darwin)
target_compile_definitions(
    uml_x86_translated_code_observer
    PRIVATE UML_X86_TRANSLATED_CODE_REFERENCE=$<BOOL:${UML_X86_TRANSLATED_CODE_REFERENCE}>
)
