// SPDX-License-Identifier: GPL-2.0-or-later

#include "image_data_disk.hpp"
#include "ubd_path.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <stdexcept>
#include <system_error>

#include <stdlib.h>

namespace uml::block {
namespace {

constexpr std::uint32_t entryCount = 128;
constexpr std::string_view layoutNamePrefix = "kernarium-data-v";

std::string partitionName(std::uint32_t layout)
{
	if (layout == imageDataLegacyLayout)
		return std::string{imageDataPartitionName};
	return std::string{layoutNamePrefix} + std::to_string(layout);
}

/* The first GPT entry's name is UTF-16LE. Our writer uses its ASCII subset. */
std::uint32_t readLayout(const android::File &disk)
{
	constexpr std::uint64_t nameOffset = 2U * android::sectorSize + 56U;
	std::array<std::byte, android::gptEntrySize - 56U> raw {};
	disk.read(nameOffset, raw);
	std::string name;
	for (std::size_t index = 0; index < raw.size(); index += 2) {
		const auto low = std::to_integer<unsigned char>(raw[index]);
		if (low == 0 && raw[index + 1] == std::byte{})
			break;
		if (low < 0x20 || low > 0x7e || raw[index + 1] != std::byte{})
			throw std::invalid_argument("the data disk partition name is invalid");
		name.push_back(static_cast<char>(low));
	}
	if (name == imageDataPartitionName)
		return imageDataLegacyLayout;
	if (name.starts_with(layoutNamePrefix)) {
		std::uint32_t layout {};
		const char *const end = name.data() + name.size();
		const auto parsed = std::from_chars(
			name.data() + layoutNamePrefix.size(), end, layout);
		if (parsed.ec == std::errc{} && parsed.ptr == end && layout != 0)
			return layout;
	}
	throw std::invalid_argument("the data disk partition name is invalid");
}

/* A random version 4 GUID, in the byte order a GPT stores it. */
android::Guid randomGuid()
{
	std::array<std::uint8_t, 16> canonical {};
	arc4random_buf(canonical.data(), canonical.size());
	canonical[6] = static_cast<std::uint8_t>((canonical[6] & 0x0fU) | 0x40U);
	canonical[8] = static_cast<std::uint8_t>((canonical[8] & 0x3fU) | 0x80U);
	android::Guid guid;
	guid.bytes = {canonical[3], canonical[2], canonical[1], canonical[0],
		      canonical[5], canonical[4], canonical[7], canonical[6],
		      canonical[8], canonical[9], canonical[10], canonical[11],
		      canonical[12], canonical[13], canonical[14], canonical[15]};
	return guid;
}

/* The identifiers a disk carries: the disk's in its primary header, the
 * partition's in the first entry. */
void readIdentifiers(const android::File &disk, android::Guid &diskGuid,
		     android::Guid &partitionGuid)
{
	const auto read = [&disk](std::uint64_t offset, android::Guid &guid) {
		std::array<std::byte, 16> raw {};
		disk.read(offset, raw);
		for (std::size_t index = 0; index < raw.size(); ++index)
			guid.bytes[index] = std::to_integer<std::uint8_t>(raw[index]);
	};
	read(android::sectorSize + 56U, diskGuid);
	read(2U * android::sectorSize + 16U, partitionGuid);
}

/* sgdisk states the end of the protective partition as a cylinder, head and
 * sector of 255 heads and 63 sectors where the disk is small enough to have
 * one (under 8 GiB: 1024 cylinders), and as 0xffffff otherwise, which is what
 * the shared builder always writes. */
void protectiveEndAddress(android::GptImage &image)
{
	constexpr std::uint64_t heads = 255;
	constexpr std::uint64_t sectorsPerTrack = 63;
	constexpr std::uint64_t cylinders = 1024;
	const std::uint64_t last = image.sectorCount() - 1U;
	if (last >= heads * sectorsPerTrack * cylinders)
		return;
	const std::uint64_t cylinder = last / (heads * sectorsPerTrack);
	const std::uint64_t head = last % (heads * sectorsPerTrack) / sectorsPerTrack;
	const std::uint64_t sector = last % sectorsPerTrack;
	/* The partition entry starts at byte 446; its end address is bytes 5-7. */
	auto *end = image.protectiveMbr.data() + 446 + 5;
	end[0] = static_cast<std::byte>(head);
	end[1] = static_cast<std::byte>((sector + 1U) + (cylinder >> 8U) * 64U);
	end[2] = static_cast<std::byte>(cylinder & 0xffU);
}

} // namespace

android::GptImage imageDataGpt(std::uint32_t gib, const android::Guid &diskGuid,
			       const android::Guid &partitionGuid,
			       std::uint32_t layout)
{
	if (gib < imageDataMinimumGiB || gib > imageDataMaximumGiB)
		throw std::invalid_argument(
			"the data disk capacity is outside its range");
	const std::uint64_t diskBytes = static_cast<std::uint64_t>(gib) *
					android::gibibyte;
	/* Both tables of 128 entries, the protective MBR and both headers. */
	constexpr std::uint64_t tableSectors = entryCount * android::gptEntrySize /
					       android::sectorSize;
	const std::uint64_t lastUsable =
		diskBytes / android::sectorSize - tableSectors - 2U;
	const android::GptPartition partition {
		.name = partitionName(layout),
		.offset = imageDataFirstSector * android::sectorSize,
		.size = (lastUsable - imageDataFirstSector + 1U) * android::sectorSize,
		/* Linux filesystem data, sgdisk's 8300. */
		.type = android::parseGuid("0fc63daf-8483-4772-8e79-3d69d8477de4"),
		.unique = partitionGuid,
	};
	auto image = android::buildGpt(diskBytes, entryCount, diskGuid,
				       std::span{&partition, 1});
	protectiveEndAddress(image);
	return image;
}

SparseGptDisk imageDataDiskKind(std::uint32_t layout)
{
	if (layout == 0)
		throw std::invalid_argument("the image data layout must be positive");
	return {
		.label = "data disk",
		.minimumGiB = imageDataMinimumGiB,
		.maximumGiB = imageDataMaximumGiB,
		.table = [layout](std::uint32_t gib, const android::File *existing) {
			android::Guid diskGuid;
			android::Guid partitionGuid;
			if (existing != nullptr) {
				const auto found = readLayout(*existing);
				readIdentifiers(*existing, diskGuid, partitionGuid);
				if (found != layout) {
					/* A damaged table can also carry a different name.
					 * Reserve mismatch for a valid disk of that layout. */
					const auto actualGiB = static_cast<std::uint32_t>(
						existing->size() / android::gibibyte);
					android::verifyGpt(*existing,
						imageDataGpt(actualGiB, diskGuid, partitionGuid, found),
						"the data disk");
					throw ImageDataDiskError(ImageDataDiskFailure::layoutMismatch,
						"data disk layout " + std::to_string(found) +
						" does not match image layout " + std::to_string(layout));
				}
			} else {
				diskGuid = randomGuid();
				partitionGuid = randomGuid();
			}
			return imageDataGpt(gib, diskGuid, partitionGuid, layout);
		},
		.initialPayload = [](int descriptor) {
			android::writeAll(
				descriptor, imageDataMarkerOffset,
				std::as_bytes(std::span{imageDataMarker.data(),
							imageDataMarker.size()}));
		},
		.requireCloneForGrowth = true,
	};
}

std::uint32_t validateImageDataDisk(const std::filesystem::path &path,
				   std::uint32_t layout)
{
	return validateDisk(imageDataDiskKind(layout), path);
}

PreparedDisk prepareImageDataDisk(const std::filesystem::path &path,
				  std::uint32_t gib, std::uint32_t layout)
{
	if (!usable_ubd_path(path.native()))
		throw std::invalid_argument("data disk path is unusable as a UBD device");
	if (gib != 0 && (gib < imageDataMinimumGiB || gib > imageDataMaximumGiB))
		throw std::invalid_argument("the data disk capacity is outside its range");

	const auto kind = imageDataDiskKind(layout);
	try {
		return prepareDisk(kind, path, gib, imageDataDefaultGiB);
	} catch (const ImageDataDiskError &) {
		throw;
	} catch (const std::system_error &error) {
		const auto code = error.code();
		const bool noSpace = code == std::errc::no_space_on_device ||
			code == std::error_code(EDQUOT, std::generic_category());
		throw ImageDataDiskError(noSpace ? ImageDataDiskFailure::noSpace :
			ImageDataDiskFailure::unusable, error.what());
	} catch (const std::invalid_argument &error) {
		throw ImageDataDiskError(ImageDataDiskFailure::unusable, error.what());
	} catch (const std::runtime_error &error) {
		throw ImageDataDiskError(ImageDataDiskFailure::unusable, error.what());
	}
}

} // namespace uml::block
