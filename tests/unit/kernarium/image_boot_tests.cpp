// SPDX-License-Identifier: GPL-2.0-or-later

#include "KernariumImageBoot.hpp"
#include "KernariumImageJitReservation.hpp"
#include "named_tests.hpp"
#include "require.hpp"
#include "scratch_directory.hpp"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <limits.h>
#include <sys/clonefile.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

using namespace kernarium::imageboot;
using uml::testing::require;

void aGadgetRunChargesPendingPreparationWithoutWaitingForIt()
{
    namespace jit = kernarium::imagejit;
    jit::Reservation reservation;
    require(reservation.beginPreparation(256));
    {
        const jit::Reservation::GadgetRun run(reservation);
        require(jit::charge(0, run.bytes()) == 256);
        require(jit::charge(256, run.bytes()) == 256);
        require(jit::charge(512, run.bytes()) == 512);
        reservation.endPreparation(true);
        require(!reservation.beginPreparation(512));
    }
    require(reservation.beginPreparation(512));
    reservation.endPreparation(false);
    const jit::Reservation::GadgetRun run(reservation);
    require(run.bytes() == 256);
}

namespace fs = std::filesystem;

int cloneError = 0;

/* A request of the current layout that states nothing. */
kernarium_runtime_boot empty()
{
    kernarium_runtime_boot boot {};
    boot.struct_size = static_cast<std::uint32_t>(sizeof(boot));
    return boot;
}

/* A complete image request over these paths. */
kernarium_runtime_boot imageRequest(const char* image, const char* disk)
{
    auto boot = empty();
    boot.image_path = image;
    boot.data_disk_path = disk;
    return boot;
}

/* A copy of `boot` that is exactly `size` bytes of the heap, which is all its
 * struct_size states, so that a read past it is a read past the allocation and
 * a sanitizer sees it. */
struct ShortRequest {
    std::unique_ptr<unsigned char[]> bytes;

    ShortRequest(const kernarium_runtime_boot& full, std::size_t size)
        : bytes(new unsigned char[size])
    {
        std::memcpy(bytes.get(), &full, size);
        const auto stated = static_cast<std::uint32_t>(size);
        std::memcpy(bytes.get() + offsetof(kernarium_runtime_boot, struct_size),
                    &stated, sizeof(stated));
    }

    const kernarium_runtime_boot* get() const
    {
        return reinterpret_cast<const kernarium_runtime_boot*>(bytes.get());
    }
};

/* The runtime hands the request over by pointer; the tests below that build one
 * of the current layout read it through these. */
unsigned shapesOf(const kernarium_runtime_boot& boot)
{
    return kernarium::imageboot::shapesOf(&boot);
}

std::optional<ImageRequest> readImageRequest(
    const kernarium_runtime_boot& boot, std::string& error)
{
    return kernarium::imageboot::readImageRequest(&boot, error);
}

std::string refusal(const kernarium_runtime_boot& boot, unsigned accepted)
{
    return refusalFor(shapesOf(boot), accepted);
}

bool contains(const std::string& text, const char* part)
{
    return text.find(part) != std::string::npos;
}

void aRuntimeWithNoKernelIsADamagedSystem()
{
    require(kernelRefusal(0) == KERNARIUM_RUNTIME_RESULT_SYSTEM_DAMAGED);
    require(kernelRefusal(1) == 0);
}

void aRequestIsOfTheShapeItsPathsFillIn()
{
    require(shapesOf(empty()) == 0U);
    auto boot = empty();
    boot.rootfs_path = "/r";
    require(shapesOf(boot) == linuxShape);
    boot = empty();
    boot.overlay_path = "/o";
    require(shapesOf(boot) == linuxShape);
    boot = empty();
    boot.android_release_path = "/a";
    require(shapesOf(boot) == androidShape);
    boot = empty();
    boot.android_data_disk_path = "/d";
    require(shapesOf(boot) == androidShape);
    /* Any one image field is the image shape; the rest is the reading's. */
    boot = empty();
    boot.image_path = "/i";
    require(shapesOf(boot) == imageShape);
    boot = empty();
    boot.image_init = "/init";
    require(shapesOf(boot) == imageShape);
    boot = empty();
    boot.data_disk_path = "/d";
    require(shapesOf(boot) == imageShape);
    boot = empty();
    boot.seed_path = "/s";
    require(shapesOf(boot) == imageShape);
    boot = empty();
    boot.data_gib = 32;
    require(shapesOf(boot) == imageShape);
    boot = empty();
    boot.data_layout = 3;
    require(shapesOf(boot) == imageShape);
    /* The words a Linux guest has always ignored state no shape. */
    boot = empty();
    boot.android_data_gib = 8;
    boot.android_boot_mode = 2;
    boot.android_adb_public_key = "key";
    boot.android_time_zone = "Asia/Tokyo";
    boot.width = 10;
    boot.use_jit = 1;
    require(shapesOf(boot) == 0U);
}

void aRequestThatEndsBeforeTheImageFieldsStatesNone()
{
    /* An older caller's request is shorter than the fields, and the bytes past
     * its struct_size are not its own: each request here ends where its
     * struct_size says, on the heap. */
    auto full = imageRequest("/image", "/data");
    full.rootfs_path = "/rootfs";
    full.overlay_path = "/overlay";
    const ShortRequest older {full, bootSizeBeforeImage};
    require(kernarium::imageboot::shapesOf(older.get()) == linuxShape);
    const ShortRequest first {
        full,
        offsetof(kernarium_runtime_boot, image_path) + sizeof(full.image_path)};
    require(kernarium::imageboot::shapesOf(first.get()) ==
            (linuxShape | imageShape));
    /* Covering image_path alone states no data disk. */
    std::string error;
    require(!kernarium::imageboot::readImageRequest(first.get(), error));
    require(contains(error, "image_path and data_disk_path"));
    require(readImageRequest(full, error).has_value());
}

void theLayoutIsTheDocumentedOne()
{
    /* Appended in this order, at the end, which is what makes struct_size the
     * only gate an older caller needs. */
    require(offsetof(kernarium_runtime_boot, image_path) <
            offsetof(kernarium_runtime_boot, image_init));
    require(offsetof(kernarium_runtime_boot, image_init) <
            offsetof(kernarium_runtime_boot, data_disk_path));
    require(offsetof(kernarium_runtime_boot, data_disk_path) <
            offsetof(kernarium_runtime_boot, data_gib));
    require(offsetof(kernarium_runtime_boot, data_gib) <
            offsetof(kernarium_runtime_boot, seed_path));
    require(offsetof(kernarium_runtime_boot, android_safe_mode) <
            offsetof(kernarium_runtime_boot, image_path));
    require(KERNARIUM_RUNTIME_API_VERSION >= 61U);
}

void everyWrongCombinationOfShapesIsRefusedAndSaysWhy()
{
    /* The accepted shapes pass, and only theirs. */
    auto boot = empty();
    boot.rootfs_path = "/r";
    boot.overlay_path = "/o";
    require(refusal(boot, linuxRuntimeShapes).empty());
    boot = imageRequest("/i", "/d");
    require(refusal(boot, linuxRuntimeShapes).empty());
    boot = empty();
    boot.android_release_path = "/a";
    boot.android_data_disk_path = "/d";
    require(refusal(boot, androidRuntimeShapes).empty());

    /* None. */
    require(contains(refusal(empty(), linuxRuntimeShapes), "no boot"));
    require(contains(refusal(empty(), androidRuntimeShapes), "no boot"));

    /* Two shapes, whichever pair, whatever the runtime. */
    for (const unsigned accepted : {linuxRuntimeShapes, androidRuntimeShapes}) {
        boot = imageRequest("/i", "/d");
        boot.rootfs_path = "/r";
        require(contains(refusal(boot, accepted), "mixes"));
        require(contains(refusal(boot, accepted), "Linux"));
        require(contains(refusal(boot, accepted), "image"));
        boot = imageRequest("/i", "/d");
        boot.android_release_path = "/a";
        require(contains(refusal(boot, accepted), "mixes"));
        require(contains(refusal(boot, accepted), "Android"));
        boot = empty();
        boot.overlay_path = "/o";
        boot.android_data_disk_path = "/d";
        require(contains(refusal(boot, accepted), "mixes"));
        /* One word of each of the three. */
        boot = empty();
        boot.rootfs_path = "/r";
        boot.android_release_path = "/a";
        boot.data_gib = 32;
        require(contains(refusal(boot, accepted), "mixes"));
    }

    /* A shape this runtime does not boot. */
    boot = imageRequest("/i", "/d");
    require(contains(refusal(boot, androidRuntimeShapes), "does not boot"));
    require(contains(refusal(boot, androidRuntimeShapes), "image"));
    boot = empty();
    boot.rootfs_path = "/r";
    require(contains(refusal(boot, androidRuntimeShapes), "does not boot"));
    boot = empty();
    boot.android_release_path = "/a";
    require(contains(refusal(boot, linuxRuntimeShapes), "does not boot"));
    require(contains(refusal(boot, linuxRuntimeShapes), "Android"));
}

void aCompleteImageRequestIsRead()
{
    std::string error;
    auto boot = imageRequest("/data/image.erofs", "/data/disk.img");
    auto request = readImageRequest(boot, error);
    require(request && error.empty());
    require(request->image == "/data/image.erofs");
    require(request->dataDisk == "/data/disk.img");
    require(request->init.empty() && request->seed.empty() &&
            request->dataGiB == 0U);
    require(request->dataLayout == 2U);

    boot.image_init = "/usr/local/libexec/kernarium-init";
    boot.seed_path = "/data/seed.erofs";
    boot.data_gib = 48;
    boot.data_layout = 3;
    request = readImageRequest(boot, error);
    require(request.has_value());
    require(request->init == "/usr/local/libexec/kernarium-init");
    require(request->seed == "/data/seed.erofs");
    require(request->dataGiB == 48U);
    require(request->dataLayout == 3U);
}

void aPathTheCommandLineCannotCarryIsRefusedByName()
{
    std::string error;
    const std::string tooLong = "/" + std::string(maximumPathLength + 8U, 'a');
    for (const char* bad : {"", "relative/image.erofs", "/a b/image", "/a\tb",
                            "/a:b", "/a,b", "/a\"b", "/a\nb", "/a\xa0z"}) {
        auto boot = imageRequest(bad, "/data/disk.img");
        require(!readImageRequest(boot, error));
        require(contains(error, "image_path"));
        boot = imageRequest("/data/image.erofs", bad);
        require(!readImageRequest(boot, error));
        require(contains(error, "data_disk_path"));
        boot = imageRequest("/data/image.erofs", "/data/disk.img");
        boot.seed_path = bad;
        require(!readImageRequest(boot, error));
        require(contains(error, "seed_path"));
    }
    auto boot = imageRequest(tooLong.c_str(), "/data/disk.img");
    require(!readImageRequest(boot, error));
    require(contains(error, "image_path"));
    boot = imageRequest("/data/image.erofs", tooLong.c_str());
    require(!readImageRequest(boot, error));
    require(contains(error, "data_disk_path"));
}

void bothDisksAreRequired()
{
    std::string error;
    auto boot = empty();
    boot.image_path = "/image";
    require(!readImageRequest(boot, error));
    require(contains(error, "image_path and data_disk_path"));
    boot = empty();
    boot.data_disk_path = "/disk";
    boot.data_gib = 32;
    require(!readImageRequest(boot, error));
    boot = empty();
    boot.seed_path = "/seed";
    boot.image_init = "/init";
    require(!readImageRequest(boot, error));
}

void anInitIsAnAbsolutePathTheCommandLineCarries()
{
    std::string error;
    auto boot = imageRequest("/image", "/disk");
    for (const char* good : {"/init", "/sbin/init", "/usr/local/libexec/kernarium-init",
                             "/a_b-c.d"}) {
        boot.image_init = good;
        require(readImageRequest(boot, error).has_value());
    }
    const std::string tooLong = "/" + std::string(maximumInitLength, 'i');
    for (const char* bad : {"", "init", "./init", "/a b", "/a\tb", "/a\"b",
                            "/a\nb", "/a\x7f", "/a\xc3\xa9"}) {
        boot.image_init = bad;
        require(!readImageRequest(boot, error));
        require(contains(error, "image_init"));
    }
    boot.image_init = tooLong.c_str();
    require(!readImageRequest(boot, error));
    require(contains(error, "image_init"));
    /* None is the kernel's own search. */
    boot.image_init = nullptr;
    const auto request = readImageRequest(boot, error);
    require(request && request->init.empty());
}

void aCapacityOutsideTheRangeIsRefused()
{
    std::string error;
    auto boot = imageRequest("/image", "/disk");
    for (const std::uint32_t good : {0U, 16U, 17U, 32U, 2047U, 2048U}) {
        boot.data_gib = good;
        const auto request = readImageRequest(boot, error);
        require(request && request->dataGiB == good);
    }
    for (const std::uint32_t bad : {1U, 4U, 15U, 2049U, 4096U,
                                    std::numeric_limits<std::uint32_t>::max()}) {
        boot.data_gib = bad;
        require(!readImageRequest(boot, error));
        require(contains(error, "data_gib"));
        require(contains(error, std::to_string(bad).c_str()));
    }
    /* The request's range sits inside what the library makes, whose lower end
     * keeps a disk another launcher made. */
    require(minimumDataGiB == 16 && maximumDataGiB == 2048 &&
            defaultDataGiB == 32);
}

void oneFileIsNotTwoDisks()
{
    std::string error;
    auto boot = imageRequest("/data/x", "/data/x");
    require(!readImageRequest(boot, error));
    require(contains(error, "three different files"));
    boot = imageRequest("/data/image", "/data/./sub/../image");
    require(!readImageRequest(boot, error));
    boot = imageRequest("/data/image", "/data/disk");
    boot.seed_path = "/data/image";
    require(!readImageRequest(boot, error));
    boot.seed_path = "/data/disk";
    require(!readImageRequest(boot, error));
    boot.seed_path = "/data/seed";
    require(readImageRequest(boot, error).has_value());

    /* A link or a second name of an existing file is the same file. */
    const uml::testing::ScratchSubdirectory scratch {"uml-image-boot-tests.XXXXXX"};
    const auto image = scratch.path() / "image.erofs";
    {
        std::ofstream stream {image};
        stream << "x";
    }
    const auto link = scratch.path() / "link.img";
    const auto hard = scratch.path() / "hard.img";
    fs::create_symlink(image, link);
    fs::create_hard_link(image, hard);
    boot = imageRequest(image.c_str(), link.c_str());
    require(!readImageRequest(boot, error));
    boot = imageRequest(image.c_str(), hard.c_str());
    require(!readImageRequest(boot, error));
    const auto disk = scratch.path() / "disk.img";
    boot = imageRequest(image.c_str(), disk.c_str());
    boot.seed_path = hard.c_str();
    require(!readImageRequest(boot, error));
}

void theImageAndTheSeedMustExist()
{
    const uml::testing::ScratchSubdirectory scratch {"uml-image-boot-tests.XXXXXX"};
    const auto image = scratch.path() / "image.erofs";
    const auto seed = scratch.path() / "seed.erofs";
    const auto disk = scratch.path() / "disk.img";
    std::string error;
    auto boot = imageRequest(image.c_str(), disk.c_str());
    auto request = readImageRequest(boot, error);
    require(request.has_value());
    require(contains(missingInput(*request), "image"));
    require(contains(missingInput(*request), image.c_str()));
    /* A directory is no image. */
    fs::create_directory(image);
    require(contains(missingInput(*request), "image"));
    fs::remove(image);
    {
        std::ofstream stream {image};
        stream << "x";
    }
    require(missingInput(*request).empty());
    /* The data disk is the library's: absent is fine. */
    require(!fs::exists(disk));

    boot.seed_path = seed.c_str();
    request = readImageRequest(boot, error);
    require(request.has_value());
    require(contains(missingInput(*request), "seed"));
    {
        std::ofstream stream {seed};
        stream << "x";
    }
    require(missingInput(*request).empty());
}

void everyShorterRequestIsReadWithinItsOwnBytes()
{
    /* Every field a version of the struct ends in, and every size between. */
    auto full = imageRequest("/data/image.erofs", "/data/disk.img");
    full.image_init = "/sbin/init";
    full.data_gib = 48;
    full.seed_path = "/data/seed.erofs";
    full.data_layout = 3;
    full.session_record_path = "/data/record";
    const auto covered = [](std::size_t size, std::size_t offset,
                            std::size_t width) { return size >= offset + width; };
    for (std::size_t size = bootSizeBeforeImage; size <= sizeof(full); size += 4U) {
        const ShortRequest request {full, size};
        const auto* boot = request.get();
        const bool image = covered(
            size, offsetof(kernarium_runtime_boot, image_path), sizeof(char*));
        const bool init = covered(
            size, offsetof(kernarium_runtime_boot, image_init), sizeof(char*));
        const bool disk = covered(
            size, offsetof(kernarium_runtime_boot, data_disk_path), sizeof(char*));
        const bool gib = covered(
            size, offsetof(kernarium_runtime_boot, data_gib), sizeof(std::uint32_t));
        const bool seed = covered(
            size, offsetof(kernarium_runtime_boot, seed_path), sizeof(char*));
        const bool layout = covered(
            size, offsetof(kernarium_runtime_boot, data_layout), sizeof(std::uint32_t));
        require((imagePath(boot) != nullptr) == image);
        require((imageInit(boot) != nullptr) == init);
        require((dataDiskPath(boot) != nullptr) == disk);
        require((dataGiB(boot) != 0U) == gib);
        require((seedPath(boot) != nullptr) == seed);
        require(dataLayout(boot) == (layout ? 3U : 0U));
        require(sessionRecordPath(boot) != nullptr);
        require(kernarium::imageboot::shapesOf(boot) ==
                (image || init || disk || gib || seed || layout ? imageShape : 0U));
        std::string error;
        const auto read = kernarium::imageboot::readImageRequest(boot, error);
        if (!image || !disk) {
            require(!read && contains(error, "image_path and data_disk_path"));
            continue;
        }
        require(read.has_value());
        require(read->image == "/data/image.erofs" &&
                read->dataDisk == "/data/disk.img");
        require(read->init == (init ? "/sbin/init" : ""));
        require(read->dataGiB == (gib ? 48U : 0U));
        require(read->seed == (seed ? "/data/seed.erofs" : ""));
        require(read->dataLayout == (layout ? 3U : 2U));
    }
}

void aRequestThatEndsBeforeASessionRecordNeverReadsIt()
{
    auto full = empty();
    full.session_record_path = "/data/record";
    for (std::size_t size = 8U; size < sizeof(full); size += 4U) {
        const ShortRequest request {full, size};
        const bool covered = size >= offsetof(kernarium_runtime_boot,
                                              session_record_path) +
            sizeof(full.session_record_path);
        require((sessionRecordPath(request.get()) != nullptr) == covered);
    }
}

void anOptionalFieldLeftOutOfAFullRequestIsTheDefault()
{
    /* Every combination of the three optional fields, on the full struct. */
    for (unsigned left = 0; left < 8U; ++left) {
        auto boot = imageRequest("/data/image.erofs", "/data/disk.img");
        if ((left & 1U) != 0U)
            boot.image_init = "/sbin/init";
        if ((left & 2U) != 0U)
            boot.seed_path = "/data/seed.erofs";
        if ((left & 4U) != 0U)
            boot.data_gib = 64;
        std::string error;
        const auto request = readImageRequest(boot, error);
        require(request && error.empty());
        require(request->image == "/data/image.erofs");
        require(request->dataDisk == "/data/disk.img");
        require(request->init == ((left & 1U) != 0U ? "/sbin/init" : ""));
        require(request->seed == ((left & 2U) != 0U ? "/data/seed.erofs" : ""));
        require(request->dataGiB == ((left & 4U) != 0U ? 64U : 0U));
        require(shapesOf(boot) == imageShape);
        /* What the guest is given: the disks, and an init only when stated. */
        const auto arguments = kernelArguments(*request);
        const auto has = [&](const std::string& argument) {
            return std::find(arguments.begin(), arguments.end(), argument) !=
                arguments.end();
        };
        require(has("init=/sbin/init") == ((left & 1U) != 0U));
        require(has("ubd2rc=/data/seed.erofs") == ((left & 2U) != 0U));
        require(has("ubd1=/data/disk.img"));
    }
}

void theSessionRecordIsNeverOneOfTheDisks()
{
    const uml::testing::ScratchSubdirectory scratch {"uml-image-boot-tests.XXXXXX"};
    const auto image = scratch.path() / "image.erofs";
    const auto seed = scratch.path() / "seed.erofs";
    const auto disk = scratch.path() / "disk.img";
    for (const auto& file : {image, seed, disk}) {
        std::ofstream stream {file};
        stream << "x";
    }
    const auto record = scratch.path() / "record";
    std::string error;
    auto boot = imageRequest(image.c_str(), disk.c_str());
    boot.seed_path = seed.c_str();
    boot.session_record_path = record.c_str();
    require(readImageRequest(boot, error).has_value());
    /* The same file under its own name, a dotted one, a link or a second name. */
    const auto dotted = (scratch.path() / "sub" / ".." / "disk.img").string();
    const auto link = scratch.path() / "record-link";
    const auto hard = scratch.path() / "record-hard";
    fs::create_symlink(image, link);
    fs::create_hard_link(seed, hard);
    for (const std::string& same : {image.string(), seed.string(), disk.string(),
                                    dotted, link.string(), hard.string()}) {
        boot.session_record_path = same.c_str();
        require(!readImageRequest(boot, error));
        require(contains(error, "session_record_path"));
    }
    /* A record that is not there yet is compared by name, and a data disk that
     * is not there yet is one too. */
    fs::remove(disk);
    boot.session_record_path = disk.c_str();
    require(!readImageRequest(boot, error));
    require(contains(error, "session_record_path"));
    /* A request that states no record, or one of its own, is not refused. */
    boot.session_record_path = nullptr;
    require(readImageRequest(boot, error).has_value());
    const auto elsewhere = (scratch.path() / "disk.img.record").string();
    boot.session_record_path = elsewhere.c_str();
    require(readImageRequest(boot, error).has_value());
}

/* The record named through another name of a data disk that is not there yet:
 * a symlinked directory, a relative name in one, a link that leads nowhere
 * (opening it creates the file it names). Both names are absent when the
 * request is read, so only where each leads can tell. */
void aSessionRecordIsNotADiskThroughAnotherNameOfAFileNotThereYet()
{
    const uml::testing::ScratchSubdirectory scratch {"uml-image-boot-tests.XXXXXX"};
    const auto image = scratch.path() / "image.erofs";
    {
        std::ofstream stream {image};
        stream << "x";
    }
    const auto real = scratch.path() / "real";
    const auto linked = scratch.path() / "linked";
    fs::create_directory(real);
    fs::create_directory_symlink(real, linked);
    const auto disk = real / "data.img";
    require(!fs::exists(disk));
    const auto refused = [&](const std::string& record) {
        auto boot = imageRequest(image.c_str(), disk.c_str());
        boot.session_record_path = record.c_str();
        std::string error;
        const auto request = readImageRequest(boot, error);
        return !request && contains(error, "session_record_path");
    };
    const auto accepted = [&](const std::string& record) {
        auto boot = imageRequest(image.c_str(), disk.c_str());
        boot.session_record_path = record.c_str();
        std::string error;
        return readImageRequest(boot, error).has_value();
    };
    /* Another file, in the same directory, through the same link: fine. */
    require(accepted((real / "record").string()));
    require(accepted((linked / "record").string()));

    /* (a) The same directory through a link. */
    require(refused((linked / "data.img").string()));
    if (scratch.path().string().starts_with("/var/"))
        require(refused("/private" + disk.string()));

    /* (b) A relative name, from a working directory that is that link. */
    {
        struct WorkingDirectory {
            fs::path saved = fs::current_path();
            ~WorkingDirectory() { std::error_code ignored; fs::current_path(saved, ignored); }
        } guard;
        fs::current_path(linked);
        require(refused("data.img"));
        require(refused("./data.img"));
        require(accepted("record"));
        fs::current_path(scratch.path());
        require(refused("linked/data.img"));
        require(refused("real/../linked/data.img"));
        require(accepted("linked/record"));
    }

    /* (c) A link that leads nowhere yet, absolute, relative, or one of a chain. */
    const auto absolute = scratch.path() / "absolute-link";
    const auto relative = scratch.path() / "relative-link";
    const auto chained = scratch.path() / "chained-link";
    fs::create_symlink(disk, absolute);
    fs::create_symlink("real/data.img", relative);
    fs::create_symlink("relative-link", chained);
    require(!fs::exists(absolute) && !fs::exists(disk));
    for (const auto& name : {absolute, relative, chained})
        require(refused(name.string()));
    const auto elsewhere = scratch.path() / "elsewhere-link";
    fs::create_symlink(scratch.path() / "real" / "other.img", elsewhere);
    require(accepted(elsewhere.string()));

    /* Once the disk is there, the same names are one file with it by the file
     * system's own account, which is what the runtime asks again after it made
     * the disk. */
    uml::block::prepareImageDataDisk(disk, 16);
    for (const auto& name : {(linked / "data.img").string(), absolute.string(),
                             relative.string(), chained.string()}) {
        ImageRequest request;
        request.image = image.string();
        request.dataDisk = disk.string();
        request.sessionRecord = name;
        require(sessionRecordNamesADisk(request));
    }
    ImageRequest other;
    other.image = image.string();
    other.dataDisk = disk.string();
    other.sessionRecord = (real / "record").string();
    require(!sessionRecordNamesADisk(other));
}

/* Whether a request over this image and data disk that names this record is
 * read (true), or refused for the record (false). */
bool recordIsRead(const fs::path& image, const fs::path& disk,
                  const fs::path& record)
{
    const auto imageName = image.string();
    const auto diskName = disk.string();
    const auto recordName = record.string();
    auto boot = imageRequest(imageName.c_str(), diskName.c_str());
    boot.session_record_path = recordName.c_str();
    std::string error;
    const auto request = readImageRequest(boot, error);
    require(request.has_value() || contains(error, "session_record_path"));
    return request.has_value();
}

/* A ".." after a link is the parent of the directory the link leads to, not of
 * the link's name: A/dirlink/../data.img, with A/dirlink a link to B/C, is
 * B/data.img. Folding it into A/data.img before following dirlink refused a
 * record that the guest's data disk is not, and opening it creates B/data.img.
 * A link that leads nowhere (the record is a link to that name) is followed in
 * the same order. */
void aDotDotAfterALinkIsTheParentOfWhereTheLinkLeads()
{
    const uml::testing::ScratchSubdirectory scratch {"uml-image-boot-tests.XXXXXX"};
    const auto image = scratch.path() / "image.erofs";
    {
        std::ofstream stream {image};
        stream << "x";
    }
    const auto a = scratch.path() / "A";
    const auto b = scratch.path() / "B";
    fs::create_directories(a);
    fs::create_directories(b / "C");
    fs::create_directory_symlink(b / "C", a / "dirlink");
    const auto disk = a / "data.img";
    require(!fs::exists(disk) && !fs::exists(b / "data.img"));
    /* The name itself, the same name as a link that leads nowhere (relative to
     * the directory the link is in, so through dirlink from there), and the
     * absolute one. */
    const auto direct = a / "dirlink" / ".." / "data.img";
    const auto relativeLink = scratch.path() / "record-relative";
    const auto absoluteLink = scratch.path() / "record-absolute";
    fs::create_symlink("A/dirlink/../data.img", relativeLink);
    fs::create_symlink(direct, absoluteLink);
    require(!fs::exists(relativeLink) && !fs::exists(absoluteLink));
    const std::vector<fs::path> records {direct, relativeLink, absoluteLink};
    for (const auto& record : records)
        require(recordIsRead(image, disk, record));

    /* Where the OS leads each of them is B, not A: made, the data disk is not
     * the record, and the record is the file that opening it creates. */
    uml::block::prepareImageDataDisk(disk, 16);
    const auto size = fs::file_size(disk);
    require(size > 0);
    for (const auto& record : records) {
        ImageRequest request;
        request.image = image.string();
        request.dataDisk = disk.string();
        request.sessionRecord = record.string();
        require(!sessionRecordNamesADisk(request));
        require(recordIsRead(image, disk, record));
    }
    {
        std::ofstream record {relativeLink, std::ios::trunc};
        record << "log";
    }
    require(fs::exists(b / "data.img") && !fs::equivalent(b / "data.img", disk));
    require(fs::file_size(disk) == size);
}

/* The mirror: the same shape, with the link leading to a directory inside A,
 * is A/data.img, the data disk, and stays refused, before the disk is made
 * (by name) and after (by the file system). */
void aDotDotAfterALinkToADirectoryOfTheSameParentIsStillTheDisk()
{
    const uml::testing::ScratchSubdirectory scratch {"uml-image-boot-tests.XXXXXX"};
    const auto image = scratch.path() / "image.erofs";
    {
        std::ofstream stream {image};
        stream << "x";
    }
    const auto a = scratch.path() / "A";
    fs::create_directories(a / "sub");
    fs::create_directory_symlink(a / "sub", a / "dirlink");
    const auto disk = a / "data.img";
    require(!fs::exists(disk));
    const auto direct = a / "dirlink" / ".." / "data.img";
    const auto relativeLink = scratch.path() / "record-relative";
    const auto absoluteLink = scratch.path() / "record-absolute";
    fs::create_symlink("A/dirlink/../data.img", relativeLink);
    fs::create_symlink(direct, absoluteLink);
    const std::vector<fs::path> records {direct, relativeLink, absoluteLink};
    for (const auto& record : records)
        require(!recordIsRead(image, disk, record));
    uml::block::prepareImageDataDisk(disk, 16);
    for (const auto& record : records) {
        ImageRequest request;
        request.image = image.string();
        request.dataDisk = disk.string();
        request.sessionRecord = record.string();
        require(sessionRecordNamesADisk(request));
        require(!recordIsRead(image, disk, record));
    }
}

/* What resolving a name costs is bounded, whatever the links lead to: more
 * than 40 links, a loop of links, more than 4096 components (in the name or
 * brought by links), a name longer than PATH_MAX. The name is then left as it
 * was made absolute, which is a name no disk has, and it returns. */
void resolvingAPathIsBounded()
{
    const uml::testing::ScratchSubdirectory scratch {"uml-image-boot-tests.XXXXXX"};
    const auto real = scratch.path() / "real";
    const auto linked = scratch.path() / "linked";
    fs::create_directory(real);
    fs::create_directory_symlink(real, linked);
    const auto resolvedTo = [](const fs::path& name) {
        return detail::resolvedName(name);
    };
    const auto expected = resolvedTo(real / "x");
    require(expected != fs::absolute(linked / "x"));
    const auto resolves = [&](const fs::path& name) {
        return resolvedTo(name) == expected;
    };
    const auto isLeftAsItIs = [&](const fs::path& name) {
        return resolvedTo(name) == fs::absolute(name);
    };
    const auto dots = [](std::size_t count) {
        std::string text;
        for (std::size_t i = 0; i < count; ++i)
            text += "./";
        return text;
    };
    require(resolves(linked / "x"));

    /* A loop of links, a link to itself. */
    fs::create_symlink("loop-b", scratch.path() / "loop-a");
    fs::create_symlink("loop-a", scratch.path() / "loop-b");
    fs::create_symlink("loop-self", scratch.path() / "loop-self");
    require(isLeftAsItIs(scratch.path() / "loop-a"));
    require(isLeftAsItIs(scratch.path() / "loop-a" / "x"));
    require(isLeftAsItIs(scratch.path() / "loop-self"));
    ImageRequest request;
    request.image = (scratch.path() / "image.erofs").string();
    request.dataDisk = (real / "data.img").string();
    request.sessionRecord = (scratch.path() / "loop-a").string();
    require(!sessionRecordNamesADisk(request));

    /* A chain: 30 links are followed, 45 are not (40 are allowed, and the
     * links in the name of the scratch directory count too). c<i> leads to
     * c<i+1>, the last to a name that is not there. */
    for (int i = 0; i < 45; ++i) {
        const auto name = scratch.path() / ("c" + std::to_string(i));
        if (i < 44)
            fs::create_symlink("c" + std::to_string(i + 1), name);
        else
            fs::create_symlink("real/x", name);
    }
    require(resolves(scratch.path() / "c15"));
    require(isLeftAsItIs(scratch.path() / "c0"));
    require(!resolves(scratch.path() / "c0"));

    /* A name of more than 4096 components, or of 4096. */
    require(resolves(linked / (dots(100) + "x")));
    require(resolves(linked / (dots(4000) + "x")));
    require(isLeftAsItIs(linked / (dots(4100) + "x")));
    require(isLeftAsItIs(linked / (dots(100000) + "x")));

    /* Components brought by links: each of these leads through 450 dots, and
     * the components of all of them are counted. */
    for (int i = 0; i < 12; ++i) {
        const auto name = scratch.path() / ("d" + std::to_string(i));
        if (i < 11)
            fs::create_symlink(dots(450) + "d" + std::to_string(i + 1), name);
        else
            fs::create_symlink("real/x", name);
    }
    require(resolves(scratch.path() / "d8"));
    require(isLeftAsItIs(scratch.path() / "d0"));

    /* A name that is longer than a path can be. */
    std::string deep;
    while (deep.size() <= static_cast<std::size_t>(PATH_MAX))
        deep += "a/";
    require(isLeftAsItIs(linked / (deep + "x")));
    require(resolves(linked / "a" / ".." / "x"));
}

/* Refuse a case alias while both destination names are still absent. */
void aSessionRecordThatDiffersInCaseIsADiskOnceTheDiskIsMade()
{
    const uml::testing::ScratchSubdirectory scratch {"uml-image-boot-tests.XXXXXX"};
    if (pathconf(scratch.path().c_str(), _PC_CASE_SENSITIVE) == 1)
        return;
    const auto image = scratch.path() / "image.erofs";
    require(static_cast<bool>(std::ofstream {image}));
    const auto disk = scratch.path() / "data.img";
    const auto record = scratch.path() / "DATA.IMG";
    auto boot = imageRequest(image.c_str(), disk.c_str());
    boot.session_record_path = record.c_str();
    std::optional<ImageRequest> request;
    require(prepareRequest(&boot, request) == -UML_EMULATOR_INVALID_ARGUMENT);
    require(!fs::exists(disk) && !fs::exists(record));
}

void requestFilesInsideTheStageAreRefusedBeforeRecovery()
{
    const uml::testing::ScratchSubdirectory scratch {"uml-image-boot-stage.XXXXXX"};
    const auto disk = scratch.path() / "data.img";
    const auto image = scratch.path() / "image.erofs";
    const auto stage = scratch.path() / ".data.img.stage";
    require(mkdir(stage.c_str(), 0700) == 0);
    const auto payload = stage / "disk";
    std::ofstream {payload} << "caller data";
    require(static_cast<bool>(std::ofstream {image}));
    const auto alias = scratch.path() / "alias";
    fs::create_symlink(payload, alias);
    for (const auto& seed : {payload, alias}) {
        auto boot = imageRequest(image.c_str(), disk.c_str());
        boot.seed_path = seed.c_str();
        std::optional<ImageRequest> request;
        require(prepareRequest(&boot, request) == -UML_EMULATOR_INVALID_ARGUMENT,
                "stage seed must be refused before recovery");
        require(fs::exists(payload) && !fs::exists(disk));
    }
    auto boot = imageRequest(payload.c_str(), disk.c_str());
    std::optional<ImageRequest> request;
    require(prepareRequest(&boot, request) == -UML_EMULATOR_INVALID_ARGUMENT,
            "stage image must be refused before recovery");
    require(fs::exists(payload) && !fs::exists(disk));
    fs::create_symlink(payload, disk);
    boot = imageRequest(image.c_str(), disk.c_str());
    require(prepareRequest(&boot, request) == -UML_EMULATOR_INVALID_ARGUMENT,
            "data disk pointing into its stage must be refused before recovery");
    require(fs::exists(payload) && fs::is_symlink(disk));
}

void theKernelArgumentsNameTheThreeDisksInOrder()
{
    ImageRequest request;
    request.image = "/i/image.erofs";
    request.dataDisk = "/d/data.img";
    auto arguments = kernelArguments(request);
    require((arguments == std::vector<std::string> {
        "console=ttyS0", "ubd0rc=/i/image.erofs", "ubd1=/d/data.img",
        "root=/dev/ubda", "rootfstype=erofs", "ro"}));
    request.init = "/sbin/init";
    request.seed = "/s/seed.erofs";
    arguments = kernelArguments(request);
    require((arguments == std::vector<std::string> {
        "console=ttyS0", "ubd0rc=/i/image.erofs", "ubd1=/d/data.img",
        "ubd2rc=/s/seed.erofs", "root=/dev/ubda", "rootfstype=erofs", "ro",
        "init=/sbin/init"}));
}

void imagePreflightReportsTheRunStatus()
{
    const uml::testing::ScratchSubdirectory scratch {"image-preflight.XXXXXX"};
    const auto imagePath = scratch.path() / "image.erofs";
    const auto diskPath = scratch.path() / "data.img";
    require(static_cast<bool>(std::ofstream {imagePath}));
    auto boot = imageRequest(imagePath.c_str(), diskPath.c_str());
    std::optional<ImageRequest> image;

    boot.data_gib = 15;
    require(prepareRequest(&boot, image) == -UML_EMULATOR_INVALID_ARGUMENT,
            "malformed request status");
    require(!fs::exists(diskPath));

    boot.data_gib = 16;
    require(prepareRequest(&boot, image) == 0);
    boot.data_gib = 32;
    cloneError = ENOSPC;
    require(prepareRequest(&boot, image) == KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_NO_SPACE,
            "disk space refusal status");
    cloneError = ENOTSUP;
    require(prepareRequest(&boot, image) == KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_UNUSABLE,
            "growth unsupported status");
    cloneError = 0;

    fs::resize_file(diskPath, 1);
    require(prepareRequest(&boot, image) == KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_UNUSABLE,
            "foreign layout refusal status");
    require(fs::file_size(diskPath) == 1);
}

void imagePreflightRefusesADifferentDataLayout()
{
    const uml::testing::ScratchSubdirectory scratch {"image-layout.XXXXXX"};
    const auto imagePath = scratch.path() / "image.erofs";
    require(static_cast<bool>(std::ofstream {imagePath}));
    for (const unsigned diskLayout : {2U, 3U}) {
        const auto diskPath = scratch.path() / (std::to_string(diskLayout) + ".img");
        auto boot = imageRequest(imagePath.c_str(), diskPath.c_str());
        boot.data_layout = diskLayout;
        boot.data_gib = 16;
        std::optional<ImageRequest> image;
        require(prepareRequest(&boot, image) == 0);
        boot.data_layout = diskLayout == 2U ? 3U : 2U;
        for (const unsigned gib : {16U, 32U}) {
            boot.data_gib = gib;
            require(prepareRequest(&boot, image) ==
                    KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_LAYOUT_MISMATCH,
                    "data layout mismatch status");
            require(fs::file_size(diskPath) == 16U * uml::android::gibibyte);
        }
    }
}

} // namespace

/* The preflight creates the disk normally. Only the requested growth fails. */
extern "C" int fclonefileat(int, int, const char*, uint32_t)
{
    require(cloneError != 0, "unexpected clone in the image boot test");
    errno = cloneError;
    return -1;
}

int main()
{
    static constexpr uml::testing::NamedTest tests[] = {
        {"a-runtime-with-no-kernel-is-a-damaged-system", aRuntimeWithNoKernelIsADamagedSystem},
        {"a-gadget-run-charges-pending-preparation-without-waiting-for-it",
         aGadgetRunChargesPendingPreparationWithoutWaitingForIt},
        {"a-request-is-of-the-shape-its-paths-fill-in",
         aRequestIsOfTheShapeItsPathsFillIn},
        {"a-request-that-ends-before-the-image-fields-states-none",
         aRequestThatEndsBeforeTheImageFieldsStatesNone},
        {"the-layout-is-the-documented-one", theLayoutIsTheDocumentedOne},
        {"every-wrong-combination-of-shapes-is-refused-and-says-why",
         everyWrongCombinationOfShapesIsRefusedAndSaysWhy},
        {"a-complete-image-request-is-read", aCompleteImageRequestIsRead},
        {"a-path-the-command-line-cannot-carry-is-refused-by-name",
         aPathTheCommandLineCannotCarryIsRefusedByName},
        {"both-disks-are-required", bothDisksAreRequired},
        {"an-init-is-an-absolute-path-the-command-line-carries",
         anInitIsAnAbsolutePathTheCommandLineCarries},
        {"a-capacity-outside-the-range-is-refused",
         aCapacityOutsideTheRangeIsRefused},
        {"one-file-is-not-two-disks", oneFileIsNotTwoDisks},
        {"the-image-and-the-seed-must-exist", theImageAndTheSeedMustExist},
        {"every-shorter-request-is-read-within-its-own-bytes",
         everyShorterRequestIsReadWithinItsOwnBytes},
        {"a-request-that-ends-before-a-session-record-never-reads-it",
         aRequestThatEndsBeforeASessionRecordNeverReadsIt},
        {"an-optional-field-left-out-of-a-full-request-is-the-default",
         anOptionalFieldLeftOutOfAFullRequestIsTheDefault},
        {"the-session-record-is-never-one-of-the-disks",
         theSessionRecordIsNeverOneOfTheDisks},
        {"a-session-record-is-not-a-disk-through-another-name-of-a-file-not-there-yet",
         aSessionRecordIsNotADiskThroughAnotherNameOfAFileNotThereYet},
        {"a-session-record-that-differs-in-case-is-a-disk-once-the-disk-is-made",
         aSessionRecordThatDiffersInCaseIsADiskOnceTheDiskIsMade},
        {"a-dot-dot-after-a-link-is-the-parent-of-where-the-link-leads",
         aDotDotAfterALinkIsTheParentOfWhereTheLinkLeads},
        {"a-dot-dot-after-a-link-to-a-directory-of-the-same-parent-is-still-the-disk",
         aDotDotAfterALinkToADirectoryOfTheSameParentIsStillTheDisk},
        {"resolving-a-path-is-bounded", resolvingAPathIsBounded},
        {"request-files-inside-the-stage-are-refused-before-recovery",
         requestFilesInsideTheStageAreRefusedBeforeRecovery},
        {"the-kernel-arguments-name-the-three-disks-in-order",
         theKernelArgumentsNameTheThreeDisksInOrder},
        {"image-preflight-reports-the-run-status", imagePreflightReportsTheRunStatus},
        {"image-preflight-refuses-a-different-data-layout",
         imagePreflightRefusesADifferentDataLayout},
    };
    return uml::testing::runNamedTests(tests);
}
