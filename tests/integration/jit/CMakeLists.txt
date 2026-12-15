# SPDX-License-Identifier: GPL-2.0-or-later

option(UML_TEST_ARM64_PAUTH "Exercise the arm64 disabled-address-key PAuth profile" OFF)
if(NOT UML_TEST_ARM64_PAUTH)
    return()
endif()

uml_add_freestanding_cxx_payload(
    UML_GUEST_PAUTH_PROBE
    guest-pauth-probe
    pauth_probe.cpp
    COMMENT "Building the freestanding arm64 guest PAuth probe"
    ARCH_OPTIONS -march=armv8-a
    NO_PIC
)

set(_compat_object "${CMAKE_CURRENT_BINARY_DIR}/pauth_compat_probe.o")
set(_compat_probe "${CMAKE_CURRENT_BINARY_DIR}/guest-pauth-compat")
set(_elf32 "${CMAKE_CURRENT_SOURCE_DIR}/../aarch32/make_elf32.py")
add_custom_command(
    OUTPUT "${_compat_probe}"
    COMMAND
        "${CMAKE_CXX_COMPILER}" --target=armv7-unknown-linux-gnueabihf -mfloat-abi=hard -c
        "${CMAKE_CURRENT_SOURCE_DIR}/pauth_compat_probe.S" -o "${_compat_object}"
    COMMAND
        "${Python3_EXECUTABLE}" -I "${_elf32}" --layout 4k "${_compat_object}" "${_compat_probe}"
    COMMAND chmod u+x "${_compat_probe}"
    DEPENDS pauth_compat_probe.S "${_elf32}"
    COMMENT "Building the armhf compat PAuth probe"
    VERBATIM
)
add_custom_target(uml-guest-pauth-compat DEPENDS "${_compat_probe}")
add_dependencies(integration-test-binaries uml-guest-pauth-compat)

foreach(_engine IN ITEMS gadgets jit)
    foreach(_tbi IN ITEMS on off)
        set(_name "guest-pauth-${_engine}")
        if(_tbi STREQUAL "off")
            string(APPEND _name "-no-tbi")
        endif()
        uml_add_guest_integration_test(
            NAME "${_name}"
            SCRIPT run_guest_pauth.py
            ARGS
                --engine
                "${_engine}"
                --expect
                after
                --data-tbi
                "${_tbi}"
                --probe
                "${UML_GUEST_PAUTH_PROBE}"
                --compat
                "${_compat_probe}"
            LABELS guest;pauth;kernel;${_engine}
            TIMEOUT 300
            CPUS 2
        )
    endforeach()
endforeach()
