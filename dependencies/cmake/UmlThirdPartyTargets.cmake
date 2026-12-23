# SPDX-License-Identifier: GPL-2.0-or-later

include_guard(GLOBAL)

include(UmlAppleSdk)

# _uml_import_static_dependency(<name> <archive> ALIAS <alias>
#     [INCLUDES <dir>...] [DEFINITIONS <definition>...] [LINKS <item>...])
# Imports <archive> as uml_third_party_<name> and names it <alias>.
function(_uml_import_static_dependency name archive)
    set(options)
    set(one_value ALIAS)
    set(multi_value INCLUDES DEFINITIONS LINKS)
    cmake_parse_arguments(ARG "${options}" "${one_value}" "${multi_value}" ${ARGN})

    set(_target "uml_third_party_${name}")
    add_library(${_target} STATIC IMPORTED GLOBAL)
    add_library(${ARG_ALIAS} ALIAS ${_target})
    set_target_properties(${_target} PROPERTIES IMPORTED_LOCATION "${archive}")
    if(ARG_INCLUDES)
        set_target_properties(${_target} PROPERTIES INTERFACE_INCLUDE_DIRECTORIES "${ARG_INCLUDES}")
    endif()
    if(ARG_DEFINITIONS)
        set_target_properties(
            ${_target}
            PROPERTIES INTERFACE_COMPILE_DEFINITIONS "${ARG_DEFINITIONS}"
        )
    endif()
    if(ARG_LINKS)
        set_target_properties(${_target} PROPERTIES INTERFACE_LINK_LIBRARIES "${ARG_LINKS}")
    endif()
endfunction()

# A test archive of FEXCore comes from the pinned replay, as its tree receipt
# says. Returns its symbols.
function(_uml_private_fex_symbols archive output)
    file(
        STRINGS "${PROJECT_SOURCE_DIR}/dependencies/patches/fex/series.tsv"
        _fex_tree_line
        REGEX "^tree	"
    )
    string(REGEX REPLACE "^tree	" "" _fex_tree "${_fex_tree_line}")
    if(NOT EXISTS "${archive}" OR NOT EXISTS "${archive}.tree")
        message(FATAL_ERROR "A test build needs its private FEX archive and tree receipt")
    endif()
    file(READ "${archive}.tree" _fex_variant_tree)
    string(STRIP "${_fex_variant_tree}" _fex_variant_tree)
    execute_process(
        COMMAND nm -g "${archive}"
        RESULT_VARIABLE _fex_variant_status
        OUTPUT_VARIABLE _fex_variant_symbols
    )
    if(NOT _fex_variant_tree STREQUAL _fex_tree OR NOT _fex_variant_status EQUAL 0)
        message(FATAL_ERROR "The private FEX archive must match the pinned replay")
    endif()
    set(${output} "${_fex_variant_symbols}" PARENT_SCOPE)
endfunction()

# _uml_import_fexcore_targets(<lib dir> <include dir>)
# Imports FEXCore and the libraries it is built with, from a prefix that holds
# UML::ThirdPartyCephes128: the macOS prefix, and the iOS device x86 prefix.
# FEXCore's public headers change layout with the definitions below, which the
# prefix compiled it with. The embedder installs FEXCore's executable-memory
# hooks; libJemallocDummy supplies FEXCore's allocator entry points over the C
# library's.
function(_uml_import_fexcore_targets lib include)
    _uml_import_static_dependency(fmt "${lib}/libfmt.a"
        ALIAS UML::ThirdPartyFmt
        INCLUDES "${include}"
    )

    _uml_import_static_dependency(xxhash "${lib}/libxxhash.a"
        ALIAS UML::ThirdPartyXxHash
        INCLUDES "${include}"
    )

    set(_fexcore_archive "${lib}/libFEXCore.a")
    set(_fexcore_support)
    if(UML_X86_CODE_POOL_CHECK)
        set(_fexcore_archive "${UML_X86_TEST_FEX_ARCHIVE}")
        _uml_private_fex_symbols("${_fexcore_archive}" _fex_variant_symbols)
        if(NOT _fex_variant_symbols MATCHES "CodePool9CheckTurn")
            message(FATAL_ERROR "The private FEX archive does not check its code pool")
        endif()
    elseif(UML_X86_TRANSLATED_CODE_MEASUREMENT)
        set(_fexcore_archive "${UML_X86_TEST_FEX_ARCHIVE}")
        set(_fexcore_support uml_x86_translated_code_observer)
        _uml_private_fex_symbols("${_fexcore_archive}" _fex_variant_symbols)
        if(NOT _fex_variant_symbols MATCHES "FEXTranslatedCodePublication")
            message(FATAL_ERROR "The private FEX archive lacks the observer")
        endif()
        if(
            UML_X86_TRANSLATED_CODE_REFERENCE
            AND NOT _fex_variant_symbols MATCHES "FEXTranslatedCodeReferenceResult"
        )
            message(FATAL_ERROR "The private FEX archive lacks the reference compiler")
        elseif(
            NOT UML_X86_TRANSLATED_CODE_REFERENCE
            AND _fex_variant_symbols MATCHES "FEXTranslatedCodeReference"
        )
            message(FATAL_ERROR "A measurement archive cannot contain the reference compiler")
        endif()
    endif()
    _uml_import_static_dependency(fexcore "${_fexcore_archive}"
        ALIAS UML::ThirdPartyFEXCore
        INCLUDES "${include}"
        DEFINITIONS
            ARCHITECTURE_arm64=1
            FEX_DISABLE_TELEMETRY=1
        LINKS
            "${lib}/libFEXCore_Base.a"
            "${lib}/libJemallocDummy.a"
            UML::ThirdPartyFmt
            UML::ThirdPartyXxHash
            UML::ThirdPartyCephes128
            ${_fexcore_support}
    )
endfunction()

function(uml_define_third_party_targets prefix)
    uml_find_sdk_library(_uml_sdk_math m)
    uml_find_sdk_library(_uml_sdk_resolver resolv)
    foreach(_framework IN ITEMS Foundation CoreFoundation AppKit Carbon)
        uml_find_sdk_framework(_uml_sdk_${_framework} ${_framework})
    endforeach()

    set(_include "${prefix}/include")
    set(_lib "${prefix}/lib")

    _uml_import_static_dependency(zlib "${_lib}/libz.a"
        ALIAS UML::ThirdPartyZlib
        INCLUDES "${_include}"
    )

    _uml_import_static_dependency(pcre2 "${_lib}/libpcre2-8.a"
        ALIAS UML::ThirdPartyPcre2
        INCLUDES "${_include}"
        DEFINITIONS PCRE2_STATIC
        LINKS Threads::Threads
    )

    _uml_import_static_dependency(charset "${_lib}/libcharset.a"
        ALIAS UML::ThirdPartyCharset
        INCLUDES "${_include}"
    )

    _uml_import_static_dependency(iconv "${_lib}/libiconv.a"
        ALIAS UML::ThirdPartyIconv
        INCLUDES "${_include}"
        LINKS UML::ThirdPartyCharset
    )

    _uml_import_static_dependency(intl "${_lib}/libintl.a"
        ALIAS UML::ThirdPartyIntl
        INCLUDES "${_include}"
        DEFINITIONS G_INTL_STATIC_COMPILATION
    )

    _uml_import_static_dependency(glib "${_lib}/libglib-2.0.a"
        ALIAS UML::ThirdPartyGlib
        INCLUDES
            "${_include}/glib-2.0"
            "${_lib}/glib-2.0/include"
        LINKS
            UML::ThirdPartyPcre2
            UML::ThirdPartyIntl
            UML::ThirdPartyIconv
            Threads::Threads
            "${_uml_sdk_math}"
            "${_uml_sdk_Foundation}"
            "${_uml_sdk_CoreFoundation}"
            "${_uml_sdk_AppKit}"
            "${_uml_sdk_Carbon}"
    )

    _uml_import_static_dependency(slirp "${_lib}/libslirp.a"
        ALIAS UML::ThirdPartySlirp
        INCLUDES "${_include}/slirp"
        LINKS UML::ThirdPartyGlib "${_uml_sdk_resolver}"
    )

    _uml_import_static_dependency(vnc_server "${_lib}/libvncserver.a"
        ALIAS UML::ThirdPartyVncServer
        INCLUDES "${_include}"
        LINKS UML::ThirdPartyZlib Threads::Threads
    )

    _uml_import_static_dependency(vnc_client "${_lib}/libvncclient.a"
        ALIAS UML::ThirdPartyVncClient
        INCLUDES "${_include}"
        LINKS UML::ThirdPartyZlib Threads::Threads
    )

    _uml_import_static_dependency(softfloat "${_lib}/libsoftfloat_3e.a"
        ALIAS UML::ThirdPartySoftFloat
        INCLUDES "${_include}"
        DEFINITIONS
            FEXCORE_PRESERVE_ALL_ATTR=
            FEXCORE_HAS_PRESERVE_ALL_ATTR=0
            SOFTFLOAT_FAST_INT64=1
    )

    _uml_import_static_dependency(cephes_128bit
        "${_lib}/libcephes_128bit.a"
        ALIAS UML::ThirdPartyCephes128
        INCLUDES "${_include}"
        LINKS UML::ThirdPartySoftFloat
    )

    _uml_import_fexcore_targets("${_lib}" "${_include}")
endfunction()
