// SPDX-License-Identifier: GPL-2.0-or-later

#include "android_data_disk.hpp"

namespace uml::android {
namespace {

/* What an Android data disk is: the release layout's table at any capacity of
 * its template, with the identifiers the layout fixes. */
block::SparseGptDisk dataDiskKind(const Layout &layout)
{
	return {
		.label = "Android data disk",
		.minimumGiB = layout.data.minimumGiB,
		.maximumGiB = layout.data.maximumGiB,
		.table = [&layout](std::uint32_t gib, const File *) {
			return layout.dataGpt(gib);
		},
		.initialPayload = {},
	};
}

DataDiskChange changeOf(block::DiskChange change) noexcept
{
	switch (change) {
	case block::DiskChange::created:
		return DataDiskChange::created;
	case block::DiskChange::grown:
		return DataDiskChange::grown;
	case block::DiskChange::none:
		break;
	}
	return DataDiskChange::none;
}

} // namespace

bool lockedByAnotherProcess(const std::filesystem::path &path)
{
	return block::lockedByAnotherProcess(path);
}

std::uint32_t validateDataDisk(const Layout &layout,
			       const std::filesystem::path &path)
{
	return block::validateDisk(dataDiskKind(layout), path);
}

void createDataDisk(const Layout &layout, const std::filesystem::path &path,
		    std::uint32_t gib)
{
	block::createDisk(dataDiskKind(layout), path, gib);
}

void growDataDisk(const Layout &layout, const std::filesystem::path &path,
		  std::uint32_t gib)
{
	block::growDisk(dataDiskKind(layout), path, gib);
}

PreparedDataDisk prepareDataDisk(const Layout &layout,
				 const std::filesystem::path &path,
				 std::uint32_t gib)
{
	const auto prepared = block::prepareDisk(
		dataDiskKind(layout), path, gib, layout.data.defaultGiB);
	return {changeOf(prepared.change), prepared.capacityGiB};
}

} // namespace uml::android
