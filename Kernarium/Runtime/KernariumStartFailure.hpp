// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "KernariumRuntime.h"
#include "block/android_boot.hpp"
#include "block/android_data_disk.hpp"

#include <cerrno>
#include <exception>
#include <system_error>

namespace kernarium::startfailure {

/* The result of a run whose Android disks or boot could not be prepared. A
 * cause a person can act on has a result of its own; anything else is `other`. */
[[nodiscard]] inline int resultFor(const std::exception& error, int other) noexcept
{
    if (const auto* disk =
            dynamic_cast<const uml::android::DataDiskError*>(&error))
        return disk->failure() == uml::android::DataDiskFailure::noSpace
            ? KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_NO_SPACE
            : KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_UNUSABLE;
    if (dynamic_cast<const uml::android::RootImageError*>(&error) != nullptr)
        return KERNARIUM_RUNTIME_RESULT_ANDROID_ROOT_IMAGE;
    if (dynamic_cast<const uml::android::SystemImageError*>(&error) != nullptr)
        return KERNARIUM_RUNTIME_RESULT_SYSTEM_DAMAGED;
    /* A write the host had no room for, wherever the disks are touched. */
    if (const auto* system = dynamic_cast<const std::system_error*>(&error);
        system != nullptr &&
        (system->code() == std::errc::no_space_on_device ||
         system->code() == std::error_code(EDQUOT, std::generic_category())))
        return KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_NO_SPACE;
    return other;
}

} // namespace kernarium::startfailure
