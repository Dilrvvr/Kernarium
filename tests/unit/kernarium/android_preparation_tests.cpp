// SPDX-License-Identifier: GPL-2.0-or-later

#include "KernariumAndroidPreparation.hpp"
#include "require.hpp"
#include "scratch_directory.hpp"

#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>

#include <dlfcn.h>
#include <sys/clonefile.h>

namespace {

namespace android = uml::android;
namespace fs = std::filesystem;
using uml::testing::require;

/* The error the next disk clone is refused with, as a full host refuses it;
 * 0 lets it through. */
int cloneError = 0;

struct Prepared {
    int status{};
    android::InstallationIdentity identity;
    std::optional<android::Storage> storage;
    android::RootMode root{android::RootMode::off};
    bool safeMode{};
};

/* What the runtime's preparation returns for a launch of `release` over
 * `disk`, asked for `gib` GiB and, where `rooted`, for root. */
Prepared run(
    const fs::path& release, const fs::path& disk, std::uint32_t gib, bool rooted = false) {
    const std::string releaseText = release.string();
    const std::string diskText = disk.string();
    kernarium_runtime_boot boot{};
    boot.struct_size = sizeof(boot);
    boot.android_release_path = releaseText.c_str();
    boot.android_data_disk_path = diskText.c_str();
    boot.android_data_gib = gib;
    boot.android_root = rooted ? 1U : 0U;
    Prepared prepared;
    prepared.status = kernarium::androidprep::prepare(boot, kernarium::identity::Request{},
        prepared.identity, prepared.storage, prepared.root, prepared.safeMode);
    return prepared;
}

void testCameraReserve() {
    const uml::platform::GpuBudget budget{.bytes = 1000};
    require(kernarium::androidprep::cameraRefusal(budget, 0) == 0);
    require(kernarium::androidprep::cameraRefusal(budget, 999) == 0);
    for (const std::uint64_t reserved : {1000U, 1001U})
        require(kernarium::androidprep::cameraRefusal(budget, reserved) ==
                KERNARIUM_RUNTIME_RESULT_ANDROID_CAMERA_GPU_MEMORY,
            "a reserve that takes the whole budget was not refused");
}

void testResults(const fs::path& release, const fs::path& directory) {
    const auto disk = directory / "data.img";
    const Prepared created = run(release, disk, 4);
    require(created.status == 0, "a good start was not prepared");
    require(created.storage.has_value() && created.identity.serial.has_value() &&
        created.root == android::RootMode::off && !created.safeMode);

    /* No room to grow the disk. */
    cloneError = ENOSPC;
    require(run(release, disk, 6).status == KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_NO_SPACE,
        "a full host did not return the no-space result");
    cloneError = 0;

    /* The release carries no root boot image. */
    require(run(release, disk, 4, true).status == KERNARIUM_RUNTIME_RESULT_ANDROID_ROOT_IMAGE,
        "root without its image did not return the root image result");

    const auto damagedDisk = directory / "damaged.img";
    {
        std::FILE* file = std::fopen(damagedDisk.c_str(), "wb");
        require(file != nullptr);
        require(std::fputs("not a disk", file) >= 0);
        require(std::fclose(file) == 0);
    }
    require(
        run(release, damagedDisk, 4).status == KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_UNUSABLE,
        "a damaged data disk did not return the unusable result");

    const auto empty = directory / "empty-release";
    fs::create_directory(empty);
    require(run(empty, disk, 4).status == KERNARIUM_RUNTIME_RESULT_SYSTEM_DAMAGED,
        "a release without its files did not return the damaged result");

    /* A request no disk takes has no cause of its own. */
    require(run(release, disk, 100000).status == -UML_EMULATOR_INVALID_ARGUMENT,
        "another refusal took a cause's result");
}

} // namespace

extern "C" int fclonefileat(int source, int targetDirectory, const char* target, uint32_t flags) {
    if (cloneError != 0) {
        errno = cloneError;
        return -1;
    }
    static const auto real =
        reinterpret_cast<decltype(&fclonefileat)>(dlsym(RTLD_NEXT, "fclonefileat"));
    return real(source, targetDirectory, target, flags);
}

int main(int argc, char* argv[]) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s FIXTURE_DIRECTORY\n", argv[0]);
        return 2;
    }
    const uml::testing::ScratchSubdirectory scratch{"uml-android-preparation-tests.XXXXXX"};
    testCameraReserve();
    testResults(fs::path{argv[1]} / "release", scratch.path());
    return 0;
}
