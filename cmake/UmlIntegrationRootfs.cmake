# SPDX-License-Identifier: GPL-2.0-or-later

# The guest integration rows are written against one image: the unified rootfs
# that tools/rootfs/manifest.json pins and tools/rootfs/provision.py installs as
# rootfs.erofs. A derived image, such as a desktop set-up variant, differs in
# ways a row relies on, so a tree configured with one fails rows for a reason
# that has nothing to do with the change under test.

# uml_check_integration_rootfs(<image> <manifest>)
#
# Stops configuration unless <image> is a regular file of the size <manifest>
# records for the pinned image. The size comes from stat; hashing the multi-
# gigabyte image would be paid on every configure. It cannot tell two images of
# one size apart, which tools/rootfs/verify.py --image does by digest, and the
# message names it.
function(uml_check_integration_rootfs image manifest)
    if(NOT EXISTS "${manifest}")
        message(FATAL_ERROR "The rootfs manifest ${manifest} does not exist")
    endif()
    file(READ "${manifest}" _manifest_text)
    string(JSON _schema ERROR_VARIABLE _error GET "${_manifest_text}" schema_version)
    if(_error OR NOT _schema STREQUAL "4")
        message(
            FATAL_ERROR
            "The rootfs manifest ${manifest} is not a schema 4 manifest "
            "(tools/rootfs/verify.py reads the same one)"
        )
    endif()
    string(JSON _expected_size ERROR_VARIABLE _error GET "${_manifest_text}" size)
    string(JSON _expected_digest ERROR_VARIABLE _digest_error GET "${_manifest_text}" sha256)
    if(
        _error
        OR _digest_error
        OR NOT _expected_size MATCHES "^[0-9]+$"
        OR NOT _expected_digest MATCHES "^[0-9a-f]+$"
    )
        message(
            FATAL_ERROR
            "The rootfs manifest ${manifest} records no integer size and "
            "hexadecimal sha256 for the pinned image"
        )
    endif()

    if(NOT EXISTS "${image}" OR IS_DIRECTORY "${image}")
        message(FATAL_ERROR "UML_INTEGRATION_ROOTFS is not a file: ${image}")
    endif()
    file(SIZE "${image}" _found_size)
    if(NOT _found_size EQUAL _expected_size)
        message(
            FATAL_ERROR
            "UML_INTEGRATION_ROOTFS is not the image the integration rows "
            "expect.\n"
            "  expected: ${_expected_size} bytes, sha256 ${_expected_digest}\n"
            "            (the rootfs.erofs that ${manifest} pins)\n"
            "  found:    ${_found_size} bytes, ${image}\n"
            "Set UML_INTEGRATION_ROOTFS to the pinned image, which "
            "tools/rootfs/provision.py installs as rootfs.erofs in the source "
            "directory, and configure again; tools/rootfs/verify.py --image "
            "<path> authenticates an image by digest."
        )
    endif()
endfunction()
