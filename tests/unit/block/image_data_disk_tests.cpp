// SPDX-License-Identifier: GPL-2.0-or-later

#include "image_data_disk.hpp"
#include "require.hpp"
#include "scratch_directory.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdarg>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <iterator>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/clonefile.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <signal.h>
#include <unistd.h>

namespace {

namespace android = uml::android;
namespace block = uml::block;
namespace fs = std::filesystem;
using uml::testing::require;
using uml::testing::requireThrows;

constexpr std::uint64_t sectorSize = android::sectorSize;
constexpr std::uint64_t mebibyte = android::mebibyte;
constexpr std::uint64_t gibibyte = android::gibibyte;
/* The golden files (tests/tooling/rootfs/steam_data_disk_golden.py): the first
 * 34 sectors of a disk, its last sector, and the marker. */
constexpr std::size_t headSectors = 34;
constexpr std::size_t headBytes = headSectors * sectorSize;
constexpr std::size_t goldenBytes = headBytes + sectorSize + 27;
/* Where the partition's payload starts, and a place past the marker. */
constexpr std::uint64_t payloadStart = 2048U * sectorSize;
constexpr std::uint64_t sentinelOffset = payloadStart + 8192U;

int cloneError = 0;
bool failFullSync = false;
bool failPublication = false;
bool failDirectorySync = false;
bool rejectCreatingCalls = false;
unsigned creatingCalls = 0;

bool failCreatingCall()
{
	if (!rejectCreatingCalls)
		return false;
	++creatingCalls;
	errno = ENOSPC;
	return true;
}
bool testLinkFallback = false;
fs::path failParentOpen;
fs::path lateOpenPath;

int writesBeforeNoSpace = -1;

template<typename Operation>
void requireDiskFailure(block::ImageDataDiskFailure failure, Operation operation)
{
	try {
		operation();
	} catch (const block::ImageDataDiskError &error) {
		require(error.failure == failure, "wrong data disk failure class");
		return;
	}
	require(false, "disk preparation accepted");
}

std::vector<std::byte> readFile(const fs::path &path, std::uint64_t offset,
				std::size_t count)
{
	const android::File file(path);
	std::vector<std::byte> bytes(count);
	file.read(offset, bytes);
	return bytes;
}

void writeBytes(const fs::path &path, std::uint64_t offset,
		std::span<const std::byte> bytes)
{
	const int descriptor = open(path.c_str(), O_WRONLY);
	require(descriptor >= 0);
	android::writeAll(descriptor, offset, bytes);
	require(close(descriptor) == 0);
}

void flipByte(const fs::path &path, std::uint64_t offset)
{
	auto byte = readFile(path, offset, 1);
	byte[0] ^= std::byte{0x01};
	writeBytes(path, offset, byte);
}

std::uint64_t allocatedBytes(const fs::path &path)
{
	struct stat details {};
	require(stat(path.c_str(), &details) == 0);
	return static_cast<std::uint64_t>(details.st_blocks) * 512U;
}

/* A sparse disk's length, extent offsets and every byte outside its holes. */
auto diskBytes(const fs::path &path)
{
	const std::unique_ptr<std::FILE, decltype(&std::fclose)> stream{
		std::fopen(path.c_str(), "rb"), std::fclose};
	require(stream != nullptr);
	const int descriptor = fileno(stream.get());
	const auto size = static_cast<off_t>(fs::file_size(path));
	std::vector<std::pair<off_t, std::vector<std::byte>>> extents;
	for (off_t offset = 0; offset < size;) {
		const off_t data = lseek(descriptor, offset, SEEK_DATA);
		if (data == -1) {
			require(errno == ENXIO);
			break;
		}
		const off_t hole = lseek(descriptor, data, SEEK_HOLE);
		require(data >= offset && hole > data && hole <= size);
		require(hole - data <= static_cast<off_t>(8U * mebibyte));
		extents.emplace_back(data, readFile(path, data, hole - data));
		offset = hole;
	}
	struct stat details {};
	require(fstat(descriptor, &details) == 0);
	return std::tuple{size, details.st_ino, details.st_mtimespec.tv_sec,
			  details.st_mtimespec.tv_nsec, std::move(extents)};
}

std::size_t entryCount(const fs::path &directory)
{
	return static_cast<std::size_t>(std::distance(
		fs::directory_iterator(directory), fs::directory_iterator{}));
}

std::vector<std::byte> bytesOf(std::string_view text)
{
	const auto span = std::as_bytes(std::span{text.data(), text.size()});
	return {span.begin(), span.end()};
}

std::vector<std::byte> readGolden(const fs::path &directory, unsigned gib)
{
	const auto path = directory / ("steam-" + std::to_string(gib) + "gib.bin");
	const android::File file(path);
	require(file.size() == goldenBytes, "the golden file has the wrong size");
	std::vector<std::byte> bytes(goldenBytes);
	file.read(0, bytes);
	return bytes;
}

android::Guid guidAt(std::span<const std::byte> bytes, std::size_t offset)
{
	android::Guid guid;
	for (std::size_t index = 0; index < 16; ++index)
		guid.bytes[index] = std::to_integer<std::uint8_t>(bytes[offset + index]);
	return guid;
}

/* The fields of a golden file that two disks of one size do not share: both
 * headers' CRCs and disk identifiers, the entries' CRC and the partition's
 * identifier (steam_data_disk_golden.py names the same ones). */
void maskIdentity(std::vector<std::byte> &golden)
{
	const auto zero = [&](std::size_t offset, std::size_t length) {
		std::fill_n(golden.begin() + static_cast<std::ptrdiff_t>(offset),
			    length, std::byte{});
	};
	for (const std::size_t header : {std::size_t{sectorSize}, headBytes}) {
		zero(header + 16, 4);
		zero(header + 56, 16);
		zero(header + 88, 4);
	}
	zero(2U * sectorSize + 16, 16);
}

/* The head, the last sector and the marker of the disk at `path`, in the order
 * of a golden file. */
std::vector<std::byte> goldenOf(const fs::path &path)
{
	const auto size = static_cast<std::uint64_t>(fs::file_size(path));
	auto bytes = readFile(path, 0, headBytes);
	const auto backup = readFile(path, size - sectorSize, sectorSize);
	bytes.insert(bytes.end(), backup.begin(), backup.end());
	const auto marker = readFile(path, block::imageDataMarkerOffset,
				     block::imageDataMarker.size());
	bytes.insert(bytes.end(), marker.begin(), marker.end());
	return bytes;
}

/* The capacities that have a golden file: the smallest and the default, the
 * two sides of the protective MBR's cylinder limit (a disk under about 8 GiB
 * carries real end addresses, a larger one the saturated ones), and the two
 * largest, the second of which fills the 32-bit sector count. */
constexpr std::array<unsigned, 6> goldenSizes{4U, 7U, 8U, 32U, 2047U, 2048U};

/* The metadata the runtime builds, for the identifiers of the golden file that
 * boot.py's writer made, is that file's metadata to the byte. */
void testGolden(const fs::path &goldenDirectory)
{
	require(block::imageDataMarkerOffset == payloadStart + 1024U);
	for (const unsigned gib : goldenSizes) {
		const auto golden = readGolden(goldenDirectory, gib);
		const auto image = block::imageDataGpt(
			gib, guidAt(golden, sectorSize + 56),
			guidAt(golden, 2U * sectorSize + 16));
		require(image.diskBytes == gib * gibibyte);
		require(std::equal(image.protectiveMbr.begin(),
				   image.protectiveMbr.end(), golden.begin()),
			"protective MBR");
		require(std::equal(image.primaryHeader.begin(),
				   image.primaryHeader.end(),
				   golden.begin() + sectorSize),
			"primary header");
		require(std::equal(image.entries.begin(), image.entries.end(),
				   golden.begin() + 2U * sectorSize),
			"entries");
		require(std::equal(image.backupHeader.begin(),
				   image.backupHeader.end(),
				   golden.begin() + headBytes),
			"backup header");
		require(image.entries.size() == (headSectors - 2U) * sectorSize);
		require(bytesOf(block::imageDataMarker) ==
			std::vector<std::byte>(golden.begin() + headBytes + sectorSize,
					       golden.end()),
			"marker");
	}
	/* A capacity outside what boot.py makes is refused. */
	const android::Guid guid {};
	for (const unsigned gib : {0U, 3U, 2049U})
		requireThrows([&] { (void)block::imageDataGpt(gib, guid, guid); });
}

/* A disk the runtime makes is the golden file's disk, apart from the
 * identifiers, and its tables are what they say. */
void testCreate(const fs::path &goldenDirectory, const fs::path &directory)
{
	const auto path = directory / "data.img";
	auto prepared = block::prepareImageDataDisk(path, 4);
	require(prepared.change == block::DiskChange::created &&
		prepared.capacityGiB == 4);
	require(block::validateImageDataDisk(path) == 4);
	require(fs::file_size(path) == 4U * gibibyte);
	/* Only the tables and the marker are written. */
	require(allocatedBytes(path) < 8U * mebibyte);
	struct stat details {};
	require(stat(path.c_str(), &details) == 0);
	require((details.st_mode & 0077U) == 0);
	require(entryCount(directory) == 1);

	auto made = goldenOf(path);
	auto golden = readGolden(goldenDirectory, 4);
	maskIdentity(made);
	maskIdentity(golden);
	require(made == golden, "the disk differs from boot.py's");
	/* The backup entries are the primary's, byte for byte. */
	require(readFile(path, 2U * sectorSize, 32U * sectorSize) ==
		readFile(path, 4U * gibibyte - 33U * sectorSize, 32U * sectorSize));
	/* The partition's payload holds nothing but the marker. */
	require(readFile(path, payloadStart, 1024) ==
		std::vector<std::byte>(1024));
	require(readFile(path, payloadStart + 2048U, 4096) ==
		std::vector<std::byte>(4096));

	/* The identifiers are random version 4 GUIDs, one set to a disk. */
	const auto identifiers = [](const fs::path &disk) {
		const auto head = readFile(disk, 0, headBytes);
		return std::pair{guidAt(head, sectorSize + 56),
				 guidAt(head, 2U * sectorSize + 16)};
	};
	const auto [diskGuid, partitionGuid] = identifiers(path);
	for (const auto &guid : {diskGuid, partitionGuid}) {
		require((guid.bytes[7] & 0xf0U) == 0x40U, "version 4");
		require((guid.bytes[8] & 0xc0U) == 0x80U, "variant 1");
	}
	require(diskGuid != partitionGuid);
	const auto second = directory / "second.img";
	(void)block::prepareImageDataDisk(second, 4);
	const auto [secondDisk, secondPartition] = identifiers(second);
	require(diskGuid != secondDisk && partitionGuid != secondPartition);
	fs::remove(second);

	/* A request of 0 is the default capacity. */
	const auto standard = directory / "standard.img";
	prepared = block::prepareImageDataDisk(standard, 0);
	require(prepared.change == block::DiskChange::created &&
		prepared.capacityGiB == block::imageDataDefaultGiB &&
		block::imageDataDefaultGiB == 32);
	require(fs::file_size(standard) == 32U * gibibyte);
	made = goldenOf(standard);
	golden = readGolden(goldenDirectory, 32);
	maskIdentity(made);
	maskIdentity(golden);
	require(made == golden, "the 32 GiB disk differs from boot.py's");
	fs::remove(standard);

	/* A path that cannot be named in a UBD argument, and a capacity the disk
	 * cannot have, make nothing. */
	for (const char *name : {"a,b.img", "a b.img", "a:b.img"})
		requireThrows([&] { (void)block::prepareImageDataDisk(directory / name, 4); });
	for (const std::uint32_t gib : {3U, 2049U})
		requireThrows([&] { (void)block::prepareImageDataDisk(directory / "other.img", gib); });
	require(entryCount(directory) == 1);

	/* It is never replaced, nor created through a link. */
	const auto before = readFile(path, 0, 2 * mebibyte);
	requireThrows<std::system_error>([&] {
		block::createDisk(block::imageDataDiskKind(), path, 6);
	});
	require(readFile(path, 0, 2 * mebibyte) == before);
	const auto link = directory / "link.img";
	fs::create_symlink(path, link);
	requireThrows([&] { (void)block::validateImageDataDisk(link); });
	requireThrows([&] { (void)block::prepareImageDataDisk(link, 4); });
	requireThrows<std::system_error>([&] {
		block::createDisk(block::imageDataDiskKind(), link, 4);
	});
	fs::remove(link);
	require(entryCount(directory) == 1);
	fs::remove(path);
}

/* A disk the runtime makes at every capacity that has a golden file is that
 * file's disk, apart from the identifiers, however large, and costs the same. */
void testCreateAtEverySize(const fs::path &goldenDirectory,
			   const fs::path &directory)
{
	const auto path = directory / "data.img";
	for (const unsigned gib : goldenSizes) {
		const auto prepared = block::prepareImageDataDisk(path, gib);
		require(prepared.change == block::DiskChange::created &&
			prepared.capacityGiB == gib);
		require(block::validateImageDataDisk(path) == gib);
		require(fs::file_size(path) == gib * gibibyte);
		require(allocatedBytes(path) < 8U * mebibyte);
		auto made = goldenOf(path);
		auto golden = readGolden(goldenDirectory, gib);
		maskIdentity(made);
		maskIdentity(golden);
		require(made == golden, "a disk differs from boot.py's");
		/* The backup entries are the primary's, byte for byte. */
		require(readFile(path, 2U * sectorSize, 32U * sectorSize) ==
			readFile(path, gib * gibibyte - 33U * sectorSize, 32U * sectorSize));
		fs::remove(path);
	}
	require(entryCount(directory) == 0);
}

/* A disk grows to the largest capacity in steps, each of them valid, and keeps
 * its identifiers and what the guest wrote. */
void testGrowToTheLargest(const fs::path &directory)
{
	const auto path = directory / "data.img";
	(void)block::prepareImageDataDisk(path, 4);
	const auto identifiers = readFile(path, 0, headBytes);
	const auto sentinel = bytesOf("the guest wrote this file's data");
	writeBytes(path, sentinelOffset, sentinel);
	unsigned before = 4;
	for (const unsigned gib : {7U, 8U, 100U, 2047U, 2048U}) {
		const auto prepared = block::prepareImageDataDisk(path, gib);
		require(prepared.change == block::DiskChange::grown &&
			prepared.capacityGiB == gib);
		require(block::validateImageDataDisk(path) == gib);
		require(fs::file_size(path) == gib * gibibyte);
		require(allocatedBytes(path) < 8U * mebibyte);
		const auto grown = readFile(path, 0, headBytes);
		require(guidAt(grown, sectorSize + 56) == guidAt(identifiers, sectorSize + 56));
		require(guidAt(grown, 2U * sectorSize + 16) ==
			guidAt(identifiers, 2U * sectorSize + 16));
		require(readFile(path, sentinelOffset, sentinel.size()) == sentinel);
		require(readFile(path, before * gibibyte - 33U * sectorSize,
				 33U * sectorSize) == std::vector<std::byte>(33U * sectorSize));
		before = gib;
	}
	/* Nothing is larger, and nothing smaller is made. */
	requireThrows<std::invalid_argument>(
		[&] { (void)block::prepareImageDataDisk(path, 2049); });
	require(block::prepareImageDataDisk(path, 4).change == block::DiskChange::none);
	require(block::validateImageDataDisk(path) == 2048);
	fs::remove(path);
}

/* An existing disk is a disk of this layout or an error, and a start never
 * rewrites it. */
void testValidation(const fs::path &directory)
{
	const auto path = directory / "data.img";
	(void)block::prepareImageDataDisk(path, 4);
	/* Any byte of the metadata that changes makes it another layout. */
	const std::uint64_t size = 4U * gibibyte;
	for (const std::uint64_t offset :
	     {std::uint64_t{450}, std::uint64_t{510}, sectorSize + 20U,
	      sectorSize + 40U, sectorSize + 48U, sectorSize + 56U,
	      sectorSize + 88U, 2U * sectorSize + 4U, 2U * sectorSize + 16U,
	      2U * sectorSize + 32U, 2U * sectorSize + 40U, 2U * sectorSize + 56U,
	      2U * sectorSize + 100U, 3U * sectorSize + 4U,
	      size - 33U * sectorSize + 5U, size - sectorSize + 20U,
	      size - sectorSize + 56U}) {
		flipByte(path, offset);
		requireThrows<std::invalid_argument>(
			[&] { (void)block::validateImageDataDisk(path); },
			"a damaged table was accepted");
		requireDiskFailure(block::ImageDataDiskFailure::unusable,
			[&] { (void)block::prepareImageDataDisk(path, 8); });
		require(fs::file_size(path) == size);
		flipByte(path, offset);
		require(block::validateImageDataDisk(path) == 4);
	}
	/* The payload is the guest's: nothing in it is the host's to check. */
	flipByte(path, block::imageDataMarkerOffset);
	flipByte(path, payloadStart + 100U);
	require(block::validateImageDataDisk(path) == 4);

	/* Another layout: a table of one partition from 2 MiB, as another tool may
	 * have made. The disk is left as it is. */
	const auto other = directory / "other.img";
	{
		const int descriptor = open(other.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
		require(descriptor >= 0);
		require(ftruncate(descriptor, static_cast<off_t>(size)) == 0);
		const auto reference = block::imageDataGpt(
			4, android::parseGuid("0fc63daf-8483-4772-8e79-3d69d8477de4"),
			android::parseGuid("0fc63daf-8483-4772-8e79-3d69d8477de5"));
		const android::GptPartition partition {
			.name = "kernarium-data",
			.offset = 4096U * sectorSize,
			.size = (size / sectorSize - 34U - 4096U) * sectorSize,
			.type = android::parseGuid("0fc63daf-8483-4772-8e79-3d69d8477de4"),
			.unique = android::parseGuid("0fc63daf-8483-4772-8e79-3d69d8477de5"),
		};
		const auto table = android::buildGpt(size, 128,
			android::parseGuid("0fc63daf-8483-4772-8e79-3d69d8477de4"),
			std::span{&partition, 1});
		require(table.entries != reference.entries);
		android::writeGpt(descriptor, table);
		require(close(descriptor) == 0);
	}
	const auto otherBytes = diskBytes(other);
	requireThrows<std::invalid_argument>(
		[&] { (void)block::validateImageDataDisk(other); });
	requireDiskFailure(block::ImageDataDiskFailure::unusable,
		[&] { (void)block::prepareImageDataDisk(other, 0); });
	requireDiskFailure(block::ImageDataDiskFailure::unusable,
		[&] { (void)block::prepareImageDataDisk(other, 64); });
	require(diskBytes(other) == otherBytes);
	fs::remove(other);

	if (geteuid() != 0) {
		const auto before = diskBytes(path);
		fs::permissions(path, fs::perms::none);
		requireDiskFailure(block::ImageDataDiskFailure::unusable,
			[&] { (void)block::prepareImageDataDisk(path, 4); });
		fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write);
		require(diskBytes(path) == before);
	}

	/* Not a disk of a whole number of GiB, a file of zeros, a disk with no
	 * table, a directory, a missing file. */
	const auto odd = directory / "odd.img";
	{
		const int descriptor = open(odd.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
		require(descriptor >= 0);
		require(ftruncate(descriptor, static_cast<off_t>(size + 512U)) == 0);
		require(close(descriptor) == 0);
		requireThrows<std::invalid_argument>(
			[&] { (void)block::validateImageDataDisk(odd); });
		require(truncate(odd.c_str(), static_cast<off_t>(size)) == 0);
		requireThrows<std::invalid_argument>(
			[&] { (void)block::validateImageDataDisk(odd); });
		requireDiskFailure(block::ImageDataDiskFailure::unusable,
			[&] { (void)block::prepareImageDataDisk(odd, 0); });
		fs::remove(odd);
	}
	requireThrows<std::invalid_argument>(
		[&] { (void)block::validateImageDataDisk(directory); });
	requireThrows<std::invalid_argument>(
		[&] { (void)block::validateImageDataDisk(directory / "missing.img"); });

	/* A disk of the layout that meets the request is not touched at all. */
	struct stat before {};
	require(stat(path.c_str(), &before) == 0);
	const auto head = readFile(path, 0, 2 * mebibyte);
	for (const std::uint32_t gib : {0U, 4U, 4U}) {
		const auto prepared = block::prepareImageDataDisk(path, gib);
		require(prepared.change == block::DiskChange::none &&
			prepared.capacityGiB == 4);
	}
	struct stat after {};
	require(stat(path.c_str(), &after) == 0);
	require(after.st_ino == before.st_ino &&
		after.st_mtimespec.tv_sec == before.st_mtimespec.tv_sec &&
		after.st_mtimespec.tv_nsec == before.st_mtimespec.tv_nsec);
	require(readFile(path, 0, 2 * mebibyte) == head);
	require(entryCount(directory) == 1);
	fs::remove(path);
}

class LockHolder final {
public:
	explicit LockHolder(const fs::path &path)
		: descriptor_(open(path.c_str(), O_RDWR))
	{
		require(descriptor_ >= 0);
		struct flock lock {};
		lock.l_type = F_WRLCK;
		lock.l_whence = SEEK_SET;
		/* The kernel's lock on a guest's disk is an open file description
		 * lock, so a holder in this process counts. */
		require(fcntl(descriptor_, F_OFD_SETLK, &lock) == 0);
	}
	~LockHolder() { (void)close(descriptor_); }
	LockHolder(const LockHolder &) = delete;
	LockHolder &operator=(const LockHolder &) = delete;

private:
	int descriptor_;
};

/* A disk only grows: its identifiers, its marker and what the guest wrote stay,
 * the old backup tables are cleared, and a disk in use is not touched. */
void testGrow(const fs::path &directory)
{
	const auto path = directory / "data.img";
	(void)block::prepareImageDataDisk(path, 4);
	const auto identifiers = readFile(path, 0, headBytes);
	const auto sentinel = bytesOf("the guest wrote this file's data");
	writeBytes(path, sentinelOffset, sentinel);
	/* A formatted partition has no marker; the host never writes one back. */
	std::vector<std::byte> cleared(block::imageDataMarker.size());
	writeBytes(path, block::imageDataMarkerOffset, cleared);

	/* A disk a guest holds open is refused even when it already fits. */
	const auto before = diskBytes(path);
	{
		const LockHolder holder{path};
		requireDiskFailure(block::ImageDataDiskFailure::unusable,
			[&] { (void)block::prepareImageDataDisk(path, 8); });
		requireDiskFailure(block::ImageDataDiskFailure::unusable,
			[&] { (void)block::prepareImageDataDisk(path, 4); });
	}
	require(diskBytes(path) == before);
	/* A capacity past the range is refused and the disk stays. */
	requireThrows<std::invalid_argument>(
		[&] { (void)block::prepareImageDataDisk(path, 2049); });
	require(block::validateImageDataDisk(path) == 4);

	const auto prepared = block::prepareImageDataDisk(path, 8);
	require(prepared.change == block::DiskChange::grown &&
		prepared.capacityGiB == 8);
	require(block::validateImageDataDisk(path) == 8);
	require(fs::file_size(path) == 8U * gibibyte);
	require(allocatedBytes(path) < 8U * mebibyte);
	require(entryCount(directory) == 1);
	/* The same two identifiers, and a table that ends where the disk does. */
	const auto grown = readFile(path, 0, headBytes);
	require(guidAt(grown, sectorSize + 56) == guidAt(identifiers, sectorSize + 56));
	require(guidAt(grown, 2U * sectorSize + 16) ==
		guidAt(identifiers, 2U * sectorSize + 16));
	require(readFile(path, sentinelOffset, sentinel.size()) == sentinel);
	require(readFile(path, block::imageDataMarkerOffset, cleared.size()) == cleared);
	/* What was the old backup now lies inside the partition, cleared. */
	require(readFile(path, 4U * gibibyte - 33U * sectorSize, 33U * sectorSize) ==
		std::vector<std::byte>(33U * sectorSize));

	/* Never smaller, and a smaller request is no error. */
	for (const std::uint32_t gib : {0U, 4U, 7U, 8U}) {
		const auto kept = block::prepareImageDataDisk(path, gib);
		require(kept.change == block::DiskChange::none &&
			kept.capacityGiB == 8);
	}
	require(fs::file_size(path) == 8U * gibibyte);
	fs::remove(path);
}

/* Where a volume cannot clone, a disk grows in place; here, where it can, the
 * same step is asked for by name. It is the clone path's disk: the same
 * identifiers and tables, the payload kept, the old backup cleared. */
void testGrowInPlace(const fs::path &directory)
{
	const auto path = directory / "data.img";
	(void)block::prepareImageDataDisk(path, 4);
	const auto identifiers = readFile(path, 0, headBytes);
	const auto sentinel = bytesOf("the guest wrote this file's data");
	writeBytes(path, sentinelOffset, sentinel);
	/* A copy of the disk, grown the usual way, is what the in-place grow of the
	 * original must equal in every byte the writer owns. */
	const auto reference = directory / "reference.img";
	const bool cloned = clonefile(path.c_str(), reference.c_str(), 0) == 0;
	const auto kind = block::imageDataDiskKind();

	{
		const LockHolder holder{path};
		requireThrows<std::runtime_error>(
			[&] { block::growDiskInPlace(kind, path, 8); });
		require(fs::file_size(path) == 4U * gibibyte);
	}
	for (const std::uint32_t gib : {0U, 3U, 4U})
		requireThrows<std::invalid_argument>(
			[&] { block::growDiskInPlace(kind, path, gib); });
	requireThrows<std::invalid_argument>(
		[&] { block::growDiskInPlace(kind, path, 2049); });
	require(fs::file_size(path) == 4U * gibibyte);

	block::growDiskInPlace(kind, path, 8);
	require(block::validateImageDataDisk(path) == 8);
	require(fs::file_size(path) == 8U * gibibyte);
	require(allocatedBytes(path) < 8U * mebibyte);
	const auto grown = readFile(path, 0, headBytes);
	require(guidAt(grown, sectorSize + 56) == guidAt(identifiers, sectorSize + 56));
	require(guidAt(grown, 2U * sectorSize + 16) ==
		guidAt(identifiers, 2U * sectorSize + 16));
	require(readFile(path, sentinelOffset, sentinel.size()) == sentinel);
	require(readFile(path, 4U * gibibyte - 33U * sectorSize, 33U * sectorSize) ==
		std::vector<std::byte>(33U * sectorSize));
	if (cloned) {
		/* The same disk grown on a clone: the head, the tail and the cleared old
		 * backup are the same bytes. */
		block::growDisk(kind, reference, 8);
		require(fs::file_size(reference) == fs::file_size(path));
		require(readFile(reference, 0, headBytes) == grown);
		require(readFile(reference, 8U * gibibyte - 34U * sectorSize,
				 34U * sectorSize) ==
			readFile(path, 8U * gibibyte - 34U * sectorSize, 34U * sectorSize));
		require(readFile(reference, 4U * gibibyte - 33U * sectorSize,
				 33U * sectorSize) ==
			std::vector<std::byte>(33U * sectorSize));
		fs::remove(reference);
	}
	/* And once more, from a disk that has already grown. */
	block::growDiskInPlace(kind, path, 12);
	require(block::validateImageDataDisk(path) == 12);
	require(readFile(path, sentinelOffset, sentinel.size()) == sentinel);
	require(entryCount(directory) == 1);

	fs::remove(path);
}

/* A grow that cannot make its clone for any reason but a volume that has none
 * fails and leaves the disk as it was, instead of rewriting it in place, where
 * an interruption leaves tables that fail validation. A directory the process
 * cannot write to is such a reason. */
void testGrowThatCannotCloneLeavesTheDisk(const fs::path &directory)
{
	if (geteuid() == 0) {
		std::fputs("skipped: root writes to any directory\n", stderr);
		return;
	}
	const auto path = directory / "data.img";
	(void)block::prepareImageDataDisk(path, 4);
	const auto head = readFile(path, 0, 2 * mebibyte);
	const auto tail = readFile(path, 4U * gibibyte - 2U * mebibyte, 2 * mebibyte);
	struct stat before {};
	require(stat(path.c_str(), &before) == 0);
	require(chmod(directory.c_str(), 0500) == 0);
	bool refused = false;
	try {
		(void)block::prepareImageDataDisk(path, 8);
	} catch (const block::ImageDataDiskError &error) {
		refused = error.failure == block::ImageDataDiskFailure::unusable;
	} catch (...) {
		(void)chmod(directory.c_str(), 0700);
		throw;
	}
	const auto restore = chmod(directory.c_str(), 0700);
	require(restore == 0);
	require(refused, "a grow that cannot clone was not refused");
	struct stat after {};
	require(stat(path.c_str(), &after) == 0);
	require(after.st_ino == before.st_ino && after.st_size == before.st_size &&
		after.st_mtimespec.tv_sec == before.st_mtimespec.tv_sec &&
		after.st_mtimespec.tv_nsec == before.st_mtimespec.tv_nsec);
	require(readFile(path, 0, 2 * mebibyte) == head);
	require(readFile(path, 4U * gibibyte - 2U * mebibyte, 2 * mebibyte) == tail);
	require(block::validateImageDataDisk(path) == 4);
	require(entryCount(directory) == 1);
	/* The same disk grows once it can be cloned. */
	require(block::prepareImageDataDisk(path, 8).change == block::DiskChange::grown);
	fs::remove(path);
}

void testVolumeWithoutCloningRefusesGrowth(const fs::path &directory)
{
	const auto path = directory / "data.img";
	cloneError = ENOTSUP;
	require(block::prepareImageDataDisk(path, 4).change == block::DiskChange::created);
	writeBytes(path, sentinelOffset, bytesOf("saved guest data"));
	const auto before = diskBytes(path);
	requireDiskFailure(block::ImageDataDiskFailure::unusable,
		[&] { (void)block::prepareImageDataDisk(path, 8); });
	cloneError = 0;
	require(diskBytes(path) == before);
	require(entryCount(directory) == 1);
}

void testOutOfSpaceLeavesTheDisk(const fs::path &directory)
{
	const auto path = directory / "data.img";
	writesBeforeNoSpace = 2;
	requireDiskFailure(block::ImageDataDiskFailure::noSpace,
		[&] { (void)block::prepareImageDataDisk(path, 4); });
	require(writesBeforeNoSpace == -1 && entryCount(directory) == 0);

	(void)block::prepareImageDataDisk(path, 4);
	writeBytes(path, sentinelOffset, bytesOf("saved guest data"));
	const auto before = diskBytes(path);
	/* Allow two writes to the clone before the next one runs out of space. */
	writesBeforeNoSpace = 2;
	requireDiskFailure(block::ImageDataDiskFailure::noSpace,
		[&] { (void)block::prepareImageDataDisk(path, 8); });
	require(writesBeforeNoSpace == -1 && entryCount(directory) == 1);
	require(diskBytes(path) == before);

	cloneError = EDQUOT;
	requireDiskFailure(block::ImageDataDiskFailure::noSpace,
		[&] { (void)block::prepareImageDataDisk(path, 8); });
	cloneError = 0;
	require(diskBytes(path) == before);
}

void testImageLayout(const fs::path &directory)
{
	for (const unsigned diskLayout : {2U, 3U}) {
		const auto path = directory / (std::to_string(diskLayout) + ".img");
		const unsigned otherLayout = diskLayout == 2U ? 3U : 2U;
		require(block::prepareImageDataDisk(path, 4, diskLayout).change ==
			block::DiskChange::created);
		writeBytes(path, sentinelOffset, bytesOf("saved guest data"));
		const auto original = diskBytes(path);
		for (const unsigned gib : {4U, 8U}) {
			try {
				(void)block::prepareImageDataDisk(path, gib, otherLayout);
				require(false, "disk for another image layout was accepted");
			} catch (const block::ImageDataDiskError &error) {
				require(error.failure == block::ImageDataDiskFailure::layoutMismatch);
				const std::string_view message = error.what();
				require(message.find("disk layout " +
					std::to_string(diskLayout)) != std::string_view::npos,
					"disk layout mismatch reason");
				require(message.find("image layout " +
					std::to_string(otherLayout)) != std::string_view::npos,
					"image layout mismatch reason");
			}
			require(diskBytes(path) == original);
		}
		require(block::prepareImageDataDisk(path, 4, diskLayout).change ==
			block::DiskChange::none);
		require(diskBytes(path) == original);
		require(block::prepareImageDataDisk(path, 8, diskLayout).change ==
			block::DiskChange::grown);
		require(block::validateImageDataDisk(path, diskLayout) == 8);

		flipByte(path, fs::file_size(path) - sectorSize);
		const auto damaged = diskBytes(path);
		requireDiskFailure(block::ImageDataDiskFailure::unusable,
			[&] { (void)block::prepareImageDataDisk(path, 16, otherLayout); });
		require(diskBytes(path) == damaged);
	}
	require(entryCount(directory) == 2);
}

/* The capacity a size states is compared before it is narrowed to 32 bits: a
 * size of 2^32 GiB and more once wrapped into the range. An APFS volume refuses
 * to make a file that large, so the size is tested as the number it is. */
void testCapacityOfSize()
{
	const auto kind = block::imageDataDiskKind();
	for (const std::uint64_t gib : {4ULL, 5ULL, 100ULL, 2047ULL, 2048ULL})
		require(block::capacityOfSize(kind, gib * gibibyte) == gib);
	const std::uint64_t wrap = std::uint64_t{1} << 32;
	for (const std::uint64_t gib :
	     {0ULL, 1ULL, 3ULL, 2049ULL, 4095ULL, wrap, wrap + 4U, wrap + 2048U,
	      2U * wrap + 8U, std::uint64_t{1} << 33,
	      std::numeric_limits<std::uint64_t>::max() / gibibyte})
		requireThrows<std::invalid_argument>(
			[&] { (void)block::capacityOfSize(kind, gib * gibibyte); },
			"a size outside the range was accepted");
	/* Not a whole number of GiB, whatever the size. */
	for (const std::uint64_t bytes :
	     {4U * gibibyte + sectorSize, 4U * gibibyte - 1U, std::uint64_t{0} + 1U,
	      (wrap + 4U) * gibibyte + 1U, std::numeric_limits<std::uint64_t>::max()})
		requireThrows<std::invalid_argument>(
			[&] { (void)block::capacityOfSize(kind, bytes); });
}

void testStageRecovery(const fs::path &directory)
{
	const auto path = directory / "data.img";
	const auto stage = directory / ".data.img.stage";
	const auto abandoned = stage / "disk";
	const auto unrelated = directory / ".data.img.grow.123.0";
	require(block::prepareImageDataDisk(path, 4).change == block::DiskChange::created);
	require(mkdir(stage.c_str(), 0700) == 0);
	require(link(path.c_str(), abandoned.c_str()) == 0);
	const int external = open(unrelated.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0600);
	require(external >= 0 && close(external) == 0);
	const auto before = diskBytes(path);
	require(block::prepareImageDataDisk(path, 4).change == block::DiskChange::none);
	require(!fs::exists(stage) && fs::exists(unrelated));
	require(diskBytes(path) == before);
	struct stat links {};
	require(stat(path.c_str(), &links) == 0 && links.st_nlink == 1);
}

void testKeepNeedsNoDirectoryCreation(const fs::path &directory)
{
	const auto disk = directory / "data.img";
	const auto absent = directory / "absent.img";
	(void)block::prepareImageDataDisk(disk, 4);
	const auto before = diskBytes(disk);
	require(chmod(directory.c_str(), 0500) == 0);
	const auto kept = block::prepareImageDataDisk(disk, 4);
	require(chmod(directory.c_str(), 0700) == 0);
	require(kept.change == block::DiskChange::none);
	require(diskBytes(disk) == before);

	rejectCreatingCalls = true;
	requireDiskFailure(block::ImageDataDiskFailure::noSpace,
		[&] { (void)block::prepareImageDataDisk(absent, 4); });
	require(creatingCalls == 1, "creation must see the injected ENOSPC");
	creatingCalls = 0;
	require(block::prepareImageDataDisk(disk, 0).change == block::DiskChange::none);
	rejectCreatingCalls = false;
	require(creatingCalls == 0, "keeping a disk must not create entries");
	require(diskBytes(disk) == before && entryCount(directory) == 1);
}

void testRecoveryRefusesForeignStageEntries(const fs::path &directory)
{
	const auto disk = directory / "data.img";
	(void)block::prepareImageDataDisk(disk, 4);
	const auto stage = directory / ".data.img.stage";
	require(mkdir(stage.c_str(), 0700) == 0);
	const auto staged = stage / "disk";
	require(link(disk.c_str(), staged.c_str()) == 0);
	const auto extra = stage / "keep";
	const int fd = open(extra.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0600);
	require(fd >= 0 && close(fd) == 0);
	const auto before = diskBytes(disk);
	requireDiskFailure(block::ImageDataDiskFailure::unusable,
		[&] { (void)block::prepareImageDataDisk(disk, 4); });
	require(diskBytes(disk) == before);
	require(fs::exists(extra) && fs::equivalent(disk, staged));
}

void testRefusedPublication(const fs::path &directory)
{
	const auto path = directory / "data.img";
	const auto refuse = [&](unsigned gib) {
		requireDiskFailure(block::ImageDataDiskFailure::unusable,
			[&] { (void)block::prepareImageDataDisk(path, gib); });
	};
	failParentOpen = directory;
	refuse(4);
	require(failParentOpen.empty() && entryCount(directory) == 0);

	failFullSync = true;
	refuse(4);
	require(!failFullSync && entryCount(directory) == 0);

	testLinkFallback = true;
	failPublication = true;
	refuse(4);
	require(!failPublication && entryCount(directory) == 0);
	testLinkFallback = false;

	(void)block::prepareImageDataDisk(path, 4);
	const auto before = diskBytes(path);
	failParentOpen = directory;
	refuse(8);
	require(failParentOpen.empty() && diskBytes(path) == before);
	failFullSync = true;
	refuse(8);
	require(!failFullSync && diskBytes(path) == before);
	failPublication = true;
	refuse(8);
	require(!failPublication && diskBytes(path) == before);
	require(entryCount(directory) == 1);
	failDirectorySync = true;
	require(block::prepareImageDataDisk(path, 8).change == block::DiskChange::grown);
	require(!failDirectorySync && block::validateImageDataDisk(path) == 8);
}

void testLateDiskOpener(const fs::path &directory)
{
	const auto path = directory / "data.img";
	(void)block::prepareImageDataDisk(path, 4);
	const auto saved = bytesOf("saved guest data");
	writeBytes(path, sentinelOffset, saved);
	lateOpenPath = path;
	require(block::prepareImageDataDisk(path, 8).change == block::DiskChange::grown);
	require(lateOpenPath.empty(), "late opener did not run");
	require(readFile(path, sentinelOffset, saved.size()) == saved);
}

/* A file the caller supplied is never a staging file: whatever it is called, a
 * start leaves it as it is. The names a disk was once staged under were
 * ".<disk>.new.<pid>" and ".<disk>.grow.<pid>", and a seed or an image of that
 * name was removed. */
void testStagingNames(const fs::path &directory)
{
	const auto path = directory / "data.img";
	std::vector<fs::path> supplied;
	for (const char *purpose : {"new", "grow"}) {
		const auto name = ".data.img." + std::string{purpose} + "." +
			std::to_string(getpid());
		supplied.push_back(directory / name);
	}
	const auto content = bytesOf("a seed image that is not the disk's to remove");
	for (const auto &file : supplied) {
		const int descriptor = open(file.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
		require(descriptor >= 0);
		android::writeAll(descriptor, 0, content);
		require(close(descriptor) == 0);
	}
	const auto intact = [&] {
		for (const auto &file : supplied) {
			require(fs::exists(file), "a supplied file was removed");
			require(readFile(file, 0, content.size()) == content,
				"a supplied file was changed");
		}
		/* The disk and the two files, and no staging file left behind. */
		require(entryCount(directory) == 3);
	};
	require(block::prepareImageDataDisk(path, 4).change ==
		block::DiskChange::created);
	intact();
	require(block::prepareImageDataDisk(path, 8).change ==
		block::DiskChange::grown);
	require(block::validateImageDataDisk(path) == 8);
	intact();
	/* A failed creation removes only what it staged. */
	requireThrows([&] { (void)block::prepareImageDataDisk(directory / "x,y.img", 4); });
	intact();
	fs::remove(path);
	for (const auto &file : supplied)
		fs::remove(file);
}

} // namespace

extern "C" int fclonefileat(int source, int targetDirectory, const char *target, uint32_t flags)
{
	if (failCreatingCall())
		return -1;
	if (cloneError != 0) {
		errno = cloneError;
		return -1;
	}
	static const auto real = reinterpret_cast<decltype(&fclonefileat)>(
		dlsym(RTLD_NEXT, "fclonefileat"));
	const int result = real(source, targetDirectory, target, flags);
	if (result != 0 || lateOpenPath.empty())
		return result;
	const pid_t child = fork();
	require(child >= 0);
	if (child == 0) {
		const int descriptor = open(lateOpenPath.c_str(), O_RDWR);
		if (descriptor < 0)
			_exit(2);
		struct flock lock {};
		lock.l_type = F_WRLCK;
		lock.l_whence = SEEK_SET;
		if (fcntl(descriptor, F_OFD_SETLK, &lock) == 0) {
			const char overwrite = 'X';
			_exit(pwrite(descriptor, &overwrite, 1, sentinelOffset) == 1 ? 3 : 4);
		}
		_exit(errno == EAGAIN || errno == EACCES ? 0 : 5);
	}
	int status {};
	pid_t waited = 0;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (std::chrono::steady_clock::now() < deadline &&
	       (waited = waitpid(child, &status, WNOHANG)) == 0)
		usleep(1000);
	if (waited == 0) {
		(void)kill(child, SIGKILL);
		const auto reap = std::chrono::steady_clock::now() + std::chrono::seconds(2);
		while (std::chrono::steady_clock::now() < reap &&
		       waitpid(child, &status, WNOHANG) == 0)
			usleep(1000);
	}
	require(waited == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
		"late guest could write to the source of a staged grow");
	lateOpenPath.clear();
	return result;
}

extern "C" int mkdirat(int directory, const char *path, mode_t mode)
{
	if (failCreatingCall())
		return -1;
	static const auto real = reinterpret_cast<decltype(&mkdirat)>(dlsym(RTLD_NEXT, "mkdirat"));
	return real(directory, path, mode);
}

extern "C" int openat(int directory, const char *path, int flags, ...)
{
	static const auto real = reinterpret_cast<decltype(&openat)>(dlsym(RTLD_NEXT, "openat"));
	if ((flags & O_CREAT) == 0)
		return real(directory, path, flags);
	if (failCreatingCall())
		return -1;
	va_list args;
	va_start(args, flags);
	const auto mode = static_cast<mode_t>(va_arg(args, int));
	va_end(args);
	return real(directory, path, flags, mode);
}

extern "C" int open(const char *path, int flags, ...)
{
	if ((flags & O_CREAT) != 0 && failCreatingCall())
		return -1;
	mode_t mode = 0;
	if ((flags & O_CREAT) != 0) {
		va_list args;
		va_start(args, flags);
		mode = static_cast<mode_t>(va_arg(args, int));
		va_end(args);
	}
	if (!failParentOpen.empty() && failParentOpen.native() == path && (flags & O_DIRECTORY)) {
		failParentOpen.clear();
		errno = EIO;
		return -1;
	}
	static const auto real = reinterpret_cast<decltype(&open)>(dlsym(RTLD_NEXT, "open"));
	return real(path, flags, mode);
}

extern "C" int fcntl(int fd, int command, ...)
{
	static const auto real = reinterpret_cast<decltype(&fcntl)>(dlsym(RTLD_NEXT, "fcntl"));
	if (command == F_FULLFSYNC && failFullSync) {
		failFullSync = false;
		errno = EIO;
		return -1;
	}
	if (command == F_FULLFSYNC || command == F_GETFL)
		return real(fd, command);
	va_list args;
	va_start(args, command);
	if (command == F_DUPFD_CLOEXEC || command == F_SETFL) {
		const int argument = va_arg(args, int);
		va_end(args);
		return real(fd, command, argument);
	}
	require(command == F_OFD_SETLK || command == F_GETLK, "unexpected fcntl in disk test");
	auto *argument = va_arg(args, struct flock *);
	va_end(args);
	return real(fd, command, argument);
}

extern "C" int fsync(int fd)
{
	if (failDirectorySync) {
		struct stat info {};
		require(fstat(fd, &info) == 0 && S_ISDIR(info.st_mode));
		failDirectorySync = false;
		errno = EIO;
		return -1;
	}
	static const auto real = reinterpret_cast<decltype(&fsync)>(dlsym(RTLD_NEXT, "fsync"));
	return real(fd);
}

extern "C" int renameatx_np(int from, const char *source, int to, const char *target, unsigned flags)
{
	if (failCreatingCall())
		return -1;
	if (testLinkFallback) {
		errno = ENOTSUP;
		return -1;
	}
	static const auto real = reinterpret_cast<decltype(&renameatx_np)>(dlsym(RTLD_NEXT, "renameatx_np"));
	return real(from, source, to, target, flags);
}

extern "C" int linkat(int from, const char *source, int to, const char *target, int flags)
{
	if (failCreatingCall())
		return -1;
	if (failPublication) {
		failPublication = false;
		errno = EIO;
		return -1;
	}
	static const auto real = reinterpret_cast<decltype(&linkat)>(dlsym(RTLD_NEXT, "linkat"));
	return real(from, source, to, target, flags);
}

extern "C" int renameat(int from, const char *source, int to, const char *target)
{
	if (failCreatingCall())
		return -1;
	if (failPublication) {
		failPublication = false;
		errno = EIO;
		return -1;
	}
	static const auto real = reinterpret_cast<decltype(&renameat)>(dlsym(RTLD_NEXT, "renameat"));
	return real(from, source, to, target);
}

extern "C" ssize_t pwrite(int descriptor, const void *bytes, size_t size, off_t offset)
{
	if (writesBeforeNoSpace == 0) {
		writesBeforeNoSpace = -1;
		errno = ENOSPC;
		return -1;
	}
	if (writesBeforeNoSpace > 0)
		--writesBeforeNoSpace;
	static const auto real = reinterpret_cast<decltype(&pwrite)>(
		dlsym(RTLD_NEXT, "pwrite"));
	return real(descriptor, bytes, size, offset);
}

int main(int argc, char *argv[])
{
	if (argc != 2) {
		std::fprintf(stderr, "usage: %s GOLDEN_DIRECTORY\n", argv[0]);
		return 2;
	}
	const fs::path golden = argv[1];
	/* An uncaught failure leaves the directory, which names this test. */
	const uml::testing::ScratchSubdirectory scratch{
		"uml-image-data-disk-tests.XXXXXX"};
	const auto fresh = [&](const char *name) {
		const auto path = scratch.path() / name;
		fs::create_directory(path);
		return path;
	};

	testGolden(golden);
	testCreate(golden, fresh("create"));
	testCreateAtEverySize(golden, fresh("create-sizes"));
	testValidation(fresh("validate"));
	testGrow(fresh("grow"));
	testGrowToTheLargest(fresh("grow-largest"));
	testGrowInPlace(fresh("in-place"));
	testGrowThatCannotCloneLeavesTheDisk(fresh("cannot-clone"));
	testVolumeWithoutCloningRefusesGrowth(fresh("unsupported-clone"));
	testOutOfSpaceLeavesTheDisk(fresh("out-of-space"));
	testImageLayout(fresh("image-layout"));
	testCapacityOfSize();
	testStagingNames(fresh("staging"));
	testStageRecovery(fresh("stage-recovery"));
	testKeepNeedsNoDirectoryCreation(fresh("keep-without-allocation"));
	testRecoveryRefusesForeignStageEntries(fresh("foreign-stage"));
	testRefusedPublication(fresh("publication"));
	testLateDiskOpener(fresh("late-opener"));
	return 0;
}
