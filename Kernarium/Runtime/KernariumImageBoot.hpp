// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "KernariumRuntime.h"
#include "block/image_data_disk.hpp"
#include "block/ubd_path.hpp"
#include "uml/emulator.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include <CoreFoundation/CoreFoundation.h>
#include <limits.h>
#include <unistd.h>

namespace kernarium::imageboot {

/* The three shapes of a boot request (KernariumRuntime.h) and the reading of
 * the third, the image boot (runtime API 61): an EROFS image the guest runs
 * its own init from, a persistent data disk the runtime makes, and an optional
 * seed image. Everything here is the request's own rule; the data disk's
 * tables are uml::block's (image_data_disk.hpp). */

enum Shape : unsigned {
    linuxShape = 1U << 0,
    androidShape = 1U << 1,
    imageShape = 1U << 2,
};

/* The shapes each kind of runtime boots. */
inline constexpr unsigned linuxRuntimeShapes = linuxShape | imageShape;
inline constexpr unsigned androidRuntimeShapes = androidShape;

/* What a request states before the image fields were added to it (runtime
 * API 61). */
inline constexpr std::size_t bootSizeBeforeImage =
    offsetof(kernarium_runtime_boot, image_path);

/* The data disk's capacity a request may state, in GiB, and what 0 states. The
 * library's own range is wider, so that a disk another launcher made, from 4
 * GiB, is kept and grown instead of refused. */
inline constexpr std::uint32_t minimumDataGiB = 16;
inline constexpr std::uint32_t maximumDataGiB = 2048;
inline constexpr std::uint32_t defaultDataGiB = uml::block::imageDataDefaultGiB;
static_assert(minimumDataGiB >= uml::block::imageDataMinimumGiB &&
              maximumDataGiB <= uml::block::imageDataMaximumGiB &&
              defaultDataGiB >= minimumDataGiB &&
              defaultDataGiB <= maximumDataGiB);

/* The longest path of the request that is read: the string is the caller's. */
inline constexpr std::size_t maximumPathLength = PATH_MAX;
/* The longest init path. */
inline constexpr std::size_t maximumInitLength = 255;

/* A runtime built with no kernel can boot nothing: its system is damaged.
 * 0 where the embedded kernel has `bytes`. */
[[nodiscard]] constexpr int kernelRefusal(std::size_t bytes)
{
    return bytes == 0 ? static_cast<int>(KERNARIUM_RUNTIME_RESULT_SYSTEM_DAMAGED) : 0;
}

/* The lifetime claim, which can survive an error or host stop, is the
 * authority on whether an image app can try again in the same process. */
[[nodiscard]] constexpr int sessionResult(int status, bool processSpent)
{
    return processSpent ? static_cast<int>(KERNARIUM_RUNTIME_RESULT_IMAGE_GUEST_SPENT) : status;
}

namespace detail {

/* The length of the caller's string, never reading past `limit` bytes of it. */
[[nodiscard]] inline std::size_t boundedLength(const char* text, std::size_t limit)
{
    std::size_t length = 0;
    while (length < limit && text[length] != '\0')
        ++length;
    return length;
}

/* Whether the request's own struct_size covers the `size` bytes at `offset`:
 * a caller states only what its version of the struct holds, and what lies
 * beyond is the caller's memory no more. */
[[nodiscard]] inline bool covers(
    const kernarium_runtime_boot* boot, std::size_t offset, std::size_t size)
{
    return boot->struct_size >= offset + size;
}

} // namespace detail

/* The image fields and session_record_path, each read
 * only after the request covers it; a field the request does not cover reads
 * as not stated. Nothing else in this file reads one of them. */
[[nodiscard]] inline const char* imagePath(const kernarium_runtime_boot* boot)
{
    return detail::covers(boot, offsetof(kernarium_runtime_boot, image_path),
                          sizeof(boot->image_path))
        ? boot->image_path : nullptr;
}

[[nodiscard]] inline const char* imageInit(const kernarium_runtime_boot* boot)
{
    return detail::covers(boot, offsetof(kernarium_runtime_boot, image_init),
                          sizeof(boot->image_init))
        ? boot->image_init : nullptr;
}

[[nodiscard]] inline const char* dataDiskPath(const kernarium_runtime_boot* boot)
{
    return detail::covers(boot, offsetof(kernarium_runtime_boot, data_disk_path),
                          sizeof(boot->data_disk_path))
        ? boot->data_disk_path : nullptr;
}

[[nodiscard]] inline std::uint32_t dataGiB(const kernarium_runtime_boot* boot)
{
    return detail::covers(boot, offsetof(kernarium_runtime_boot, data_gib),
                          sizeof(boot->data_gib))
        ? boot->data_gib : 0U;
}

[[nodiscard]] inline const char* seedPath(const kernarium_runtime_boot* boot)
{
    return detail::covers(boot, offsetof(kernarium_runtime_boot, seed_path),
                          sizeof(boot->seed_path))
        ? boot->seed_path : nullptr;
}

[[nodiscard]] inline std::uint32_t dataLayout(const kernarium_runtime_boot* boot)
{
    return detail::covers(boot, offsetof(kernarium_runtime_boot, data_layout),
                          sizeof(boot->data_layout))
        ? boot->data_layout : 0U;
}

[[nodiscard]] inline const char* sessionRecordPath(
    const kernarium_runtime_boot* boot)
{
    return detail::covers(boot, offsetof(kernarium_runtime_boot,
                                         session_record_path),
                          sizeof(boot->session_record_path))
        ? boot->session_record_path : nullptr;
}

/* The shapes `boot` fills in: any of rootfs_path and overlay_path is the Linux
 * shape; any of android_release_path and android_data_disk_path the Android
 * one; any of image_path, image_init, data_disk_path, seed_path and a nonzero
 * data_gib or data_layout, as far as the request's struct_size covers them,
 * the image one.
 * The other words of a shape, such as the Android knobs a Linux guest has
 * always ignored, state no shape. The caller has checked that struct_size
 * covers the fields before the image ones. */
[[nodiscard]] inline unsigned shapesOf(const kernarium_runtime_boot* boot) noexcept
{
    unsigned shapes = 0;
    if (boot->rootfs_path != nullptr || boot->overlay_path != nullptr)
        shapes |= linuxShape;
    if (boot->android_release_path != nullptr ||
        boot->android_data_disk_path != nullptr)
        shapes |= androidShape;
    if (imagePath(boot) != nullptr || imageInit(boot) != nullptr ||
        dataDiskPath(boot) != nullptr || dataGiB(boot) != 0U ||
        seedPath(boot) != nullptr || dataLayout(boot) != 0U)
        shapes |= imageShape;
    return shapes;
}

/* Why a request whose shapes are `shapes` is not one this runtime boots, or
 * empty when it is: it fills in no shape, fields of two, or a shape that
 * `accepted` leaves out. The text is one line for stderr. */
[[nodiscard]] inline std::string refusalFor(unsigned shapes, unsigned accepted)
{
    const auto name = [](unsigned shape) {
        return shape == linuxShape ? "Linux (rootfs_path, overlay_path)"
            : shape == androidShape
            ? "Android (android_release_path, android_data_disk_path)"
            : "image (image_path, data_disk_path)";
    };
    if (shapes == 0U)
        return "the boot request fills in no boot: it names neither a "
               "rootfs, an Android release nor an image";
    if ((shapes & (shapes - 1U)) != 0U) {
        std::string text = "the boot request mixes the fields of two boots:";
        const char* separator = " ";
        for (const unsigned shape : {linuxShape, androidShape, imageShape}) {
            if ((shapes & shape) == 0U)
                continue;
            text += separator;
            text += name(shape);
            separator = " and ";
        }
        return text;
    }
    if ((shapes & accepted) == 0U)
        return std::string {"this runtime does not boot a "} + name(shapes) +
            " request";
    return {};
}

/* An image boot request as the runtime holds it. */
struct ImageRequest {
    std::string image;
    /* Empty for the kernel's own search for an init. */
    std::string init;
    std::string dataDisk;
    /* The capacity the request states, 0 for the default. */
    std::uint32_t dataGiB {};
    std::uint32_t dataLayout = uml::block::imageDataLegacyLayout;
    /* Empty for none. */
    std::string seed;
    /* The session record the request names, as stated; empty for none. */
    std::string sessionRecord;
};

namespace detail {

/* How much work resolvedName does at most: the components it applies, the
 * links it follows, and the length of the name it returns. A path that needs
 * more is not resolved. */
inline constexpr std::size_t mostResolvedComponents = 4096;
inline constexpr int mostResolvedLinks = 40;

/* Where `given` leads when something opens it for writing, for a name that is
 * not there yet too. It is made absolute against the working directory, then
 * applied one component at a time, so that a link, even one that leads
 * nowhere (opening it creates what it names), is followed before the next
 * component, and a ".." is the parent of the directory the path has reached
 * and never of the name of a link: "A/dirlink/../x" is the parent of what
 * dirlink points to, not "A/x". What is not there is kept as written, a ".."
 * in it undoing the name before it. Returns the name made absolute and
 * otherwise as given, as it does on any error, when a limit is reached (a loop
 * of links, a path of more than mostResolvedComponents components, more than
 * mostResolvedLinks links, a name longer than PATH_MAX): the work is bounded
 * whatever the links lead to. */
[[nodiscard]] inline std::filesystem::path resolvedName(
    const std::filesystem::path& given)
{
    namespace fs = std::filesystem;
    std::error_code failure;
    const fs::path start = fs::absolute(given, failure);
    if (failure)
        return given;
    /* relative_path() makes a new path each time it is called, so both
     * iterators of a range are taken from one named object. */
    const fs::path startRest = start.relative_path();
    std::deque<fs::path> pending(startRest.begin(), startRest.end());
    if (pending.size() > mostResolvedComponents)
        return start;
    /* The directory reached, which has no link in it, and the names beyond it
     * that are not there. */
    fs::path reached = start.root_path();
    std::vector<fs::path> absent;
    int links = 0;
    std::size_t applied = 0;
    while (!pending.empty()) {
        if (++applied > mostResolvedComponents)
            return start;
        const fs::path part = pending.front();
        pending.pop_front();
        if (part.empty() || part == ".")
            continue;
        if (part == "..") {
            if (!absent.empty())
                absent.pop_back();
            else
                reached = reached.parent_path();
            continue;
        }
        if (!absent.empty()) {
            absent.push_back(part);
            continue;
        }
        const fs::path candidate = reached / part;
        const auto status = fs::symlink_status(candidate, failure);
        if (failure || status.type() == fs::file_type::not_found) {
            absent.push_back(part);
            continue;
        }
        if (status.type() != fs::file_type::symlink) {
            reached = candidate;
            continue;
        }
        const fs::path target = fs::read_symlink(candidate, failure);
        if (failure || ++links > mostResolvedLinks)
            return start;
        if (target.is_absolute())
            reached = target.root_path();
        const fs::path targetRest = target.relative_path();
        const std::vector<fs::path> steps(targetRest.begin(), targetRest.end());
        if (pending.size() + steps.size() > mostResolvedComponents)
            return start;
        for (auto step = steps.rbegin(); step != steps.rend(); ++step)
            pending.push_front(*step);
    }
    const auto canonical = fs::weakly_canonical(reached, failure);
    fs::path resolved = failure ? reached : canonical;
    for (const auto& name : absent)
        resolved /= name;
    if (resolved.native().size() > PATH_MAX)
        return start;
    return resolved;
}

/* Whether two paths are one file: the same text, the same file as the file
 * system sees it (links, hard links, a name that differs in case where the
 * volume ignores it) when both exist, or the same name once each is resolved
 * (resolvedName). For absent leaves in one directory, compare their names
 * using the volume's case rule. */
[[nodiscard]] inline bool sameFile(
    const std::string& left, const std::string& right)
{
    if (left.empty() || right.empty())
        return false;
    if (left == right)
        return true;
    std::error_code failure;
    const std::filesystem::path first {left};
    const std::filesystem::path second {right};
    if (std::filesystem::equivalent(first, second, failure) && !failure)
        return true;
    const auto resolvedFirst = resolvedName(first);
    const auto resolvedSecond = resolvedName(second);
    if (resolvedFirst == resolvedSecond)
        return true;
    if (!std::filesystem::equivalent(resolvedFirst.parent_path(),
                                     resolvedSecond.parent_path(), failure) || failure)
        return false;
    const auto firstName = resolvedFirst.filename();
    const auto secondName = resolvedSecond.filename();
    const auto firstString = CFStringCreateWithFileSystemRepresentation(nullptr, firstName.c_str());
    const auto secondString = CFStringCreateWithFileSystemRepresentation(nullptr, secondName.c_str());
    CFStringCompareFlags options = kCFCompareNonliteral;
    if (pathconf(resolvedFirst.parent_path().c_str(), _PC_CASE_SENSITIVE) != 1)
        options = static_cast<CFStringCompareFlags>(options | kCFCompareCaseInsensitive);
    const bool equal = firstString && secondString &&
        CFStringCompare(firstString, secondString, options) == kCFCompareEqualTo;
    if (firstString)
        CFRelease(firstString);
    if (secondString)
        CFRelease(secondString);
    return equal;
}

} // namespace detail

/* Why a session record may not be one of the request's files. */
inline constexpr const char* sessionRecordRefusal =
    "session_record_path must not name the image, the data disk or the seed "
    "image";

/* Whether the session record of `request` is its image, its data disk or its
 * seed. The runtime truncates the record before the guest starts. It checks
 * aliases both before disk preparation and before opening the recorder. */
[[nodiscard]] inline bool sessionRecordNamesADisk(const ImageRequest& request)
{
    if (request.sessionRecord.empty())
        return false;
    return detail::sameFile(request.sessionRecord, request.image) ||
        detail::sameFile(request.sessionRecord, request.dataDisk) ||
        detail::sameFile(request.sessionRecord, request.seed);
}

/* Reads the image fields of a request of the image shape. Returns nothing,
 * with the one-line reason in `error`, when a path is not an absolute path the
 * kernel command line can carry, the init is not an absolute path inside the
 * image that the command line can carry, a capacity is outside the range, two
 * of the three disks are one path, or the session record is one of them (the
 * recorder opens its file for writing and truncates it). No file is created or
 * changed; the paths that exist are compared as the file system sees them, and
 * the ones that do not by where their existing directories lead. The caller
 * asks sessionRecordNamesADisk again once the data disk is made. */
[[nodiscard]] inline std::optional<ImageRequest> readImageRequest(
    const kernarium_runtime_boot* boot, std::string& error)
{
    using detail::boundedLength;
    const auto text = [&](const char* value) {
        return std::string {value, boundedLength(value, maximumPathLength + 1U)};
    };
    ImageRequest request;
    const char* const image = imagePath(boot);
    const char* const data = dataDiskPath(boot);
    if (image == nullptr || data == nullptr) {
        error = "an image boot needs both image_path and data_disk_path";
        return std::nullopt;
    }
    request.image = text(image);
    request.dataDisk = text(data);
    const char* const seed = seedPath(boot);
    if (seed != nullptr)
        request.seed = text(seed);
    const auto checkPath = [&](const std::string& path, const char* field) {
        if (path.empty() || path.size() > maximumPathLength ||
            !std::filesystem::path {path}.is_absolute() ||
            !uml::block::usable_ubd_path(path)) {
            error = std::string {field} +
                " must be an absolute path without spaces, quotes, commas or "
                "colons, which the kernel command line can carry";
            return false;
        }
        return true;
    };
    if (!checkPath(request.image, "image_path") ||
        !checkPath(request.dataDisk, "data_disk_path"))
        return std::nullopt;
    if (seed != nullptr && !checkPath(request.seed, "seed_path"))
        return std::nullopt;
    if (const char* const init = imageInit(boot); init != nullptr) {
        request.init = std::string {
            init, boundedLength(init, maximumInitLength + 1U)};
        bool plain = !request.init.empty() && request.init.size() <= maximumInitLength &&
            request.init.front() == '/';
        for (const unsigned char character : request.init) {
            /* The kernel splits its command line at white space and treats a
             * double quote as quoting. */
            if (character <= ' ' || character >= 0x7f || character == '"')
                plain = false;
        }
        if (!plain) {
            error = "image_init must be an absolute path inside the image, "
                    "printable ASCII without spaces or quotes";
            return std::nullopt;
        }
    }
    request.dataGiB = dataGiB(boot);
    if (const auto layout = dataLayout(boot); layout != 0U)
        request.dataLayout = layout;
    if (request.dataGiB != 0U &&
        (request.dataGiB < minimumDataGiB || request.dataGiB > maximumDataGiB)) {
        error = "data_gib " + std::to_string(request.dataGiB) +
            " is outside " + std::to_string(minimumDataGiB) + " through " +
            std::to_string(maximumDataGiB) +
            " GiB (0 states the default of " +
            std::to_string(defaultDataGiB) + ")";
        return std::nullopt;
    }
    /* One file would be two of the guest's disks. A name that already exists
     * is compared as the file system sees it, one that does not by where its
     * existing directories lead. */
    if (detail::sameFile(request.image, request.dataDisk) ||
        detail::sameFile(request.image, request.seed) ||
        detail::sameFile(request.dataDisk, request.seed)) {
        error = "image_path, data_disk_path and seed_path must name three "
                "different files";
        return std::nullopt;
    }
    /* The record is the runtime's own file, opened for writing and cut to
     * nothing before the guest starts; a disk of the guest must never be it. */
    if (const char* const record = sessionRecordPath(boot);
        record != nullptr && record[0] != '\0') {
        request.sessionRecord = text(record);
        if (sessionRecordNamesADisk(request)) {
            error = sessionRecordRefusal;
            return std::nullopt;
        }
    }
    return request;
}

/* The files of a request that must exist: the image and the seed, regular
 * files. Empty when they are; otherwise the one-line reason. The data disk is the library's to find, create or refuse. */
[[nodiscard]] inline std::string missingInput(const ImageRequest& request)
{
    const auto regular = [](const std::string& path) {
        std::error_code failure;
        return std::filesystem::is_regular_file(path, failure) && !failure;
    };
    if (!regular(request.image))
        return "the image does not exist or is not a regular file: " +
            request.image;
    if (!request.seed.empty() && !regular(request.seed))
        return "the seed image does not exist or is not a regular file: " +
            request.seed;
    return {};
}

/* Disallow request files in the reserved recovery directory, including
 * symlinks to its contents. Compare ancestors by filesystem identity so
 * case aliases of an existing stage cannot bypass the check. */
[[nodiscard]] inline bool namesStageInput(const ImageRequest& request)
{
    const auto stage = uml::block::diskStagePath(request.dataDisk);
    for (const auto* path : {&request.image, &request.seed, &request.dataDisk}) {
        if (path->empty())
            continue;
        const auto insideStage = [&](std::filesystem::path candidate) {
            for (;;) {
                if (detail::sameFile(stage.native(), candidate.native()))
                    return true;
                auto parent = candidate.parent_path();
                if (parent.empty() || parent == candidate)
                    return false;
                candidate = std::move(parent);
            }
        };
        if (insideStage(*path) || insideStage(detail::resolvedName(*path)))
            return true;
    }
    return false;
}

/* The image boot preflight runs before the guest has any devices. Keep its
 * result distinct from the general emulator's errors. */
[[nodiscard]] inline int prepareRequest(const kernarium_runtime_boot* boot,
                                        std::optional<ImageRequest>& image)
{
    std::string reason;
    image = readImageRequest(boot, reason);
    if (image) {
        if (namesStageInput(*image))
            reason = "image, seed and data disk paths must be outside the data disk staging directory";
        else
            reason = missingInput(*image);
    }
    if (!image || !reason.empty()) {
        std::fprintf(stderr, "Kernarium: %s\n", reason.c_str());
        return -UML_EMULATOR_INVALID_ARGUMENT;
    }
    try {
        const auto prepared = uml::block::prepareImageDataDisk(
            image->dataDisk, image->dataGiB, image->dataLayout);
        if (prepared.change != uml::block::DiskChange::none)
            std::printf("Kernarium: %s the data disk, %u GiB\n",
                        prepared.change == uml::block::DiskChange::created
                            ? "created" : "grew",
                        prepared.capacityGiB);
    } catch (const uml::block::ImageDataDiskError& error) {
        std::fprintf(stderr, "Kernarium: cannot prepare the data disk: %s\n",
                     error.what());
        switch (error.failure) {
        case uml::block::ImageDataDiskFailure::noSpace:
            return KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_NO_SPACE;
        case uml::block::ImageDataDiskFailure::layoutMismatch:
            return KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_LAYOUT_MISMATCH;
        case uml::block::ImageDataDiskFailure::unusable:
            return KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_UNUSABLE;
        }
    }
    /* Recheck file identity before opening the recorder. */
    if (sessionRecordNamesADisk(*image)) {
        std::fprintf(stderr, "Kernarium: %s\n", sessionRecordRefusal);
        return -UML_EMULATOR_INVALID_ARGUMENT;
    }
    return 0;
}

/* The kernel arguments of an image boot, after the ones every boot has: the
 * serial console (the one the runtime's console bridge serves is a separate
 * argument), the three disks in their fixed order, the root and its init. */
[[nodiscard]] inline std::vector<std::string> kernelArguments(
    const ImageRequest& request)
{
    /* `r` read-only; `c` takes no host-file lock, as the image is shared by
     * every guest that runs it and EROFS is the read-only contract. The data
     * disk is the guest's alone and keeps the lock the runtime checks. */
    std::vector<std::string> arguments {
        "console=ttyS0",
        "ubd0rc=" + request.image,
        "ubd1=" + request.dataDisk,
    };
    if (!request.seed.empty())
        arguments.push_back("ubd2rc=" + request.seed);
    arguments.emplace_back("root=/dev/ubda");
    arguments.emplace_back("rootfstype=erofs");
    arguments.emplace_back("ro");
    if (!request.init.empty())
        arguments.push_back("init=" + request.init);
    return arguments;
}

} // namespace kernarium::imageboot
