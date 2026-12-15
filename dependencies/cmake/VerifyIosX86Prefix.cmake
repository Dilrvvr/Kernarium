# SPDX-License-Identifier: GPL-2.0-or-later

if(NOT DEFINED PREFIX)
    message(FATAL_ERROR "PREFIX is required for dependency verification")
endif()
if(NOT DEFINED SOURCE_ROOT)
    message(FATAL_ERROR "SOURCE_ROOT is required for dependency verification")
endif()
if(NOT DEFINED PLATFORM)
    set(PLATFORM ios-simulator)
endif()
# Every path below hangs off these, whatever directory the script runs in.
get_filename_component(PREFIX "${PREFIX}" ABSOLUTE)
get_filename_component(SOURCE_ROOT "${SOURCE_ROOT}" ABSOLUTE)
include("${CMAKE_CURRENT_LIST_DIR}/VerifyManifestProduct.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/VerifyPrefix.cmake")

# Both platforms carry the gadget engine's numeric libraries and build from the
# FEX source (manifest product ios-x86). The device alone carries FEXCore and
# what it is built with, and so also consumes fmt, xxHash and unordered_dense
# (product ios-x86-device); a changed pin of one of those leaves a Simulator
# prefix current.
set(_archives libsoftfloat_3e.a libcephes_128bit.a)
set(_licenses fex/LICENSE fex/cephes-LICENSE)
# The headers each platform must install, whatever its receipt binds: the ones
# the engines include, as a guard on the receipt itself.
set(_headers
    include/SoftFloat-3e/opts-GCC.h
    include/SoftFloat-3e/platform.h
    include/SoftFloat-3e/primitiveTypes.h
    include/SoftFloat-3e/softfloat.h
    include/SoftFloat-3e/softfloat_types.h
    include/cephes_128bit.h
)
if(PLATFORM STREQUAL "ios-simulator")
    set(_platform_receipt ios-simulator-x86-arm64.tsv)
    set(_manifest_product ios-x86)
    set(_mach_platform 7)
    set(_with_fexcore FALSE)
elseif(PLATFORM STREQUAL "ios")
    set(_platform_receipt ios-device-x86-arm64.tsv)
    set(_manifest_product ios-x86-device)
    set(_mach_platform 2)
    set(_with_fexcore TRUE)
    list(
        APPEND _archives
        libFEXCore.a
        libFEXCore_Base.a
        libJemallocDummy.a
        libfmt.a
        libxxhash.a
    )
    list(
        APPEND _headers
        include/FEXCore/Core/Context.h
        include/FEXCore/Utils/AllocatorHooks.h
        include/FEXCore/Config/ConfigValues.inl
        include/FEXCore/IR/IRDefines.inc
        include/fmt/format.h
        include/xxhash.h
        include/ankerl/unordered_dense.h
    )
    # FEXCore's emitter source carries the VIXL licence, which must travel
    # with a binary.
    list(APPEND _licenses fex/vixl-LICENSE fmt/LICENSE xxhash/LICENSE unordered-dense/LICENSE)
else()
    message(FATAL_ERROR "Unsupported iOS x86 platform: ${PLATFORM}")
endif()
set(_license_dir share/uml-dependencies/licenses)

set(_required)
foreach(_archive IN LISTS _archives)
    list(APPEND _required "${PREFIX}/lib/${_archive}")
endforeach()
foreach(_header IN LISTS _headers)
    list(APPEND _required "${PREFIX}/${_header}")
endforeach()
foreach(_license IN LISTS _licenses)
    list(APPEND _required "${PREFIX}/${_license_dir}/${_license}")
endforeach()
uml_require_prefix_files(LABEL "iOS x86" FILES ${_required})

# A link anywhere in the prefix could name a payload that is not in it, and a
# directory link hides its files from the listings below.
execute_process(
    COMMAND find "${PREFIX}" -type l -print -quit
    RESULT_VARIABLE _status
    OUTPUT_VARIABLE _link
    OUTPUT_STRIP_TRAILING_WHITESPACE
)
if(NOT _status EQUAL 0 OR _link)
    message(FATAL_ERROR "iOS x86 prefix holds a symbolic link or cannot be searched: ${_link}")
endif()

# The prefix holds its platform's archives and no other payload, so a
# Simulator prefix that carries FEXCore, and a library nothing declares, fail.
file(GLOB _lib_entries RELATIVE "${PREFIX}/lib" "${PREFIX}/lib/*")
set(_expected_entries ${_archives})
list(SORT _lib_entries)
list(SORT _expected_entries)
if(NOT _lib_entries STREQUAL _expected_entries)
    message(FATAL_ERROR "${PREFIX}/lib holds ${_lib_entries}, expected ${_expected_entries}")
endif()
if(NOT _with_fexcore)
    foreach(_fexcore_path IN ITEMS include/FEXCore include/fmt include/ankerl include/xxhash.h)
        if(EXISTS "${PREFIX}/${_fexcore_path}")
            message(
                FATAL_ERROR
                "the iOS Simulator prefix carries FEXCore: "
                "${PREFIX}/${_fexcore_path}"
            )
        endif()
    endforeach()
endif()

uml_verify_dependency_manifest_product(
    SOURCE "${SOURCE_ROOT}/dependencies/manifest.tsv"
    INSTALLED "${PREFIX}/share/uml-dependencies/manifest.tsv"
    PRODUCT ${_manifest_product}
    LABEL "iOS x86"
)
uml_verify_source_trees(
    INSTALLED "${PREFIX}/share/uml-dependencies/source-trees.tsv"
    LABEL "iOS x86"
    SOURCE_ROOT "${SOURCE_ROOT}"
    PRODUCT ${_manifest_product}
)
uml_verify_provenance_copy(
    LABEL "iOS x86"
    SOURCE "${SOURCE_ROOT}/dependencies/platforms/${_platform_receipt}"
    INSTALLED "${PREFIX}/share/uml-dependencies/${_platform_receipt}"
)

# The receipt says the libraries link statically: each is an archive, not a
# dynamic library under an archive's name, which a consumer would load at run
# time through an @rpath dependency.
foreach(_archive IN LISTS _archives)
    file(READ "${PREFIX}/lib/${_archive}" _magic LIMIT 8 HEX)
    if(NOT _magic STREQUAL "213c617263683e0a")
        message(FATAL_ERROR "${PREFIX}/lib/${_archive} is not a static archive")
    endif()
    uml_verify_apple_binary(PATH "${PREFIX}/lib/${_archive}" PLATFORM ${_mach_platform} MINOS 26.0)
endforeach()

# The receipt names symbols each archive must define, so an archive is the
# library its name says: another library under that name fails.
file(STRINGS "${SOURCE_ROOT}/dependencies/platforms/${_platform_receipt}" _receipt_rows)
# list(FIND), not if(IN_LIST): a script run with cmake -P sets no policy
# version, so CMP0057 is unset and IN_LIST is not an operator.
set(_bound_archives "")
foreach(_row IN LISTS _receipt_rows)
    if(NOT _row MATCHES "^defines:([^\t]+)\t([^\t]+)$")
        continue()
    endif()
    set(_archive "${CMAKE_MATCH_1}")
    string(REPLACE "," ";" _sentinels "${CMAKE_MATCH_2}")
    list(FIND _archives "${_archive}" _archive_at)
    if(_archive_at EQUAL -1)
        message(
            FATAL_ERROR
            "${_platform_receipt} binds symbols to ${_archive}, which "
            "${PLATFORM} does not carry"
        )
    endif()
    list(APPEND _bound_archives "${_archive}")
    execute_process(
        COMMAND nm -gU "${PREFIX}/lib/${_archive}"
        RESULT_VARIABLE _status
        OUTPUT_VARIABLE _defined
        ERROR_QUIET
    )
    if(NOT _status EQUAL 0)
        message(FATAL_ERROR "Could not list the symbols ${_archive} defines")
    endif()
    # Every defined line ends "<type> <name>", so a name matches whole.
    string(APPEND _defined "\n")
    foreach(_sentinel IN LISTS _sentinels)
        string(FIND "${_defined}" " ${_sentinel}\n" _defined_at)
        if(_defined_at EQUAL -1)
            message(
                FATAL_ERROR
                "${PREFIX}/lib/${_archive} does not define ${_sentinel}, "
                "which ${_platform_receipt} binds to it"
            )
        endif()
    endforeach()
endforeach()
foreach(_archive IN LISTS _archives)
    list(FIND _bound_archives "${_archive}" _archive_at)
    if(_archive_at EQUAL -1)
        message(FATAL_ERROR "${_platform_receipt} binds no symbols to ${_archive}")
    endif()
endforeach()

# The first-party executable-memory owner is the only code that may write
# executable memory. FEXCore reaches it through its embedder's hooks, so no
# archive of the device prefix may call any of the three entry points that let
# a thread write JIT memory itself.
if(_with_fexcore)
    foreach(_archive IN LISTS _archives)
        execute_process(
            COMMAND nm -u "${PREFIX}/lib/${_archive}"
            RESULT_VARIABLE _status
            OUTPUT_VARIABLE _imports
            ERROR_QUIET
        )
        if(NOT _status EQUAL 0)
            message(FATAL_ERROR "Could not list the symbols ${_archive} imports")
        endif()
        if(_imports MATCHES "_pthread_jit_write_(protect|with_callback|freeze_callbacks)_np")
            message(
                FATAL_ERROR
                "${PREFIX}/lib/${_archive} imports "
                "_pthread_jit_write_${CMAKE_MATCH_1}_np, which writes JIT "
                "memory outside the executable-memory owner"
            )
        endif()
    endforeach()
endif()

# Every installed header and licence is the one the receipt binds by digest:
# the receipt binds no file the prefix lacks, and the prefix holds none the
# receipt does not bind. Headers come from the pinned sources and licences
# from their trees.
set(_bound_headers "")
set(_bound_licenses "")
foreach(_row IN LISTS _receipt_rows)
    if(NOT _row MATCHES "^sha256:([^\t]+)\t([0-9a-f]+)$")
        continue()
    endif()
    set(_path "${CMAKE_MATCH_1}")
    set(_expected "${CMAKE_MATCH_2}")
    if(_path MATCHES "^include/")
        list(APPEND _bound_headers "${_path}")
    elseif(_path MATCHES "^${_license_dir}/")
        string(REGEX REPLACE "^${_license_dir}/" "" _license "${_path}")
        list(APPEND _bound_licenses "${_license}")
    else()
        message(
            FATAL_ERROR
            "${_platform_receipt} binds ${_path}, which is neither a header "
            "nor a licence"
        )
    endif()
    uml_require_prefix_files(LABEL "iOS x86" FILES "${PREFIX}/${_path}")
    file(SHA256 "${PREFIX}/${_path}" _actual)
    if(NOT _actual STREQUAL _expected)
        message(
            FATAL_ERROR
            "${PREFIX}/${_path} has sha256 ${_actual}, not the "
            "${_expected} that ${_platform_receipt} binds"
        )
    endif()
endforeach()
foreach(_header IN LISTS _headers)
    list(FIND _bound_headers "${_header}" _bound_at)
    if(_bound_at EQUAL -1)
        message(FATAL_ERROR "${_platform_receipt} binds no digest for ${_header}")
    endif()
endforeach()
foreach(_license IN LISTS _licenses)
    list(FIND _bound_licenses "${_license}" _bound_at)
    if(_bound_at EQUAL -1)
        message(
            FATAL_ERROR
            "${_platform_receipt} binds no digest for "
            "${_license_dir}/${_license}"
        )
    endif()
endforeach()
file(GLOB_RECURSE _installed_headers RELATIVE "${PREFIX}" "${PREFIX}/include/*")
foreach(_header IN LISTS _installed_headers)
    list(FIND _bound_headers "${_header}" _bound_at)
    if(_bound_at EQUAL -1)
        message(
            FATAL_ERROR
            "${PREFIX}/${_header} is installed, and ${_platform_receipt} "
            "binds no digest for it"
        )
    endif()
endforeach()
file(
    GLOB_RECURSE _installed_licenses
    RELATIVE "${PREFIX}/${_license_dir}"
    "${PREFIX}/${_license_dir}/*"
)
foreach(_license IN LISTS _installed_licenses)
    list(FIND _bound_licenses "${_license}" _bound_at)
    if(_bound_at EQUAL -1)
        message(
            FATAL_ERROR
            "${PREFIX}/${_license_dir}/${_license} is installed, and "
            "${_platform_receipt} binds no digest for it"
        )
    endif()
endforeach()
