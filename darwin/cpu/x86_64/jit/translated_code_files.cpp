// SPDX-License-Identifier: GPL-2.0-or-later
#include "translated_code_files.hpp"

#include "translated_code_files_format.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/loader.h>
#include <mutex>
#include <new>
#include <optional>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace uml::cpu::x86_64::jit {
namespace {

using namespace FEXCore::Context;
using Clock = std::chrono::steady_clock;

/* The index is 8 bytes a slot, written by the writer's thread alone and read
 * without a lock. A slot holds the high bits of the hash, the segment's
 * number from one and the entry's offset in eights. */
constexpr std::uint64_t dead_slot = ~std::uint64_t{};
/* A lookup reads at most this many slots and checks at most this many
 * entries of its hash. */
constexpr std::size_t probe_slots = 64;
constexpr unsigned checked_candidates = 8;
/* Files mapped at once, and so the most the folder keeps: many short runs
 * leave many short files. */
constexpr std::size_t maximum_segments = 2048;
static_assert(maximum_segments < 4096);
constexpr std::size_t maximum_kinds = 255;
/* A writer this many buffers behind costs translations, not memory or a
 * vCPU's time. */
constexpr std::size_t maximum_queued = 2;
/* A path's bytes beside each record of a file. */
constexpr std::size_t path_allowance = 256;
constexpr std::size_t maximum_file_bytes = files::segment_bytes + files::maximum_rows * sizeof(files::Row);
/* A temporary file this old has no writer. */
constexpr std::time_t stale_seconds = 60;
constexpr unsigned failures_to_stop = 3;

/* The filter of translations seen before: 2^21 bits, started again once a
 * quarter of them are set. */
constexpr std::size_t filter_words = 32U * 1024U;
constexpr std::size_t filter_bits = filter_words * 64;
constexpr std::array<char, 8> filter_magic{'u', 'm', 'l', 'x', '8', '6', 's', 'f'};

constexpr std::string_view segment_suffix{".seg"};
constexpr std::string_view temporary_suffix{".tmp"};
constexpr std::string_view filter_name{"/translated.seen"};

constexpr std::size_t aligned(std::size_t bytes) noexcept
{
	return (bytes + 7U) & ~std::size_t{7};
}

constexpr std::uint64_t slot_tag(std::uint64_t value) noexcept
{
	return value >> 36U;
}

/* The UUID the linker gave the image this code is in: a build with another
 * translator, helper frame or answer to the guest has another one. */
std::optional<ImageIdentity> running_image() noexcept
{
	Dl_info info{};
	if (::dladdr(reinterpret_cast<const void *>(&running_image), &info) == 0 || info.dli_fbase == nullptr)
		return std::nullopt;
	const auto *header = static_cast<const mach_header_64 *>(info.dli_fbase);
	const auto *command = reinterpret_cast<const std::uint8_t *>(header + 1);
	const auto *const end = command + header->sizeofcmds;
	for (std::uint32_t i = 0; i < header->ncmds && command + sizeof(load_command) <= end; ++i) {
		load_command load;
		std::memcpy(&load, command, sizeof(load));
		if (load.cmd == LC_UUID) {
			ImageIdentity result;
			std::memcpy(result.data(), command + offsetof(uuid_command, uuid), result.size());
			return result;
		}
		command += load.cmdsize;
	}
	return std::nullopt;
}

std::string random_name(std::string_view suffix)
{
	std::array<std::uint64_t, 2> random;
	arc4random_buf(random.data(), sizeof(random));
	std::array<char, 40> name;
	std::snprintf(name.data(), name.size(), "/%016llx%016llx", static_cast<unsigned long long>(random[0]),
		static_cast<unsigned long long>(random[1]));
	return std::string{name.data()} + std::string{suffix};
}

bool put(int fd, const void *data, std::size_t size, off_t at) noexcept
{
	const auto *bytes = static_cast<const std::byte *>(data);
	while (size != 0) {
		const auto written = ::pwrite(fd, bytes, size, at);
		if (written < 0 && errno == EINTR)
			continue;
		if (written <= 0)
			return false;
		bytes += written;
		size -= static_cast<std::size_t>(written);
		at += written;
	}
	return true;
}

bool get(int fd, void *data, std::size_t size, off_t at) noexcept
{
	auto *bytes = static_cast<std::byte *>(data);
	while (size != 0) {
		const auto read = ::pread(fd, bytes, size, at);
		if (read < 0 && errno == EINTR)
			continue;
		if (read <= 0)
			return false;
		bytes += read;
		size -= static_cast<std::size_t>(read);
		at += read;
	}
	return true;
}

struct Descriptor {
	int fd;
	~Descriptor()
	{
		if (fd >= 0)
			(void)::close(fd);
	}
};

bool equal_tags(const void *first, const void *second) noexcept
{
	return ::timingsafe_bcmp(first, second, Gmac::tag_bytes) == 0;
}

/* A mapping of the first `size` bytes of `file`, which still holds them once
 * mapped: a file cut between the look at its size and the mapping would leave
 * pages whose read is fatal. MAP_FAILED otherwise. */
void *map_whole(int file, std::size_t size) noexcept
{
	auto *mapped = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE | MAP_FILE, file, 0);
	if (mapped == MAP_FAILED)
		return MAP_FAILED;
	struct stat status{};
	if (::fstat(file, &status) != 0 || status.st_size < static_cast<off_t>(size)) {
		(void)::munmap(mapped, size);
		return MAP_FAILED;
	}
	return mapped;
}

/* The bytes of code a site rewrites where it is placed. */
constexpr std::size_t site_bytes(StoreSiteKind kind) noexcept
{
	return kind == StoreSiteKind::Move64 ? 16U :
		kind == StoreSiteKind::Move32 || kind == StoreSiteKind::RIP64 || kind == StoreSiteKind::RIP32 ? 8U : 4U;
}

/* What placement will take: a site of another form keeps its translation out
 * and is not served. */
bool site_fits(const StoreSite &site, std::size_t code_size) noexcept
{
	const bool moves = site.Kind == StoreSiteKind::Move64 || site.Kind == StoreSiteKind::Move32;
	return site.Kind <= StoreSiteKind::BudgetStub && site.Offset % 4 == 0 && site.Offset / 4 <= 0xffffU &&
		site.Offset < code_size && site_bytes(site.Kind) <= code_size - site.Offset &&
		site.Register < (moves ? 31U : 32U) && site.Reserved == 0;
}

/* An entry in the caller's scratch, its parts within the entry's size. */
struct Parsed {
	files::Entry head;
	std::span<const files::Run> runs;
	const std::byte *sites;
	std::uint8_t *code;
	const std::uint8_t *values;
};

/* An entry names bytes to prove its code by, at least one and each once, and
 * code that uses the shared stubs, entered inside it. */
bool parse(std::byte *data, std::size_t size, Parsed &out) noexcept
{
	std::memcpy(&out.head, data, sizeof(out.head));
	const std::size_t runs = out.head.runs_and_stubs & 0x7fU;
	const std::size_t code = out.head.code_size;
	const std::size_t fixed = sizeof(files::Entry) + runs * sizeof(files::Run) +
		std::size_t{out.head.sites} * sizeof(std::uint32_t) + code;
	/* An entry inside the code is one too: there is code. */
	if (out.head.size != size || fixed > size || runs == 0 || (out.head.runs_and_stubs & 0x80U) == 0 ||
	    code % 4 != 0 || out.head.entry_offset >= code || out.head.entry_offset % 4 != 0)
		return false;
	out.runs = {reinterpret_cast<const files::Run *>(data + sizeof(files::Entry)), runs};
	out.sites = data + sizeof(files::Entry) + runs * sizeof(files::Run);
	out.code = reinterpret_cast<std::uint8_t *>(data + fixed - code);
	out.values = reinterpret_cast<const std::uint8_t *>(data + fixed);
	std::size_t values{}, next{};
	for (const auto &run : out.runs) {
		if (run.length == 0 || run.offset < next || std::size_t{run.offset} + run.length > StorePageSize)
			return false;
		next = std::size_t{run.offset} + run.length;
		values += run.length;
	}
	return values <= size - fixed;
}

struct Segment {
	Gmac gmac; /* of its entries */
	const std::byte *base{};
	std::size_t mapped{};
	std::uint32_t entries_end{};
	std::array<std::uint8_t, 16> id{};
	std::array<std::uint8_t, files::header_kinds> kind{}; /* the index's numbers */
	std::uint32_t kinds{};
	std::string path{};
	std::atomic_uint64_t served{}; /* the hit that last served it, or none */
	std::uint64_t marked{};        /* the one its file's time says; writer only */

	~Segment()
	{
		if (base != nullptr)
			(void)::munmap(const_cast<std::byte *>(base), mapped);
	}
};

/* A segment being filled: its bytes and, past them, its rows. Entries below
 * `end` no longer change, except that the writer's thread tags them. */
struct Pending {
	static constexpr std::size_t bytes = maximum_file_bytes;

	std::byte *memory{};
	std::size_t end{files::header_bytes};
	std::uint32_t count{};
	std::uint32_t tagged{};     /* writer only, as are the three below */
	std::size_t written{};      /* the end its file holds */
	std::size_t file_bytes{};
	std::string path;
	std::optional<Gmac> gmac; /* from when its segment has an id */
	files::Header header{};
	std::atomic_uint32_t *live{};

	static std::unique_ptr<Pending> make(std::atomic_uint32_t &live) noexcept
	{
		std::unique_ptr<Pending> result{new (std::nothrow) Pending};
		if (!result)
			return nullptr;
		auto *memory = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
		if (memory == MAP_FAILED)
			return nullptr;
		result->memory = static_cast<std::byte *>(memory);
		result->live = &live;
		live.fetch_add(1, std::memory_order_relaxed);
		return result;
	}

	files::Row *rows() noexcept
	{
		return reinterpret_cast<files::Row *>(memory + files::segment_bytes);
	}

	~Pending()
	{
		if (memory != nullptr) {
			(void)::munmap(memory, bytes);
			live->fetch_sub(1, std::memory_order_relaxed);
		}
	}
};

struct Found {
	timespec time;
	std::string path;
};

std::uint64_t piece(const files::Kind &kind, std::uint64_t rip, std::span<const StoreByte> bytes) noexcept
{
	std::uint64_t hash = 14695981039346656037ULL;
	const auto mix = [&hash](std::uint64_t word) { hash = (hash ^ word) * 0x100000001b3ULL; };
	mix(kind.mode);
	for (const auto word : kind.config.Words)
		mix(word);
	mix(rip % StorePageSize);
	for (const auto byte : bytes)
		mix(std::uint64_t{byte.Offset} << 8U | byte.Value);
	hash ^= hash >> 32U;
	hash *= 0xd6e8feb86659fd93ULL;
	return hash ^ (hash >> 32U);
}

} // namespace

TranslatedFilesConfig::~TranslatedFilesConfig()
{
	wipe(key.data(), key.size());
}

/* Blocks every signal the process can be sent while the writer's thread is
 * made, which inherits the mask: host signals are the guest's clock and
 * interrupts, and the exit drain needs a thread that answers a terminating one
 * (platform/guest_timer_mask.hpp). A fault is left open: it comes from the
 * thread that made it. */
class NoProcessSignals final {
public:
	NoProcessSignals() noexcept
	{
		sigset_t blocked;
		sigfillset(&blocked);
		for (const int fault : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP})
			sigdelset(&blocked, fault);
		(void)::pthread_sigmask(SIG_BLOCK, &blocked, &previous_);
	}
	~NoProcessSignals()
	{
		(void)::pthread_sigmask(SIG_SETMASK, &previous_, nullptr);
	}
	NoProcessSignals(const NoProcessSignals &) = delete;
	NoProcessSignals &operator=(const NoProcessSignals &) = delete;

private:
	sigset_t previous_{};
};

struct TranslatedCodeFiles::Impl {
	const std::string directory;
	const std::size_t limit;
	const std::chrono::milliseconds interval, stop_bound;
	const ImageIdentity image;
	const files::Keys keys;

	const std::size_t index_bytes, slot_mask; /* the slots are a power of two */
	std::atomic_uint64_t *index{};
	std::array<std::unique_ptr<Segment>, maximum_segments> segments;
	std::atomic_size_t segment_count{};
	std::array<files::Kind, maximum_kinds> kinds{};
	std::atomic_uint32_t kind_count{};

	std::mutex mutex;
	std::condition_variable wake, done;
	std::atomic_uint32_t buffers{}; /* before those it counts */
	std::unique_ptr<Pending> filling;
	std::array<std::unique_ptr<Pending>, maximum_queued> queue;
	std::size_t queued{};
	std::uint64_t flush_requested{}, flush_done{};
	bool stop{}, finished{};

	/* Once the folder is read; nothing is written before. */
	std::atomic_bool opened{}, closed{};
	std::atomic_uint64_t disk_bytes{};
	std::atomic_uint64_t entries{}, removed{}, hits{}, misses{}, mismatched{}, damaged{},
		appended{}, refused{}, known_count{}, dropped{};
	std::array<std::atomic_uint64_t, filter_words> filter{};
	std::atomic_bool filter_dirty{};
	unsigned failures{};
	std::thread writer;

	Impl(const TranslatedFilesConfig &config, const ImageIdentity &identity)
		: directory{config.directory}, limit{config.limit_bytes}, interval{config.flush_interval},
		  stop_bound{config.stop_bound}, image{identity}, keys{config.key, identity},
		  index_bytes{translated_files_index_bytes(config.limit_bytes)},
		  slot_mask{index_bytes / sizeof(std::uint64_t) - 1}
	{
		auto *memory = ::mmap(nullptr, index_bytes, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANON, -1, 0);
		if (memory != MAP_FAILED)
			index = static_cast<std::atomic_uint64_t *>(memory);
	}

	~Impl()
	{
		if (index != nullptr)
			(void)::munmap(index, index_bytes);
	}

	[[nodiscard]] bool header_valid(const files::Header &header, std::size_t size) const noexcept
	{
		return header.magic == files::magic && header.version == files::format_version &&
			header.image == image && header.kinds <= files::header_kinds &&
			header.entries <= files::maximum_rows && header.index_offset >= files::header_bytes &&
			header.index_offset <= files::segment_bytes && header.index_offset % 8 == 0 &&
			size == header.index_offset + std::size_t{header.entries} * sizeof(files::Row);
	}

	void remove(const std::string &path) noexcept
	{
		if (::unlink(path.c_str()) == 0)
			removed.fetch_add(1, std::memory_order_relaxed);
	}

	/* Takes out what no run will use, then indexes the rest, the most
	 * recently served first. */
	void open_all()
	{
		std::vector<Found> found;
		if (auto *stream = ::opendir(directory.c_str())) {
			timespec now{};
			(void)::clock_gettime(CLOCK_REALTIME, &now);
			while (const auto *row = ::readdir(stream)) {
				const std::string_view name{row->d_name};
				const bool temporary = name.ends_with(temporary_suffix);
				if (!temporary && !name.ends_with(segment_suffix))
					continue;
				const auto path = directory + "/" + std::string{name};
				struct stat status{};
				if (::lstat(path.c_str(), &status) != 0 || !S_ISREG(status.st_mode))
					continue;
				if (temporary) {
					/* One from the future is a clock that went back. */
					if (std::abs(now.tv_sec - status.st_mtimespec.tv_sec) > stale_seconds)
						remove(path);
					continue;
				}
				auto time = status.st_mtimespec;
				if (time.tv_sec > now.tv_sec) {
					time = now;
					const std::array<timespec, 2> times{{{0, UTIME_OMIT}, now}};
					(void)::utimensat(AT_FDCWD, path.c_str(), times.data(), AT_SYMLINK_NOFOLLOW);
				}
				found.push_back({time, path});
			}
			(void)::closedir(stream);
		}
		std::ranges::sort(found, [](const Found &first, const Found &second) {
			return std::pair{first.time.tv_sec, first.time.tv_nsec} >
				std::pair{second.time.tv_sec, second.time.tv_nsec};
		});
		load_filter();
		std::uint64_t total{};
		std::size_t kept{};
		bool full{};
		for (const auto &file : found) {
			{
				std::lock_guard lock{mutex};
				if (stop)
					return;
			}
			if (full)
				remove(file.path);
			else
				full = !load(file.path, total, kept);
		}
	}

	/* Reads one file through one open of it, at the size it has there: a
	 * writer may have grown the segment since the folder was listed. Only
	 * with its header's tag does it count, against the limit and in the
	 * index. False where it does not fit in what the limit or the index
	 * leaves, which ends the files kept. */
	[[nodiscard]] bool load(const std::string &path, std::uint64_t &total, std::size_t &kept)
	{
		/* A pipe put here since the folder was listed would hold an open
		 * that waits for its writer. */
		const Descriptor file{::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW)};
		struct stat status{};
		if (file.fd < 0 || ::fstat(file.fd, &status) != 0 || !S_ISREG(status.st_mode))
			return true;
		const auto size = static_cast<std::size_t>(status.st_size);
		auto header = std::make_unique<files::Header>();
		std::vector<files::Row> rows;
		std::array<std::uint8_t, 16> expected;
		bool ours = size >= files::header_bytes && size <= maximum_file_bytes &&
			get(file.fd, header.get(), sizeof(files::Header), 0) && header_valid(*header, size);
		if (ours) {
			rows.resize(header->entries);
			ours = get(file.fd, rows.data(), rows.size() * sizeof(files::Row), header->index_offset);
		}
		if (ours) {
			keys.header_tag(*header, rows, expected);
			ours = equal_tags(expected.data(), header->tag.data());
		}
		if (!ours) {
			remove(path);
			return true;
		}
		/* Small translations fill the index long before the limit. */
		if (kept == maximum_segments / 8 * 7 || total + size > limit / 8 * 7 ||
		    entries.load(std::memory_order_relaxed) + rows.size() >
			    (slot_mask + 1) / 10 * 7 / 8 * 7) {
			remove(path);
			return false;
		}
		total += size;
		++kept;
		disk_bytes.fetch_add(size, std::memory_order_relaxed);
		auto *mapped = map_whole(file.fd, size);
		if (mapped == MAP_FAILED)
			return true;
		/* A first start's translations are read ahead of its asking. */
		(void)::madvise(mapped, size, MADV_WILLNEED);
		publish(mapped, size, *header, rows, path);
		return true;
	}

	/* Whether the index can name one more file, of `rows` entries. */
	[[nodiscard]] bool indexable(std::size_t rows) const noexcept
	{
		return segment_count.load(std::memory_order_relaxed) < maximum_segments &&
			entries.load(std::memory_order_relaxed) + rows <= (slot_mask + 1) / 10 * 7;
	}

	/* Owns the mapping from here. Entries are reachable once their slot is
	 * stored, after everything a lookup reads through it. */
	void publish(void *mapped, std::size_t size, const files::Header &header,
		std::span<const files::Row> rows, const std::string &path)
	{
		std::unique_ptr<Segment> segment{new (std::nothrow) Segment{keys.segment_gmac(header.segment)}};
		const auto number = segment_count.load(std::memory_order_relaxed);
		if (!segment || !indexable(rows.size())) {
			(void)::munmap(mapped, size);
			return;
		}
		segment->base = static_cast<const std::byte *>(mapped);
		segment->mapped = size;
		segment->entries_end = header.index_offset;
		segment->id = header.segment;
		segment->kinds = header.kinds;
		segment->path = path;
		auto count = kind_count.load(std::memory_order_relaxed);
		for (std::size_t i = 0; i < header.kinds; ++i) {
			const auto known = static_cast<std::size_t>(std::ranges::find(kinds.begin(),
				kinds.begin() + count, header.kind[i]) - kinds.begin());
			if (known == count && count < maximum_kinds)
				kinds[count++] = header.kind[i];
			segment->kind[i] = static_cast<std::uint8_t>(known < count ? known : maximum_kinds);
		}
		kind_count.store(count, std::memory_order_release);
		segments[number] = std::move(segment);
		segment_count.store(number + 1, std::memory_order_relaxed);
		const auto name = static_cast<std::uint64_t>(number + 1) << 24U;
		for (const auto &row : rows) {
			if (row.offset < files::header_bytes || row.offset % 8 != 0 ||
			    std::uint64_t{row.offset} + sizeof(files::Entry) > header.index_offset) {
				damaged.fetch_add(1, std::memory_order_relaxed);
				continue;
			}
			const auto value = slot_tag(row.hash) << 36U | name | row.offset / 8;
			for (std::size_t n = 0; n < probe_slots; ++n) {
				auto &place = index[(row.hash + n) & slot_mask];
				if (place.load(std::memory_order_relaxed) != 0)
					continue;
				place.store(value, std::memory_order_release);
				entries.fetch_add(1, std::memory_order_relaxed);
				break;
			}
		}
	}

	[[nodiscard]] const files::Kind *kind_of(const Segment &segment, std::uint8_t local) const noexcept
	{
		if (local >= segment.kinds)
			return nullptr;
		const auto number = segment.kind[local];
		return number < kind_count.load(std::memory_order_acquire) ? &kinds[number] : nullptr;
	}

	bool lookup(std::uint64_t hash, const StoreRequest &request, TranslatedCodeFiles::Page page,
		StoreCopy &copy, StoredCode &unit) noexcept
	{
		auto *scratch = copy.bytes.data();
		unsigned candidates{};
		for (std::size_t n = 0; n < probe_slots; ++n) {
			auto &place = index[(hash + n) & slot_mask];
			const auto slot = place.load(std::memory_order_acquire);
			if (slot == 0)
				break;
			if (slot == dead_slot || slot_tag(slot) != slot_tag(hash))
				continue;
			if (candidates++ == checked_candidates)
				break;
			auto &segment = *segments[((slot >> 24U) & 0xfffU) - 1];
			const auto offset = static_cast<std::size_t>(slot & 0xffffffU) * 8;
			const auto damage = [&] {
				damaged.fetch_add(1, std::memory_order_relaxed);
				place.store(dead_slot, std::memory_order_relaxed);
			};
			std::uint32_t size{};
			if (offset < files::header_bytes || offset + sizeof(files::Entry) > segment.entries_end) {
				damage();
				continue;
			}
			std::memcpy(&size, segment.base + offset + offsetof(files::Entry, size), sizeof(size));
			if (size < sizeof(files::Entry) || size > copy.bytes.size() ||
			    size > segment.entries_end - offset) {
				damage();
				continue;
			}
			/* Everything below reads the private copy alone. */
			std::memcpy(scratch, segment.base + offset, size);
			Parsed entry;
			if (!parse(scratch, size, entry)) {
				damage();
				continue;
			}
			const auto *kind = kind_of(segment, entry.head.kind);
			bool equal = kind != nullptr && *kind == files::Kind{request.mode, request.config} &&
				entry.head.rip % StorePageSize == request.rip % StorePageSize;
			std::size_t observed{};
			for (const auto &run : entry.runs) {
				if (!equal)
					break;
				for (std::size_t i = 0; i < run.length && observed < copy.observed.size(); ++i) {
					const auto value = entry.values[observed];
					equal &= __atomic_load_n(page.data() + run.offset + i, __ATOMIC_RELAXED) == value;
					copy.observed[observed++] = {static_cast<std::uint16_t>(run.offset + i), value};
				}
			}
			if (!equal) {
				mismatched.fetch_add(1, std::memory_order_relaxed);
				continue;
			}
			std::array<std::uint8_t, 16> expected;
			files::Keys::entry_tag(segment.gmac, static_cast<std::uint32_t>(offset),
				{reinterpret_cast<const std::uint8_t *>(scratch) + 16, size - 16U}, expected);
			if (!equal_tags(expected.data(), scratch) || entry.head.sites > copy.sites.size()) {
				damage();
				continue;
			}
			bool placeable = true;
			for (std::size_t i = 0; i < entry.head.sites; ++i) {
				std::uint32_t site;
				std::memcpy(&site, entry.sites + i * sizeof(site), sizeof(site));
				copy.sites[i] = {.Offset = (site & 0xffffU) * 4,
					.Kind = static_cast<StoreSiteKind>((site >> 16U) & 7U),
					.Register = static_cast<std::uint8_t>((site >> 19U) & 31U)};
				placeable &= site >> 24U == 0 && site_fits(copy.sites[i], entry.head.code_size);
			}
			if (!placeable) {
				damage();
				continue;
			}
			unit = {
				.SourceRIP = entry.head.rip,
				.EntryOffset = entry.head.entry_offset,
				.SharedStubs = true, /* parse() takes no other */
				.Bytes = {copy.observed.data(), observed},
				.Sites = {copy.sites.data(), entry.head.sites},
				.Code = {entry.code, entry.head.code_size},
			};
			segment.served.store(hits.fetch_add(1, std::memory_order_relaxed) + 1,
				std::memory_order_relaxed);
			return true;
		}
		misses.fetch_add(1, std::memory_order_relaxed);
		return false;
	}

	/* Whether a file already holds this translation. It only saves writing
	 * it again, so the mapping is compared as it is. */
	[[nodiscard]] bool known(std::uint64_t hash, const files::Kind &kind, std::uint64_t rip,
		std::span<const files::Run> runs, std::span<const std::uint8_t> values) const noexcept
	{
		for (std::size_t n = 0; n < probe_slots; ++n) {
			const auto slot = index[(hash + n) & slot_mask].load(std::memory_order_acquire);
			if (slot == 0)
				return false;
			if (slot == dead_slot || slot_tag(slot) != slot_tag(hash))
				continue;
			const auto &segment = *segments[((slot >> 24U) & 0xfffU) - 1];
			const auto offset = static_cast<std::size_t>(slot & 0xffffffU) * 8;
			files::Entry head;
			if (offset + sizeof(head) > segment.entries_end)
				continue;
			std::memcpy(&head, segment.base + offset, sizeof(head));
			const auto tail = sizeof(head) + runs.size_bytes() +
				std::size_t{head.sites} * sizeof(std::uint32_t) + std::size_t{head.code_size};
			const auto *other = kind_of(segment, head.kind);
			if (other != nullptr && *other == kind && head.rip % StorePageSize == rip % StorePageSize &&
			    head.runs_and_stubs == (runs.size() | 0x80U) &&
			    offset + tail + values.size() <= segment.entries_end &&
			    std::memcmp(segment.base + offset + sizeof(head), runs.data(), runs.size_bytes()) == 0 &&
			    std::memcmp(segment.base + offset + tail, values.data(), values.size()) == 0)
				return true;
		}
		return false;
	}

	bool seen_before(std::uint64_t identity) noexcept
	{
		bool seen = true;
		for (const auto bit : {identity % filter_bits, (identity >> 32U) % filter_bits}) {
			const auto mask = std::uint64_t{1} << (bit % 64);
			if ((filter[bit / 64].fetch_or(mask, std::memory_order_relaxed) & mask) == 0) {
				seen = false;
				filter_dirty.store(true, std::memory_order_relaxed);
			}
		}
		return seen;
	}

	void append(std::uint64_t hash, const StoreRequest &request, std::span<const StoreByte> bytes,
		const StoreEmission &emission) noexcept
	{
		if (!opened.load(std::memory_order_acquire) || closed.load(std::memory_order_relaxed)) {
			dropped.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		/* What parse() would refuse is not written. */
		const std::size_t code_size = emission.Code.size();
		if (bytes.empty() || bytes.size() > StorePageSize || code_size % 4 != 0 ||
		    code_size > translated_unit_bytes || !emission.SharedStubs || emission.EntryOffset >= code_size ||
		    emission.EntryOffset % 4 != 0 ||
		    emission.Sites.size() > std::tuple_size_v<decltype(StoreCopy::sites)>)
			return;
		for (const auto &site : emission.Sites)
			if (!site_fits(site, code_size))
				return;
		std::array<files::Run, files::maximum_runs> runs;
		std::array<std::uint8_t, StorePageSize> values;
		std::size_t count{}, next{};
		for (std::size_t i = 0; i < bytes.size(); ++i) {
			if (bytes[i].Offset >= StorePageSize || bytes[i].Offset < next)
				return;
			next = std::size_t{bytes[i].Offset} + 1;
			values[i] = bytes[i].Value;
			if (count != 0 && runs[count - 1].offset + runs[count - 1].length == bytes[i].Offset) {
				++runs[count - 1].length;
				continue;
			}
			if (count == runs.size())
				return;
			runs[count++] = {bytes[i].Offset, 1};
		}
		const auto size = aligned(sizeof(files::Entry) + count * sizeof(files::Run) +
			emission.Sites.size() * sizeof(std::uint32_t) + emission.Code.size() + bytes.size());
		if (size > translated_unit_bytes)
			return;
		const files::Kind kind{request.mode, request.config};
		if (known(hash, kind, request.rip, {runs.data(), count}, {values.data(), bytes.size()})) {
			known_count.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		/* Everything until the files are half full; after that only what
		 * was translated before. */
		if (disk_bytes.load(std::memory_order_relaxed) >= limit / 2 &&
		    !seen_before(piece(kind, request.rip, bytes))) {
			refused.fetch_add(1, std::memory_order_relaxed);
			return;
		}

		std::lock_guard lock{mutex};
		/* No buffer is made again once none will be written. */
		if (closed.load(std::memory_order_relaxed)) {
			dropped.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		auto *pending = filling.get();
		const auto local = [&] {
			return static_cast<std::uint32_t>(std::ranges::find(pending->header.kind.begin(),
				pending->header.kind.begin() + pending->header.kinds, kind) -
				pending->header.kind.begin());
		};
		auto number = pending ? local() : 0U;
		if (!pending || pending->end + size > files::segment_bytes ||
		    pending->count == files::maximum_rows || number == files::header_kinds) {
			if (pending) {
				if (queued == maximum_queued) {
					dropped.fetch_add(1, std::memory_order_relaxed);
					return;
				}
				queue[queued++] = std::move(filling);
				wake.notify_all();
			}
			filling = Pending::make(buffers);
			pending = filling.get();
			if (!pending) {
				dropped.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			number = 0;
		}
		if (number == pending->header.kinds)
			pending->header.kind[pending->header.kinds++] = kind;

		auto *data = pending->memory + pending->end;
		const files::Entry head{.tag = {}, .rip = request.rip,
			.size = static_cast<std::uint32_t>(size),
			.code_size = static_cast<std::uint32_t>(emission.Code.size()),
			.entry_offset = emission.EntryOffset,
			.sites = static_cast<std::uint16_t>(emission.Sites.size()),
			.kind = static_cast<std::uint8_t>(number),
			.runs_and_stubs = static_cast<std::uint8_t>(count | 0x80U)};
		std::memcpy(data, &head, sizeof(head));
		data += sizeof(head);
		std::memcpy(data, runs.data(), count * sizeof(files::Run));
		data += count * sizeof(files::Run);
		for (const auto &site : emission.Sites) {
			const std::uint32_t packed = site.Offset / 4 | static_cast<std::uint32_t>(site.Kind) << 16U |
				static_cast<std::uint32_t>(site.Register) << 19U;
			std::memcpy(data, &packed, sizeof(packed));
			data += sizeof(packed);
		}
		std::memcpy(data, emission.Code.data(), emission.Code.size());
		data += emission.Code.size();
		std::memcpy(data, values.data(), bytes.size());
		pending->rows()[pending->count++] = {hash, static_cast<std::uint32_t>(pending->end),
			static_cast<std::uint32_t>(size)};
		pending->end += size;
		appended.fetch_add(1, std::memory_order_relaxed);
	}

	/* Writes what `pending` holds to its file, whole, under a temporary name
	 * that is then renamed; `map` indexes it too. */
	void seal(Pending &pending, bool map)
	{
		auto header = std::make_unique<files::Header>();
		std::uint32_t count;
		std::size_t end;
		{
			std::lock_guard lock{mutex};
			count = pending.count;
			end = pending.end;
			*header = pending.header;
		}
		if (count == 0 || closed.load(std::memory_order_relaxed) || (!map && end == pending.written))
			return;
		/* Writing stops with the index: no lookup finds what a file past
		 * it holds, so that would be translated and written again. */
		if (!indexable(count)) {
			closed.store(true, std::memory_order_relaxed);
			return;
		}
		if (pending.path.empty()) {
			arc4random_buf(pending.header.segment.data(), pending.header.segment.size());
			header->segment = pending.header.segment;
			pending.path = directory + random_name(segment_suffix);
			pending.gmac.emplace(keys.segment_gmac(header->segment));
		}
		const std::span<const files::Row> rows{pending.rows(), count};
		for (; pending.tagged < count; ++pending.tagged) {
			const auto &row = rows[pending.tagged];
			auto *entry = reinterpret_cast<std::uint8_t *>(pending.memory + row.offset);
			files::Keys::entry_tag(*pending.gmac, row.offset, {entry + 16, row.size - 16U},
				std::span<std::uint8_t, 16>{entry, 16});
		}
		header->magic = files::magic;
		header->version = files::format_version;
		header->entries = count;
		header->index_offset = static_cast<std::uint32_t>(end);
		header->image = image;
		keys.header_tag(*header, rows, header->tag);
		const auto size = end + rows.size_bytes();
		/* Writing stops at the limit; the next open makes room. */
		if (disk_bytes.load(std::memory_order_relaxed) - pending.file_bytes + size > limit) {
			closed.store(true, std::memory_order_relaxed);
			return;
		}

		/* A name nobody can open ahead of us. */
		const auto temporary = directory + random_name(temporary_suffix);
		void *mapped = MAP_FAILED;
		bool written{};
		{
			const Descriptor file{::open(temporary.c_str(),
				O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600)};
			written = file.fd >= 0 && put(file.fd, header.get(), sizeof(files::Header), 0) &&
				put(file.fd, pending.memory + files::header_bytes, end - files::header_bytes,
					files::header_bytes) &&
				put(file.fd, rows.data(), rows.size_bytes(), static_cast<off_t>(end));
			if (written && map)
				mapped = map_whole(file.fd, size);
		}
		if (!written || ::rename(temporary.c_str(), pending.path.c_str()) != 0) {
			(void)::unlink(temporary.c_str());
			if (mapped != MAP_FAILED)
				(void)::munmap(mapped, size);
			/* A full or read-only disk: stop trying. */
			if (++failures >= failures_to_stop)
				closed.store(true, std::memory_order_relaxed);
			dropped.fetch_add(map ? count : 0, std::memory_order_relaxed);
			return;
		}
		failures = 0;
		disk_bytes.fetch_add(size - pending.file_bytes, std::memory_order_relaxed);
		pending.file_bytes = size;
		pending.written = end;
		if (mapped != MAP_FAILED)
			publish(mapped, size, *header, rows, pending.path);
	}

	/* A file's time says when it last served, not first: what served at the
	 * start of a run and again later is the more recent. Those that served
	 * since the last look get times in the order of their last service. */
	void touch_served() noexcept
	{
		const auto count = segment_count.load(std::memory_order_relaxed);
		std::array<std::pair<std::uint64_t, std::size_t>, maximum_segments> due;
		std::size_t found{};
		for (std::size_t i = 0; i < count; ++i) {
			auto &segment = *segments[i];
			const auto served = segment.served.load(std::memory_order_relaxed);
			if (served != segment.marked) {
				segment.marked = served;
				due[found++] = {served, i};
			}
		}
		std::sort(due.begin(), due.begin() + found);
		timespec now{};
		(void)::clock_gettime(CLOCK_REALTIME, &now);
		for (std::size_t i = 0; i < found; ++i) {
			/* A microsecond apart, so that no two are equal. */
			const auto nanoseconds = now.tv_nsec + static_cast<long>(i) * 1000;
			const std::array<timespec, 2> times{{{0, UTIME_OMIT},
				{now.tv_sec + nanoseconds / 1'000'000'000, nanoseconds % 1'000'000'000}}};
			(void)::utimensat(AT_FDCWD, segments[due[i].second]->path.c_str(), times.data(),
				AT_SYMLINK_NOFOLLOW);
		}
	}

	/* The filter only decides what is written, so it carries no tag. It is
	 * read and written a little at a time, so it takes no second copy. */
	static constexpr std::size_t filter_piece = 512; /* words */

	void load_filter()
	{
		const auto path = directory + std::string{filter_name};
		/* A pipe here would hold an open that waits for its writer. */
		const Descriptor file{::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW)};
		struct stat status{};
		std::array<char, 8> found;
		if (file.fd < 0 || ::fstat(file.fd, &status) != 0 || !S_ISREG(status.st_mode) ||
		    status.st_size != static_cast<off_t>(found.size() + filter_words * sizeof(std::uint64_t)) ||
		    !get(file.fd, found.data(), found.size(), 0) || found != filter_magic)
			return;
		std::array<std::uint64_t, filter_piece> words;
		std::size_t set{};
		for (std::size_t at = 0; at < filter_words; at += words.size()) {
			if (!get(file.fd, words.data(), sizeof(words),
				    static_cast<off_t>(found.size() + at * sizeof(std::uint64_t))))
				break;
			for (std::size_t i = 0; i < words.size(); ++i) {
				set += static_cast<std::size_t>(std::popcount(words[i]));
				filter[at + i].fetch_or(words[i], std::memory_order_relaxed);
			}
		}
		/* One too full to tell anything starts again. */
		if (set > filter_bits / 4)
			for (auto &word : filter)
				word.store(0, std::memory_order_relaxed);
	}

	void save_filter()
	{
		if (!filter_dirty.exchange(false, std::memory_order_relaxed))
			return;
		const auto temporary = directory + random_name(temporary_suffix);
		bool written{};
		{
			const Descriptor file{::open(temporary.c_str(),
				O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600)};
			written = file.fd >= 0 && put(file.fd, filter_magic.data(), filter_magic.size(), 0);
			std::array<std::uint64_t, filter_piece> words;
			for (std::size_t at = 0; written && at < filter_words; at += words.size()) {
				for (std::size_t i = 0; i < words.size(); ++i)
					words[i] = filter[at + i].load(std::memory_order_relaxed);
				written = put(file.fd, words.data(), sizeof(words),
					static_cast<off_t>(filter_magic.size() + at * sizeof(std::uint64_t)));
			}
		}
		if (!written || ::rename(temporary.c_str(), (directory + std::string{filter_name}).c_str()) != 0)
			(void)::unlink(temporary.c_str());
	}

	/* Before anything of the folder is read, so that it is there whatever the
	 * folder does to this run. */
	void mark_opened()
	{
		const auto path = directory + "/" + std::string{translated_files_opened_name};
		const Descriptor file{::open(path.c_str(),
			O_WRONLY | O_CREAT | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW, 0600)};
	}

	/* The writer's thread: opens the folder, then writes. */
	void run() noexcept
	{
		(void)::pthread_setname_np("x86-code-files");
		(void)::pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
		try {
			mark_opened();
			open_all();
		} catch (...) {
			/* Short of memory: what is indexed stays, and nothing is
			 * written beside files that were not read. */
			closed.store(true, std::memory_order_relaxed);
		}
		std::fprintf(stderr, "Darwin UML: x86 code cache: limit %zu MiB; files %zu, entries %llu, removed %llu\n",
			limit >> 20U, segment_count.load(), static_cast<unsigned long long>(entries.load()),
			static_cast<unsigned long long>(removed.load()));
		{
			std::lock_guard lock{mutex};
			opened.store(true, std::memory_order_release);
		}
		done.notify_all();
		(void)::pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
		auto next = Clock::now() + interval;
		for (;;) {
			std::unique_ptr<Pending> full;
			bool stopping;
			std::uint64_t request;
			{
				std::unique_lock lock{mutex};
				(void)wake.wait_until(lock, next, [this] {
					return stop || queued != 0 || flush_requested != flush_done;
				});
				stopping = stop;
				request = flush_requested;
				if (queued != 0) {
					full = std::move(queue[0]);
					std::ranges::move(queue.begin() + 1, queue.begin() + queued, queue.begin());
					--queued;
				}
			}
			const bool drained = !full;
			try {
				if (full) {
					seal(*full, !stopping);
				} else if (stopping || request != flush_done || Clock::now() >= next) {
					Pending *tail;
					{
						std::lock_guard lock{mutex};
						tail = filling.get();
					}
					/* Appenders only move it to the queue, which this
					 * thread alone empties. */
					if (tail != nullptr)
						seal(*tail, false);
					touch_served();
					save_filter();
					next = Clock::now() + interval;
					{
						std::lock_guard lock{mutex};
						flush_done = request;
					}
					done.notify_all();
				}
			} catch (...) {
				closed.store(true, std::memory_order_relaxed);
			}
			full.reset();
			if (closed.load(std::memory_order_relaxed)) {
				std::lock_guard lock{mutex};
				filling.reset();
			}
			if (stopping && drained)
				break;
		}
		std::fprintf(stderr,
			"Darwin UML: x86 code cache: served %llu, missed %llu, added %llu, dropped %llu, damaged %llu\n",
			static_cast<unsigned long long>(hits.load()), static_cast<unsigned long long>(misses.load()),
			static_cast<unsigned long long>(appended.load()), static_cast<unsigned long long>(dropped.load()),
			static_cast<unsigned long long>(damaged.load()));
	}
};

TranslatedCodeFiles::TranslatedCodeFiles(std::shared_ptr<Impl> impl) noexcept
	: impl_{std::move(impl)}
{
}

std::unique_ptr<TranslatedCodeFiles> TranslatedCodeFiles::open(const TranslatedFilesConfig &config) noexcept
{
	if (config.directory.empty() || config.directory.front() != '/' || config.limit_bytes == 0)
		return nullptr;
	const auto image = config.image ? config.image : running_image();
	if (!image)
		return nullptr;
	if (::mkdir(config.directory.c_str(), 0700) != 0 && errno != EEXIST)
		return nullptr;
	struct stat status{};
	if (::lstat(config.directory.c_str(), &status) != 0 || !S_ISDIR(status.st_mode))
		return nullptr;
	static_assert((maximum_queued + 2) * Pending::bytes + sizeof(Impl) +
		maximum_segments * (sizeof(Segment) + path_allowance) <= translated_files_other_bytes);
	try {
		auto impl = std::make_shared<Impl>(config, *image);
		if (impl->index == nullptr)
			return nullptr;
		std::unique_ptr<TranslatedCodeFiles> result{new TranslatedCodeFiles{std::move(impl)}};
		const NoProcessSignals mask;
		result->impl_->writer = std::thread{[shared = result->impl_] {
			shared->run();
			{
				std::lock_guard lock{shared->mutex};
				shared->finished = true;
			}
			shared->done.notify_all();
		}};
		return result;
	} catch (...) {
		return nullptr;
	}
}

TranslatedCodeFiles::~TranslatedCodeFiles()
{
	if (!impl_->writer.joinable())
		return;
	bool ended;
	{
		std::unique_lock lock{impl_->mutex};
		impl_->stop = true;
		impl_->wake.notify_all();
		/* No call on a file is promised to return, and the guest's end or
		 * restart waits here: the writer's thread is waited for at most this
		 * long, then left to end, and to free its share, by itself. */
		ended = impl_->done.wait_for(lock, impl_->stop_bound,
			[this] { return impl_->finished; });
	}
	if (ended)
		impl_->writer.join();
	else
		impl_->writer.detach();
}

bool TranslatedCodeFiles::lookup(std::uint64_t hash, const StoreRequest &request, Page page,
	StoreCopy &copy, StoredCode &unit) noexcept
{
	return impl_->lookup(hash, request, page, copy, unit);
}

void TranslatedCodeFiles::append(std::uint64_t hash, const StoreRequest &request,
	std::span<const StoreByte> bytes, const StoreEmission &emission) noexcept
{
	impl_->append(hash, request, bytes, emission);
}

void TranslatedCodeFiles::flush() noexcept
{
	std::unique_lock lock{impl_->mutex};
	const auto request = ++impl_->flush_requested;
	impl_->wake.notify_all();
	(void)impl_->done.wait_for(lock, std::chrono::seconds{10},
		[this, request] { return impl_->flush_done >= request || impl_->stop; });
}

void TranslatedCodeFiles::wait_open() noexcept
{
	std::unique_lock lock{impl_->mutex};
	impl_->done.wait(lock, [this] { return impl_->opened.load(std::memory_order_relaxed); });
}

TranslatedFilesCounts TranslatedCodeFiles::counts() const noexcept
{
	const auto read = [](const auto &value) { return std::uint64_t{value.load(std::memory_order_relaxed)}; };
	return {
		.segments = read(impl_->segment_count),
		.entries = read(impl_->entries),
		.disk_bytes = read(impl_->disk_bytes),
		.removed = read(impl_->removed),
		.hits = read(impl_->hits),
		.misses = read(impl_->misses),
		.mismatched = read(impl_->mismatched),
		.damaged = read(impl_->damaged),
		.appended = read(impl_->appended),
		.refused = read(impl_->refused),
		.known = read(impl_->known_count),
		.dropped = read(impl_->dropped),
		.buffers = read(impl_->buffers),
	};
}

} // namespace uml::cpu::x86_64::jit
