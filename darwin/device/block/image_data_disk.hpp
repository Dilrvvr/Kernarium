// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef UML_DEVICE_BLOCK_IMAGE_DATA_DISK_HPP
#define UML_DEVICE_BLOCK_IMAGE_DATA_DISK_HPP

#include "sparse_gpt_disk.hpp"

#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string_view>

/* The persistent data disk of an image boot: a sparse raw GPT with one Linux
 * filesystem partition from 1 MiB to the end of the usable area, and the
 * marker below at 1 KiB into that partition. The guest's own
 * init formats a partition that carries the marker and nothing else, repairs
 * an ext4 one, and stops on anything it does not know, so the host writes no
 * filesystem and never rewrites a disk. The layout and the marker are those
 * of tools/rootfs/steam-x86_64/boot.py, which made such disks before the
 * runtime did; the identifiers of the disk and of its partition are random
 * per disk, as sgdisk makes them. The writer is the one the Android data disk
 * shares (sparse_gpt_disk.hpp). */
namespace uml::block {

inline constexpr std::string_view imageDataPartitionName = "kernarium-data";
/* The unsuffixed GPT partition name identifies the legacy image layout. */
inline constexpr std::uint32_t imageDataLegacyLayout = 2;
/* Where the marker lies, from the start of the disk: partition offset 1024,
 * the superblock's own place, where no filesystem has a signature yet. */
inline constexpr std::uint64_t imageDataFirstSector = 2048;
inline constexpr std::uint64_t imageDataMarkerOffset =
	imageDataFirstSector * android::sectorSize + 1024;
inline constexpr std::string_view imageDataMarker =
	"KERNARIUM NEW USER DATA v1\n";

/* The capacities of a disk, in whole GiB: what the launcher that made them
 * before could make. The runtime's request narrows the range for a disk it
 * creates or grows. */
inline constexpr std::uint32_t imageDataMinimumGiB = 4;
inline constexpr std::uint32_t imageDataMaximumGiB = 2048;

/* The metadata of an image data disk of `gib` GiB with these identifiers; the
 * table the disk carries is this one for its own. Throws
 * std::invalid_argument for a capacity outside the range above. */
android::GptImage imageDataGpt(std::uint32_t gib, const android::Guid &diskGuid,
			       const android::Guid &partitionGuid,
			       std::uint32_t layout = imageDataLegacyLayout);

/* What an image data disk is, for sparse_gpt_disk: a new disk gets random
 * identifiers and the marker, an existing one keeps its own. */
SparseGptDisk imageDataDiskKind(std::uint32_t layout = imageDataLegacyLayout);

/* `gib` GiB when the request states 0. */
inline constexpr std::uint32_t imageDataDefaultGiB = 32;

/* Checks the disk at `path` as validateDisk does; throws std::invalid_argument
 * for a disk whose tables are not those of an image data disk. Returns its
 * capacity in GiB. */
std::uint32_t validateImageDataDisk(const std::filesystem::path &path,
				   std::uint32_t layout = imageDataLegacyLayout);

enum class ImageDataDiskFailure { noSpace, unusable, layoutMismatch };

class ImageDataDiskError final : public std::runtime_error {
public:
	ImageDataDiskError(ImageDataDiskFailure reason, const std::string &message)
		: std::runtime_error(message), failure(reason) {}

	const ImageDataDiskFailure failure;
};

/* Creates the disk when the path is absent (`gib` 0 selects
 * imageDataDefaultGiB), grows it when `gib` exceeds its capacity, and leaves
 * it otherwise. A disk of another image layout is refused before any writes.
 * Throws std::invalid_argument for a malformed request and ImageDataDiskError
 * when the disk cannot be prepared or is in use. */
PreparedDisk prepareImageDataDisk(const std::filesystem::path &path,
				  std::uint32_t gib,
				  std::uint32_t layout = imageDataLegacyLayout);

} // namespace uml::block

#endif
