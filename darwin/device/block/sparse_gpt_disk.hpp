// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef UML_DEVICE_BLOCK_SPARSE_GPT_DISK_HPP
#define UML_DEVICE_BLOCK_SPARSE_GPT_DISK_HPP

#include "android_gpt.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

/* The writable disk of one guest instance when the host makes it: a sparse
 * GPT file of a whole number of GiB that the host creates and only ever grows.
 * Only the partition tables are written, so any capacity costs the same, and
 * the guest formats what the partitions hold. Two products make such a disk,
 * the Android data disk (android_data_disk.hpp) and the data disk of an image
 * boot (image_data_disk.hpp); this is the one writer they share, and what
 * differs between them is the `SparseGptDisk` each states. */
namespace uml::block {

/* What one kind of sparse GPT disk is. */
struct SparseGptDisk {
	/* How messages name the disk, as in "the <label> is missing". */
	std::string label;
	/* The capacities, in whole GiB, a disk of this kind has. */
	std::uint32_t minimumGiB;
	std::uint32_t maximumGiB;
	/* The disk's partition metadata at `gib` GiB. `existing` is the disk
	 * being checked or grown, from which a table takes the identifiers that
	 * differ between disks (an Android layout fixes them, an image data
	 * disk makes them at random), and is null when the disk is new. Throws
	 * std::invalid_argument for a capacity the kind does not have. */
	std::function<android::GptImage(std::uint32_t gib,
					const android::File *existing)>
		table;
	/* Writes what a new disk's payload starts with, to the descriptor of the
	 * file being created, before its tables are written; empty for nothing.
	 * Never called for an existing disk. */
	std::function<void(int descriptor)> initialPayload;
	/* Refuse growth on a volume that cannot clone the disk. */
	bool requireCloneForGrowth = false;
};

enum class DiskChange { none, created, grown };

struct PreparedDisk {
	DiskChange change;
	std::uint32_t capacityGiB;
};

/* The reserved stage directory beside the disk. */
std::filesystem::path diskStagePath(const std::filesystem::path &path);

/* The capacity in GiB that a file of `bytes` bytes states for a disk of this
 * kind: a whole number of GiB within the kind's range. Throws
 * std::invalid_argument otherwise, whatever the size, however large. */
std::uint32_t capacityOfSize(const SparseGptDisk &kind, std::uint64_t bytes);

/* Checks `path`: a regular file, not a link, readable and writable by this
 * process, at a path a UBD specification can carry, whose size is a whole
 * number of GiB within the kind's range and whose partition metadata is
 * exactly the kind's for that size (and for the identifiers the disk carries).
 * Returns the capacity in GiB. Throws std::invalid_argument otherwise. */
std::uint32_t validateDisk(const SparseGptDisk &kind,
			   const std::filesystem::path &path);

/* Creates a sparse disk of `gib` GiB at a path that does not exist, never
 * replacing a file. The completed disk is synced in its private stage before
 * publication. Throws
 * std::system_error with EEXIST when the path exists, and
 * std::invalid_argument for a capacity outside the kind's range. */
void createDisk(const SparseGptDisk &kind, const std::filesystem::path &path,
		std::uint32_t gib);

/* Raises the capacity of a valid disk to `gib` GiB, which must exceed its
 * current capacity; its last partition then fills the larger disk. The disk
 * is exclusively locked while its APFS clone is built, synced and renamed
 * over it. Failure before publication leaves the old disk. A volume that reports ENOTSUP grows the disk in place only if
 * the kind permits it. Otherwise a clone failure is thrown as
 * std::system_error with the disk untouched. The guest's own filesystem
 * grows at its next boot. */
void growDisk(const SparseGptDisk &kind, const std::filesystem::path &path,
	      std::uint32_t gib);

/* What growDisk does on a volume that cannot clone, for a disk on any volume:
 * the same checks, then the file itself is sized and its tables rewritten. */
void growDiskInPlace(const SparseGptDisk &kind,
		     const std::filesystem::path &path, std::uint32_t gib);

/* Brings the disk at `path` to at least the requested capacity: creates it
 * when the path is absent (`gib` 0 selects `defaultGiB`), grows it when `gib`
 * exceeds its capacity, and leaves it when `gib` is 0 or does not exceed it,
 * returning its own capacity. A disk never shrinks, and a smaller request is
 * no error, so a caller whose record lags a disk that already grew still
 * starts. */
PreparedDisk prepareDisk(const SparseGptDisk &kind,
			 const std::filesystem::path &path, std::uint32_t gib,
			 std::uint32_t defaultGiB);

/* Whether another process, or another open file description of this one,
 * holds a lock on the file, as a running guest does on its writable disk: the
 * kernel's disk lock is an open file description lock, so a guest in this
 * process counts. The probe's own descriptor takes and ends no lock. */
bool lockedByAnotherProcess(const std::filesystem::path &path);

} // namespace uml::block

#endif
