// SPDX-License-Identifier: GPL-2.0-or-later

#include "android_data_disk.hpp"
#include "ubd_path.hpp"

#include <cerrno>
#include <system_error>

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
	if (!block::usable_ubd_path(path.native()))
		throw std::invalid_argument(
			"the Android data disk path is unusable as a UBD device");
	/* A request below a disk's own capacity is no error, whatever it is. */
	if (gib > layout.data.maximumGiB)
		throw std::invalid_argument(
			"the Android data disk capacity is outside its range");
	try {
		const auto prepared = block::prepareDisk(
			dataDiskKind(layout), path, gib, layout.data.defaultGiB);
		return {changeOf(prepared.change), prepared.capacityGiB};
	} catch (const std::system_error &error) {
		const auto code = error.code();
		const bool noSpace = code == std::errc::no_space_on_device ||
			code == std::error_code(EDQUOT, std::generic_category());
		throw DataDiskError(noSpace ? DataDiskFailure::noSpace :
			DataDiskFailure::unusable, error.what());
	} catch (const std::runtime_error &error) {
		throw DataDiskError(DataDiskFailure::unusable, error.what());
	} catch (const std::invalid_argument &error) {
		throw DataDiskError(DataDiskFailure::unusable, error.what());
	}
}

} // namespace uml::android
