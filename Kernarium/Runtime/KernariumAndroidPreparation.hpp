// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/* What an Android run does with its disks and its camera budget before any
 * guest starts, and the result it returns where that cannot be done. Apple
 * frameworks have no part in it, so the host unit tests run it on a release
 * of their own. */

#include "KernariumAndroidRoot.hpp"
#include "KernariumIdentity.hpp"
#include "KernariumRuntime.h"
#include "KernariumStartFailure.hpp"
#include "block/android_boot.hpp"
#include "block/android_identity.hpp"
#include "platform/gpu_budget.hpp"
#include "uml/emulator.h"

#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <optional>

namespace kernarium::androidprep {

/* What the cameras' reserve of `reserved` bytes makes of a run: the result of
 * one that cannot be given a GPU pool, or 0. */
[[nodiscard]] inline int cameraRefusal(
    const uml::platform::GpuBudget& budget, std::uint64_t reserved) noexcept {
    return uml::platform::gpu_pool_exhausted(budget, reserved)
        ? KERNARIUM_RUNTIME_RESULT_ANDROID_CAMERA_GPU_MEMORY
        : 0;
}

/* Prepares the data disk `boot` names and the installation's identity, then
 * opens the release's disks, into `identity`, `storage`, `root` and
 * `safeMode`. `boot` names a release and a data disk, and `stated` is the
 * identity it states. Returns 0, or what the run returns, having said why. */
[[nodiscard]] inline int prepare(const kernarium_runtime_boot& boot,
    const kernarium::identity::Request& stated, uml::android::InstallationIdentity& identity,
    std::optional<uml::android::Storage>& storage, uml::android::RootMode& root, bool& safeMode) {
    try {
        const std::filesystem::path release = boot.android_release_path;
        const std::filesystem::path dataDisk = boot.android_data_disk_path;
        /* Locked from the data disk's preparation to the identity's
         * resolution: a start that creates the disk and a start that finds it
         * are not interleaved. The identity comes from the file beside the
         * data disk unless the request states values, and a data disk this
         * start made is a new installation. The host's own messages never
         * carry the values. */
        const auto prepared = uml::android::prepareInstallation(
            uml::android::readReleaseLayout(release), dataDisk, boot.android_data_gib,
            kernarium::identity::identityRequest(stated, dataDisk,
                {release / uml::android::releaseSystemDisk,
                    release / uml::android::releaseRootBootImage}));
        const auto& resolved = prepared.identity;
        if (prepared.disk.change != uml::android::DataDiskChange::none)
            std::printf("Kernarium: %s the data disk, %u GiB\n",
                prepared.disk.change == uml::android::DataDiskChange::created ? "created" : "grew",
                prepared.disk.capacityGiB);
        switch (resolved.outcome) {
        case uml::android::IdentityOutcome::created:
            std::puts("Kernarium: made the installation's identity");
            break;
        case uml::android::IdentityOutcome::replaced:
            std::puts("Kernarium: replaced an identity file that was not valid");
            break;
        case uml::android::IdentityOutcome::unsaved:
            std::puts("Kernarium: the identity file cannot be kept; this start uses "
                      "values it will not keep");
            break;
        case uml::android::IdentityOutcome::fixed:
        case uml::android::IdentityOutcome::stated:
        case uml::android::IdentityOutcome::kept:
            break;
        }
        identity = kernarium::identity::guestIdentity(resolved);
        storage.emplace(release, dataDisk);
        /* The root ramdisk is the release's own file; a release that has none
         * cannot be asked for root. */
        root = kernarium::androidroot::rootMode(boot);
        safeMode = kernarium::androidroot::safeMode(boot);
        if (root == uml::android::RootMode::on) {
            if (!storage->carriesRoot()) {
                std::fputs("Kernarium: this Android release carries no root boot "
                           "image\n",
                    stderr);
                return KERNARIUM_RUNTIME_RESULT_ANDROID_ROOT_IMAGE;
            }
            std::fputs("Kernarium: Android boots the release's root ramdisk\n", stderr);
        }
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Kernarium: cannot prepare the Android disks: %s\n", error.what());
        return kernarium::startfailure::resultFor(error, -UML_EMULATOR_INVALID_ARGUMENT);
    }
}

} // namespace kernarium::androidprep
