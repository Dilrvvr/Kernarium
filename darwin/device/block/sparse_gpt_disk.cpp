// SPDX-License-Identifier: GPL-2.0-or-later

#include "sparse_gpt_disk.hpp"
#include "ubd_path.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <sys/clonefile.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace uml::block {
namespace {

using android::File;
using android::GptImage;
using android::gibibyte;
using android::sectorSize;

[[noreturn]] void failWith(int error, const std::string &what)
{
	throw std::system_error(error, std::generic_category(), what);
}

class Descriptor final {
public:
	Descriptor(const std::filesystem::path &path, int flags, mode_t mode = 0)
		: descriptor_(open(path.c_str(), flags, mode))
	{
		if (descriptor_ < 0)
			failWith(errno, "cannot open " + path.string());
	}
	~Descriptor()
	{
		if (descriptor_ >= 0)
			(void)close(descriptor_);
	}
	/* Takes over a descriptor this call opened. */
	explicit Descriptor(int descriptor) : descriptor_(descriptor) {}
	Descriptor(const Descriptor &) = delete;
	Descriptor &operator=(const Descriptor &) = delete;

	int get() const noexcept { return descriptor_; }

	void closeChecked(const std::string &what)
	{
		const int result = close(descriptor_);
		descriptor_ = -1;
		if (result != 0)
			failWith(errno, what);
	}

private:
	int descriptor_;
};

void requireNamedFile(int directory, const char *name, int descriptor)
{
	struct stat opened {};
	struct stat named {};
	if (fstat(descriptor, &opened) != 0 ||
	    fstatat(directory, name, &named, AT_SYMLINK_NOFOLLOW) != 0 ||
	    opened.st_dev != named.st_dev || opened.st_ino != named.st_ino)
		failWith(ESTALE, "file changed during disk preparation");
}

void syncDirectory(int descriptor) noexcept
{
	if (fsync(descriptor) != 0)
		std::fprintf(stderr, "cannot sync data disk directory: %s\n",
			     std::strerror(errno));
}

void fullSync(int descriptor, const std::string &label)
{
	int result;
	do {
		result = fcntl(descriptor, F_FULLFSYNC);
	} while (result < 0 && errno == EINTR);
	if (result < 0)
		failWith(errno, "cannot fully flush the " + label);
}

/* Keep and Erase take the same lock without creating an entry. A stage
 * directory is needed only for a write or to recover an existing stage. */
class Staging final {
public:
	explicit Staging(const std::filesystem::path &path)
		: parent_(path.parent_path().empty() ? "." : path.parent_path(),
			  O_RDONLY | O_DIRECTORY | O_CLOEXEC),
		  disk_(path.filename().string()), directory_(diskStagePath(path).filename())
	{
		if (flock(parent(), LOCK_EX | LOCK_NB) != 0)
			failWith(errno, "data disk preparation is in use");
		const int descriptor = openat(parent(), directory_.c_str(), stageFlags);
		if (descriptor < 0) {
			if (errno == ENOENT)
				return;
			failWith(errno, "cannot open data disk staging directory");
		}
		stage_.emplace(descriptor);
		requireNamedFile(parent(), directory_.c_str(), stage());
		struct stat details {};
		if (fstat(stage(), &details) != 0)
			failWith(errno, "cannot inspect data disk staging directory");
		if (details.st_uid != geteuid() || (details.st_mode & 0777) != 0700)
			failWith(EACCES, "data disk staging directory is not private");
		requireStageContents();
		if (unlinkat(stage(), payload, 0) != 0 && errno != ENOENT)
			failWith(errno, "cannot recover abandoned staged data disk");
	}

	~Staging()
	{
		if (stage_) {
			(void)unlinkat(stage(), payload, 0);
			(void)unlinkat(parent(), directory_.c_str(), AT_REMOVEDIR);
		}
	}

	void createStage()
	{
		if (stage_)
			return;
		if (mkdirat(parent(), directory_.c_str(), 0700) != 0)
			failWith(errno, "cannot create data disk staging directory");
		const int descriptor = openat(parent(), directory_.c_str(), stageFlags);
		if (descriptor < 0)
			failWith(errno, "cannot open data disk staging directory");
		stage_.emplace(descriptor);
	}

	int parent() const noexcept { return parent_.get(); }
	int stage() const noexcept { return stage_->get(); }
	const char *disk() const noexcept { return disk_.c_str(); }
	static constexpr char payload[] = "disk";

private:
	void requireStageContents() const
	{
		const int descriptor = fcntl(stage(), F_DUPFD_CLOEXEC, 0);
		if (descriptor < 0)
			failWith(errno, "cannot inspect data disk staging entries");
		const std::unique_ptr<DIR, decltype(&closedir)> entries{
			fdopendir(descriptor), closedir};
		if (!entries) {
			const int error = errno;
			(void)close(descriptor);
			failWith(error, "cannot inspect data disk staging entries");
		}
		for (;;) {
			errno = 0;
			const auto *entry = readdir(entries.get());
			if (entry == nullptr) {
				if (errno != 0)
					failWith(errno, "cannot read data disk staging entries");
				break;
			}
			const std::string_view name{entry->d_name};
			if (name == "." || name == "..")
				continue;
			struct stat details {};
			if (name != payload ||
			    fstatat(stage(), payload, &details, AT_SYMLINK_NOFOLLOW) != 0 ||
			    !S_ISREG(details.st_mode))
				failWith(EEXIST, "unexpected entry in data disk staging directory");
		}
	}

	static constexpr int stageFlags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
	Descriptor parent_;
	std::string disk_;
	std::filesystem::path directory_;
	std::optional<Descriptor> stage_;
};

void lockSource(int descriptor, const std::string &label)
{
	struct flock request {};
	request.l_type = F_WRLCK;
	request.l_whence = SEEK_SET;
	if (fcntl(descriptor, F_OFD_SETLK, &request) != 0)
		failWith(errno, "cannot lock the " + label);
}

void requireRange(const SparseGptDisk &kind, std::uint64_t gib)
{
	if (gib < kind.minimumGiB || gib > kind.maximumGiB)
		throw std::invalid_argument(
			"the " + kind.label + " capacity is outside its range of " +
			std::to_string(kind.minimumGiB) + " through " +
			std::to_string(kind.maximumGiB) + " GiB");
}

} // namespace

std::filesystem::path diskStagePath(const std::filesystem::path &path)
{
	return path.parent_path() / ("." + path.filename().string() + ".stage");
}

bool lockedByAnotherProcess(const std::filesystem::path &path)
{
	Descriptor descriptor(path, O_RDONLY);
	struct flock request {};
	request.l_type = F_WRLCK;
	request.l_whence = SEEK_SET;
	if (fcntl(descriptor.get(), F_GETLK, &request) != 0)
		failWith(errno, "cannot query the locks of " + path.string());
	return request.l_type != F_UNLCK;
}

std::uint32_t capacityOfSize(const SparseGptDisk &kind, std::uint64_t bytes)
{
	if (bytes % gibibyte != 0)
		throw std::invalid_argument(
			"the " + kind.label + " is not a whole number of GiB");
	const auto gib = bytes / gibibyte;
	/* Compared as the 64-bit count it is: narrowed first, a size of 2^32 GiB and
	 * more would wrap into the range. */
	requireRange(kind, gib);
	return static_cast<std::uint32_t>(gib);
}

std::uint32_t validateDisk(const SparseGptDisk &kind,
			   const std::filesystem::path &path)
{
	struct stat details {};
	if (lstat(path.c_str(), &details) != 0)
		throw std::invalid_argument("the " + kind.label +
					    " is missing: " + path.string());
	if (!S_ISREG(details.st_mode))
		throw std::invalid_argument("the " + kind.label +
					    " is not a regular file");
	if (access(path.c_str(), R_OK | W_OK) != 0)
		throw std::invalid_argument("the " + kind.label +
					    " is not writable");
	if (!usable_ubd_path(path.native()))
		throw std::invalid_argument(
			kind.label + " path is unusable as a UBD device");
	const auto gib = capacityOfSize(
		kind, static_cast<std::uint64_t>(details.st_size));
	const File disk(path);
	android::verifyGpt(disk, kind.table(gib, &disk), "the " + kind.label);
	return gib;
}

namespace {

Descriptor openDiskAt(int directory, const char *name, int flags, mode_t mode = 0)
{
	const int descriptor = openat(directory, name,
		flags | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, mode);
	if (descriptor < 0)
		failWith(errno, std::string{"cannot open data disk entry "} + name);
	return Descriptor(descriptor);
}

void createStagedDisk(const SparseGptDisk &kind, Staging &staging,
		      std::uint32_t gib)
{
	requireRange(kind, gib);
	const auto image = kind.table(gib, nullptr);
	struct stat existing {};
	if (fstatat(staging.parent(), staging.disk(), &existing, AT_SYMLINK_NOFOLLOW) == 0)
		failWith(EEXIST, "the " + kind.label + " exists");
	if (errno != ENOENT)
		failWith(errno, "cannot inspect the " + kind.label);
	staging.createStage();
	auto disk = openDiskAt(staging.stage(), Staging::payload, O_WRONLY | O_CREAT | O_EXCL, 0600);
	if (ftruncate(disk.get(), static_cast<off_t>(image.diskBytes)) != 0)
		failWith(errno, "cannot size the " + kind.label);
	if (kind.initialPayload)
		kind.initialPayload(disk.get());
	android::writeGpt(disk.get(), image);
	fullSync(disk.get(), kind.label);
	disk.closeChecked("cannot close the " + kind.label);
	if (renameatx_np(staging.stage(), Staging::payload, staging.parent(),
			 staging.disk(), RENAME_EXCL) != 0) {
		if (errno != ENOTSUP && errno != EINVAL)
			failWith(errno, "cannot publish the " + kind.label);
		if (linkat(staging.stage(), Staging::payload, staging.parent(), staging.disk(), 0) != 0)
			failWith(errno, "cannot link the " + kind.label);
		if (unlinkat(staging.stage(), Staging::payload, 0) != 0)
			std::fputs("cannot unlink the published data disk stage\n", stderr);
	}
	syncDirectory(staging.parent());
}

/* What a grow writes: the tables of the grown disk and of the disk as it is, for
 * the old backup that becomes the grown partition's to clear. */
struct GrowPlan {
	GptImage grown;
	GptImage oldBackup;
};

/* Both images are derived from the locked file description. */
GrowPlan planGrow(const SparseGptDisk &kind, const File &disk,
		  GptImage current, std::uint32_t currentGiB, std::uint32_t gib)
{
	if (gib <= currentGiB)
		throw std::invalid_argument("the " + kind.label + " only grows");
	requireRange(kind, gib);
	return {kind.table(gib, &disk), std::move(current)};
}

void writeGrown(const SparseGptDisk &kind, int disk, const GrowPlan &plan)
{
	if (ftruncate(disk, static_cast<off_t>(plan.grown.diskBytes)) != 0)
		failWith(errno, "cannot size the " + kind.label);
	android::writeGpt(disk, plan.grown);
	/* Clear the old backup, now inside the grown partition. */
	const std::vector<std::byte> zeros(plan.oldBackup.entries.size() + sectorSize);
	android::writeAll(disk, plan.oldBackup.backupEntriesLba() * sectorSize, zeros);
}

PreparedDisk prepare(const SparseGptDisk &kind, const std::filesystem::path &path,
		     std::uint32_t gib, std::uint32_t defaultGiB, bool mustGrow,
		     bool inPlace)
{
	if (!usable_ubd_path(path.native()))
		throw std::invalid_argument(kind.label + " path is unusable as a UBD device");
	Staging staging(path);
	struct stat details {};
	if (fstatat(staging.parent(), staging.disk(), &details, AT_SYMLINK_NOFOLLOW) != 0) {
		if (errno != ENOENT || mustGrow)
			failWith(errno, "cannot inspect the " + kind.label);
		const auto capacity = gib == 0 ? defaultGiB : gib;
		createStagedDisk(kind, staging, capacity);
		return {DiskChange::created, capacity};
	}
	if (!S_ISREG(details.st_mode))
		throw std::invalid_argument("the " + kind.label + " is not a regular file");
	const auto source = openDiskAt(staging.parent(), staging.disk(), O_RDWR);
	lockSource(source.get(), kind.label);
	requireNamedFile(staging.parent(), staging.disk(), source.get());
	if (fstat(source.get(), &details) != 0)
		failWith(errno, "cannot inspect the locked " + kind.label);
	const File disk(source.get());
	const auto currentGiB = capacityOfSize(kind, disk.size());
	auto current = kind.table(currentGiB, &disk);
	android::verifyGpt(disk, current, "the " + kind.label);
	if (!mustGrow && gib <= currentGiB)
		return {DiskChange::none, currentGiB};

	if (details.st_nlink != 1)
		failWith(EMLINK, "the " + kind.label + " must have one name to grow");
	const auto plan = planGrow(kind, disk, std::move(current), currentGiB, gib);
	if (!inPlace)
		staging.createStage();
	if (inPlace || fclonefileat(source.get(), staging.stage(), Staging::payload, 0) != 0) {
		if (!inPlace && (errno != ENOTSUP || kind.requireCloneForGrowth))
			failWith(errno, "cannot clone the " + kind.label + " for growth");
		writeGrown(kind, source.get(), plan);
		if (fsync(source.get()) != 0)
			failWith(errno, "cannot flush the " + kind.label);
	} else {
		auto grown = openDiskAt(staging.stage(), Staging::payload, O_WRONLY);
		writeGrown(kind, grown.get(), plan);
		fullSync(grown.get(), kind.label);
		grown.closeChecked("cannot close the " + kind.label);
		requireNamedFile(staging.parent(), staging.disk(), source.get());
		if (renameat(staging.stage(), Staging::payload, staging.parent(), staging.disk()) != 0)
			failWith(errno, "cannot replace the " + kind.label);
	}
	syncDirectory(staging.parent());
	return {DiskChange::grown, gib};
}

} // namespace

void createDisk(const SparseGptDisk &kind, const std::filesystem::path &path,
		std::uint32_t gib)
{
	if (!usable_ubd_path(path.native()))
		throw std::invalid_argument(kind.label + " path is unusable as a UBD device");
	Staging staging(path);
	createStagedDisk(kind, staging, gib);
}

void growDiskInPlace(const SparseGptDisk &kind,
		     const std::filesystem::path &path, std::uint32_t gib)
{
	(void)prepare(kind, path, gib, 0, true, true);
}

void growDisk(const SparseGptDisk &kind, const std::filesystem::path &path,
	      std::uint32_t gib)
{
	(void)prepare(kind, path, gib, 0, true, false);
}

PreparedDisk prepareDisk(const SparseGptDisk &kind,
			 const std::filesystem::path &path, std::uint32_t gib,
			 std::uint32_t defaultGiB)
{
	return prepare(kind, path, gib, defaultGiB, false, false);
}

} // namespace uml::block
