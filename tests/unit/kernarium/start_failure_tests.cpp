// SPDX-License-Identifier: GPL-2.0-or-later

#include "KernariumStartFailure.hpp"
#include "require.hpp"

#include <cerrno>
#include <stdexcept>
#include <system_error>

namespace {

using kernarium::startfailure::resultFor;
using uml::android::DataDiskError;
using uml::android::DataDiskFailure;
using uml::android::RootImageError;
using uml::android::SystemImageError;
using uml::testing::require;

/* A result no cause has, so that a cause that fell through shows. */
constexpr int other = -77;

std::system_error hostError(int error)
{
    return std::system_error(error, std::generic_category(), "cannot write");
}

} // namespace

int main()
{
    require(resultFor(DataDiskError(DataDiskFailure::noSpace, "full"), other) ==
                KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_NO_SPACE,
            "a full host was not the no-space result");
    require(resultFor(DataDiskError(DataDiskFailure::unusable, "damaged"),
                      other) ==
                KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_UNUSABLE,
            "a damaged data disk was not the unusable result");
    require(resultFor(RootImageError("no ramdisk"), other) ==
                KERNARIUM_RUNTIME_RESULT_ANDROID_ROOT_IMAGE,
            "a bad root image was not the root image result");
    require(resultFor(SystemImageError("no system disk"), other) ==
                KERNARIUM_RUNTIME_RESULT_SYSTEM_DAMAGED,
            "a damaged release was not the damaged system result");
    /* Writing the data disk at a boot, outside its preparation. */
    for (const int error : {ENOSPC, EDQUOT})
        require(resultFor(hostError(error), other) ==
                    KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_NO_SPACE,
                "a write with no room was not the no-space result");
    require(resultFor(hostError(EIO), other) == other,
            "another host error took a cause's result");
    require(resultFor(std::invalid_argument("bad argument"), other) == other,
            "another refusal took a cause's result");
    require(resultFor(std::runtime_error("no renderer"), other) == other,
            "another failure took a cause's result");
    return 0;
}
