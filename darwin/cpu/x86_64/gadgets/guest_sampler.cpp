// SPDX-License-Identifier: GPL-2.0-or-later
#include "guest_sampler_core.hpp"

#include "cpu/x86_64/code_page_digest.hpp"
#include "cpu/x86_64/gadgets/native_entry.hpp"

#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <dlfcn.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iterator>
#include <system_error>

namespace uml::cpu::x86_64::gadgets::diagnostics {
namespace {

constexpr std::size_t maximum_carriers = 256;
/* The most pages a protection run is followed to on each side of a page. */
constexpr std::size_t run_page_limit = 64;
/* The most ranges one page's content keeps; the closest pair merges. */
constexpr std::size_t range_limit = 64;
constexpr auto dump_period = std::chrono::seconds{5};
/* The names a profile's temporary file tries before the dump gives up. */
constexpr int temporary_attempts = 16;

[[nodiscard]] std::string host_symbol(std::uintptr_t pc)
{
	Dl_info info{};
	if (dladdr(reinterpret_cast<const void *>(pc), &info) == 0)
		return "??";
	if (info.dli_sname != nullptr) {
		std::string name = info.dli_sname;
		if (!name.empty() && name.front() == '_')
			name.erase(name.begin());
		return name;
	}
	std::string image = info.dli_fname != nullptr ? info.dli_fname : "??";
	if (const auto slash = image.rfind('/'); slash != std::string::npos)
		image.erase(0, slash + 1);
	return image + " (no symbol)";
}

[[nodiscard]] const char *mode_name(ExecutionMode mode) noexcept
{
	return mode == ExecutionMode::long64 ? "long64" : "compat32";
}

/* The signals a thread this one starts would take stay blocked in the
 * thread, and this thread's own mask comes back on every way out. */
class BlockedSignals final {
public:
	BlockedSignals() noexcept
	{
		sigset_t all;
		sigfillset(&all);
		pthread_sigmask(SIG_BLOCK, &all, &previous_);
	}
	~BlockedSignals()
	{
		pthread_sigmask(SIG_SETMASK, &previous_, nullptr);
	}
	BlockedSignals(const BlockedSignals &) = delete;
	BlockedSignals &operator=(const BlockedSignals &) = delete;

private:
	sigset_t previous_{};
};

/* A page's protection as the address space reports it. */
struct Protection final {
	bool readable{};
	bool writable{};
	bool executable{};
	[[nodiscard]] bool mapped() const noexcept
	{
		return readable || writable || executable;
	}
	bool operator==(const Protection &) const noexcept = default;
};

[[nodiscard]] Protection protection_of(
	::uml::memory::GuestAddressSpace &memory, std::uint64_t page)
{
	using ::uml::memory::MemoryAccess;
	return {memory.validate_access(page, 1, MemoryAccess::read),
		memory.validate_access(page, 1, MemoryAccess::write),
		memory.validate_access(page, 1, MemoryAccess::execute)};
}

[[nodiscard]] std::string protection_name(const Protection &protection)
{
	std::string name = "---";
	if (protection.readable)
		name[0] = 'r';
	if (protection.writable)
		name[1] = 'w';
	if (protection.executable)
		name[2] = 'x';
	return name;
}

} // namespace

namespace {

std::optional<SamplerOptions> sampler_options_from_setting(const char *setting)
{
	if (setting == nullptr || *setting == '\0')
		return std::nullopt;
	SamplerOptions options;
	options.path = setting;
	const auto colon = options.path.rfind(':');
	if (colon != std::string::npos && colon + 1 < options.path.size() &&
	    std::all_of(options.path.begin() + static_cast<std::ptrdiff_t>(colon) + 1,
		    options.path.end(),
		    [](char c) { return c >= '0' && c <= '9'; })) {
		options.hz = static_cast<unsigned>(
			std::strtoul(options.path.c_str() + colon + 1, nullptr, 10));
		options.path.erase(colon);
	}
	if (options.path.empty())
		return std::nullopt;
	return options;
}

class GuestSampler final {
public:
	explicit GuestSampler(SamplerOptions options);
	~GuestSampler();
	GuestSampler(const GuestSampler &) = delete;
	GuestSampler &operator=(const GuestSampler &) = delete;

	[[nodiscard]] GuestSamplingSlot *add();
	/* Writes the profile when the last slot goes, after the pass in flight
	 * has counted its samples. */
	void remove(GuestSamplingSlot &slot) noexcept;
	/* Names the calling thread as the slot's carrier. */
	void bind(GuestSamplingSlot &slot) noexcept;
	/* A translation: its pages' digests, protection and runs, and the byte
	 * ranges it covers. */
	void translated(const TranslatedCode &code,
		::uml::memory::GuestAddressSpace &memory,
		void *execution_context) noexcept;
	/* Stops the thread and writes the profile. */
	void finish() noexcept;

#ifdef UML_X86_GUEST_SAMPLER_TESTING
	/* Test controls and inspection, reached through SamplerUnderTest. */
	struct Hooks final {
		/* Between choosing a carrier and suspending it. */
		std::function<void()> before_suspend;
		/* After every carrier is resumed, before the samples count. */
		std::function<void()> before_aggregate;
		/* After a translation copied and hashed a page, before it tells the
		 * tables what it saw. */
		std::function<void()> after_copy;
		/* Make the next profile write fail after its bytes were written. */
		bool fail_write{};
	};
	Hooks hooks;

	/* One pass over every carrier. */
	void pass();
	/* One sample of a block, taken now, and one taken when `serial` page
	 * changes had been numbered. */
	void record(const SampledBlock &block) noexcept;
	void record_taken_at(const SampledBlock &block,
		std::uint64_t serial) noexcept;
	[[nodiscard]] std::uint64_t serial() const noexcept;
	/* One sample of a program counter, in a native run or outside one. */
	void record_pc(std::uintptr_t pc, bool in_run) noexcept;
	[[nodiscard]] SamplerStatistics statistics() const;
	/* The program counters whose names the dumps have kept. */
	[[nodiscard]] std::size_t symbol_cache_size() const noexcept;
	/* Rewrites the profile file. */
	void dump() noexcept;
#endif

private:
	struct PageKey final {
		std::uint64_t epoch{};
		std::uint64_t generation{};
		std::uint64_t page{};
		bool operator==(const PageKey &) const noexcept = default;
	};
	struct PageKeyHash final {
		[[nodiscard]] std::size_t operator()(const PageKey &key) const noexcept
		{
			return static_cast<std::size_t>(
				key.epoch * 0x1656'67b1'9e37'79f9ULL ^
				key.generation * 0x9e37'79b9'7f4a'7c15ULL ^
				key.page * 0xc2b2'ae3d'27d4'eb4fULL);
		}
	};
	struct PageRecord final {
		std::uint64_t digest{};
		/* The stamp the digest was taken at, when the memory has one. */
		std::uint64_t stamp_identity{};
		std::uint64_t stamp_version{};
		std::uint64_t run_begin{};
		std::uint64_t run_end{};
		bool readable{};
		bool writable{};
		bool executable{};
		bool immutable{};
		bool capped{};
	};
	/* A content a page took, and the number of the change that gave it. */
	struct PageVersion final {
		std::uint64_t serial{};
		std::uint64_t digest{};
	};
	/* The contents one page held over time, the newest last, and the last
	 * two changes of what it holds. A sample names the content its page had
	 * when it was taken, whichever it holds by the time the sample counts;
	 * after more than one change since, or when a content's record was
	 * refused, it names none. */
	struct PageEntry final {
		std::vector<PageRecord> records;
		PageVersion current;
		PageVersion previous;
		/* The number of the last observation of the page that was told to
		 * the tables, whether or not it changed what the page holds. */
		std::uint64_t last_install{};
	};
	struct BlockKey final {
		std::uint64_t epoch{};
		SampledBlock block;
		/* The content of the block's first page when it was sampled. */
		std::uint64_t digest{};
		bool operator==(const BlockKey &other) const noexcept
		{
			return epoch == other.epoch && digest == other.digest &&
				block.generation == other.block.generation &&
				block.begin == other.block.begin &&
				block.end == other.block.end &&
				block.thread == other.block.thread &&
				block.mode == other.block.mode;
		}
	};
	struct BlockKeyHash final {
		[[nodiscard]] std::size_t operator()(const BlockKey &key) const noexcept
		{
			return static_cast<std::size_t>(
				key.epoch * 0x1656'67b1'9e37'79f9ULL ^
				key.digest * 0xff51'afd7'ed55'8ccdULL ^
				key.block.generation * 0x9e37'79b9'7f4a'7c15ULL ^
				key.block.begin * 0xc2b2'ae3d'27d4'eb4fULL ^
				key.block.end * 0x1656'67b1'9e37'79f9ULL ^
				key.block.thread);
		}
	};
	struct Target final {
		thread_act_t thread{};
	};
	struct Raw final {
		std::uintptr_t pc{};
		bool read{};
		bool in_run{};
		SampledBlock block{};
		/* The runtime and the page changes numbered when it was stopped. */
		std::uint64_t epoch{};
		std::uint64_t serial{};
	};
	/* Merged [begin, end) byte offsets within one page's content. */
	using Ranges = std::vector<std::pair<std::uint16_t, std::uint16_t>>;

	[[nodiscard]] const SamplerCapacities &capacities() const noexcept;
	void run();
#ifndef UML_X86_GUEST_SAMPLER_TESTING
	void pass();
	void dump() noexcept;
#endif
	void sample(const Target &target, Raw &raw) noexcept;
	void record_locked(const SampledBlock &block, std::uint64_t epoch,
		std::uint64_t serial);
	/* The digest the page held at change number `serial`, if it is still
	 * known and described. */
	[[nodiscard]] std::optional<std::uint64_t> content_at(const PageKey &key,
		std::uint64_t serial) const;
	void count_pc_locked(std::uintptr_t pc, bool in_run);
	[[nodiscard]] std::optional<PageRecord> page_record(
		const TranslatedCode &code, std::uint64_t page,
		::uml::memory::GuestAddressSpace &memory, void *execution_context);
	void add_range(Ranges &ranges, std::uint16_t begin, std::uint16_t end);

	SamplerOptions options_;
	std::chrono::nanoseconds period_;
	/* A pass from enumeration to the count of its samples, and the dump the
	 * last slot's removal makes after it. */
	std::mutex pass_mutex_;
	/* The carriers: held across the suspension of a thread, so nothing a
	 * suspended thread may hold is taken under it. */
	std::mutex slots_mutex_;
	std::vector<std::unique_ptr<GuestSamplingSlot>> slots_;
	std::vector<Target> targets_;
	std::vector<Raw> raws_;
	/* The carriers a pass left out, each once. */
	std::unordered_set<thread_act_t> omitted_;
	/* The tables, taken by the executing threads at a translation and by the
	 * sampler outside every suspension. */
	mutable std::mutex tables_mutex_;
	std::mutex dump_mutex_;
	/* Counts the times the last slot went and a new one came: the guest
	 * kernel of a restarted runtime numbers its address spaces afresh. */
	std::atomic<std::uint64_t> epoch_{};
	/* Counts the changes of what a page holds, in the order the tables took
	 * them. It is read with a carrier stopped, which is why it is atomic. */
	std::atomic<std::uint64_t> serial_{};
	std::unordered_map<BlockKey, std::uint64_t, BlockKeyHash> blocks_;
	std::unordered_map<PageKey, PageEntry, PageKeyHash> pages_;
	std::size_t page_records_{};
	std::unordered_map<std::uint64_t, Ranges> code_;
	std::unordered_map<std::uintptr_t, std::uint64_t> host_;
	std::unordered_map<std::uintptr_t, std::uint64_t> gadget_;
	std::unordered_map<std::uintptr_t, std::string> symbols_;
	SamplerStatistics statistics_{};
	std::atomic_bool stop_{};
	std::thread worker_;
};

const SamplerCapacities &GuestSampler::capacities() const noexcept
{
#ifdef UML_X86_GUEST_SAMPLER_TESTING
	return options_.capacities;
#else
	static const SamplerCapacities defaults;
	return defaults;
#endif
}

GuestSampler::GuestSampler(SamplerOptions options)
	: options_{std::move(options)},
	  period_{std::chrono::nanoseconds{
		  1'000'000'000 / std::max(options_.hz, 1U)}}
{
	targets_.reserve(maximum_carriers);
	raws_.reserve(maximum_carriers);
#ifdef UML_X86_GUEST_SAMPLER_TESTING
	if (!options_.thread)
		return;
#endif
	/* Host signals are the guest's interrupts and must never be delivered
	 * to this thread; it inherits the blocked mask. */
	const BlockedSignals blocked;
#ifdef UML_X86_GUEST_SAMPLER_TESTING
	if (options_.fail_worker_start)
		throw std::system_error{std::make_error_code(
			std::errc::resource_unavailable_try_again)};
#endif
	worker_ = std::thread{[this] { run(); }};
}

GuestSampler::~GuestSampler()
{
	finish();
}

GuestSamplingSlot *GuestSampler::add()
{
	auto slot = std::make_unique<GuestSamplingSlot>();
	const std::scoped_lock lock{slots_mutex_};
	/* The first executor after none: the guest kernel behind it is a new
	 * one, whose address spaces number from the start again. */
	if (slots_.empty())
		epoch_.fetch_add(1, std::memory_order_relaxed);
	slots_.push_back(std::move(slot));
	return slots_.back().get();
}

void GuestSampler::bind(GuestSamplingSlot &slot) noexcept
{
	const auto self = pthread_mach_thread_np(pthread_self());
	if (slot.thread == self)
		return;
	const std::scoped_lock lock{slots_mutex_};
	if (slot.thread != MACH_PORT_NULL)
		mach_port_deallocate(mach_task_self(), slot.thread);
	slot.thread = mach_thread_self();
}

void GuestSampler::remove(GuestSamplingSlot &slot) noexcept
{
	bool last = false;
	{
		const std::scoped_lock lock{slots_mutex_};
		if (slot.thread != MACH_PORT_NULL)
			mach_port_deallocate(mach_task_self(), slot.thread);
		std::erase_if(slots_, [&](const auto &held) {
			return held.get() == &slot;
		});
		last = slots_.empty();
	}
	/* The emulator leaves through _Exit(), which skips atexit(), but the end
	 * of a run retires every executor first. Writing the profile when the
	 * last one goes keeps what was sampled since the previous periodic dump,
	 * all of a run shorter than one, and the pass that is under way counts
	 * its samples first. */
	if (last) {
		{
			const std::scoped_lock pass_lock{pass_mutex_};
		}
		dump();
	}
}

void GuestSampler::run()
{
	auto next = std::chrono::steady_clock::now();
	auto next_dump = next + dump_period;
	while (!stop_.load(std::memory_order_relaxed)) {
		try {
			pass();
		} catch (...) {
		}
		next += period_;
		const auto now = std::chrono::steady_clock::now();
		if (now >= next_dump) {
			dump();
			next_dump = now + dump_period;
		}
		if (next < now)
			next = now;
		std::this_thread::sleep_until(next);
	}
}

void GuestSampler::sample(const Target &target, Raw &raw) noexcept
{
#ifdef UML_X86_GUEST_SAMPLER_TESTING
	if (hooks.before_suspend)
		hooks.before_suspend();
#endif
	/* Between suspend and resume nothing may lock or allocate: the suspended
	 * thread can hold any lock, the allocator's included. */
	if (thread_suspend(target.thread) != KERN_SUCCESS)
		return;
	arm_thread_state64_t state{};
	mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
	const bool read = thread_get_state(target.thread, ARM_THREAD_STATE64,
		reinterpret_cast<thread_state_t>(&state), &count) == KERN_SUCCESS;
	raw.read = read;
	raw.pc = read ?
		static_cast<std::uintptr_t>(arm_thread_state64_get_pc(state)) : 0;
	/* Which run the carrier is in is read now, with it stopped: it may have
	 * entered one since it was chosen. A published run is alive while its
	 * thread is inside the bracket the run belongs to, and a suspended thread
	 * cannot leave it. The slot mutex is held by the caller, so the slots do
	 * not change; the search only reads. */
	const SampledRun *run = nullptr;
	if (read)
		for (const auto &slot : slots_)
			if (slot->thread == target.thread) {
				if (const auto *published =
					    slot->run.load(std::memory_order_acquire);
				    published != nullptr)
					run = published;
			}
	if (run != nullptr && run->context != nullptr && run->cpu != nullptr) {
		raw.in_run = true;
		raw.block.generation = run->generation;
		raw.block.begin = run->context->program_begin;
		raw.block.end = run->context->program_end;
		raw.block.thread = run->cpu->fs_base;
		raw.block.mode = run->cpu->execution_mode;
		/* Which content the block's page holds is settled when the sample
		 * counts; these two say when it was taken. */
		raw.epoch = epoch_.load(std::memory_order_relaxed);
		raw.serial = serial_.load(std::memory_order_acquire);
	}
	thread_resume(target.thread);
}

void GuestSampler::pass()
{
	const std::scoped_lock pass_lock{pass_mutex_};
	{
		const std::scoped_lock lock{slots_mutex_};
		/* One sample per carrier thread. This thread is never one: it would
		 * suspend itself. */
		const auto self = pthread_mach_thread_np(pthread_self());
		targets_.clear();
		raws_.clear();
		omitted_.clear();
		for (const auto &slot : slots_) {
			if (slot->thread == MACH_PORT_NULL || slot->thread == self)
				continue;
			if (std::any_of(targets_.begin(), targets_.end(),
				    [&](const Target &held) {
					    return held.thread == slot->thread;
				    }))
				continue;
			if (targets_.size() == maximum_carriers) {
				omitted_.insert(slot->thread);
				continue;
			}
			targets_.push_back({slot->thread});
		}
		for (const auto &target : targets_) {
			Raw raw;
			sample(target, raw);
			raws_.push_back(raw);
		}
		if (!omitted_.empty()) {
			const std::scoped_lock tables{tables_mutex_};
			statistics_.skipped_carriers += omitted_.size();
		}
	}
#ifdef UML_X86_GUEST_SAMPLER_TESTING
	if (hooks.before_aggregate)
		hooks.before_aggregate();
#endif
	const std::scoped_lock lock{tables_mutex_};
	++statistics_.passes;
	for (const auto &raw : raws_) {
		if (!raw.read)
			continue;
		try {
			if (raw.in_run)
				record_locked(raw.block, raw.epoch, raw.serial);
			count_pc_locked(raw.pc, raw.in_run);
		} catch (...) {
		}
	}
}

void GuestSampler::count_pc_locked(std::uintptr_t pc, bool in_run)
{
	++statistics_.samples;
	const auto count = [&](auto &table, std::size_t limit,
				std::uint64_t &dropped) {
		if (const auto found = table.find(pc); found != table.end())
			++found->second;
		else if (table.size() >= limit)
			++dropped;
		else
			table.emplace(pc, 1);
	};
	if (in_run) {
		++statistics_.guest;
		count(gadget_, capacities().gadgets, statistics_.dropped_gadgets);
	} else {
		++statistics_.host;
		count(host_, capacities().host, statistics_.dropped_host);
	}
}

std::optional<std::uint64_t> GuestSampler::content_at(const PageKey &key,
	std::uint64_t serial) const
{
	const auto found = pages_.find(key);
	if (found == pages_.end())
		return std::nullopt;
	const auto &entry = found->second;
	const PageVersion *held = nullptr;
	if (entry.current.serial != 0 && serial >= entry.current.serial)
		held = &entry.current;
	else if (entry.previous.serial != 0 && serial >= entry.previous.serial)
		held = &entry.previous;
	if (held == nullptr)
		return std::nullopt;
	const auto &records = entry.records;
	if (std::none_of(records.begin(), records.end(),
		    [&](const PageRecord &record) {
			    return record.digest == held->digest;
		    }))
		return std::nullopt;
	return held->digest;
}

void GuestSampler::record_locked(const SampledBlock &block,
	std::uint64_t epoch, std::uint64_t serial)
{
	/* The content the block was translated from is what its entry page held
	 * when the sample was taken: the page may have been translated again
	 * since, and a content whose record the table refused is not known. A
	 * sample of neither is counted apart rather than given another code's
	 * name. */
	const auto digest = content_at({epoch, block.generation,
		block.begin & ~std::uint64_t{code_page_size - 1}}, serial);
	if (!digest) {
		++statistics_.ambiguous;
		return;
	}
	const BlockKey key{epoch, block, *digest};
	if (const auto found = blocks_.find(key); found != blocks_.end()) {
		++found->second;
		return;
	}
	if (blocks_.size() >= capacities().blocks) {
		++statistics_.dropped_blocks;
		return;
	}
	blocks_.emplace(key, 1);
}

#ifdef UML_X86_GUEST_SAMPLER_TESTING
void GuestSampler::record(const SampledBlock &block) noexcept
{
	record_taken_at(block, serial_.load(std::memory_order_acquire));
}

void GuestSampler::record_taken_at(const SampledBlock &block,
	std::uint64_t serial) noexcept
{
	const std::scoped_lock lock{tables_mutex_};
	try {
		record_locked(block, epoch_.load(std::memory_order_relaxed), serial);
	} catch (...) {
		++statistics_.dropped_blocks;
	}
}

std::uint64_t GuestSampler::serial() const noexcept
{
	return serial_.load(std::memory_order_acquire);
}

void GuestSampler::record_pc(std::uintptr_t pc, bool in_run) noexcept
{
	const std::scoped_lock lock{tables_mutex_};
	try {
		count_pc_locked(pc, in_run);
	} catch (...) {
	}
}

std::size_t GuestSampler::symbol_cache_size() const noexcept
{
	return symbols_.size();
}
#endif

void GuestSampler::add_range(Ranges &ranges, std::uint16_t begin,
	std::uint16_t end)
{
	if (begin >= end)
		return;
	/* Every range that touches or overlaps the new one joins it. */
	auto first = std::find_if(ranges.begin(), ranges.end(),
		[&](const auto &held) { return held.second >= begin; });
	auto last = first;
	while (last != ranges.end() && last->first <= end) {
		begin = std::min(begin, last->first);
		end = std::max(end, last->second);
		++last;
	}
	first = ranges.erase(first, last);
	ranges.insert(first, {begin, end});
	if (ranges.size() <= range_limit)
		return;
	/* Past the limit the two ranges with the smallest gap merge, which
	 * over-states the covered bytes by that gap. */
	std::size_t closest = 0;
	for (std::size_t index = 1; index + 1 < ranges.size(); ++index)
		if (ranges[index + 1].first - ranges[index].second <
		    ranges[closest + 1].first - ranges[closest].second)
			closest = index;
	ranges[closest].second = ranges[closest + 1].second;
	ranges.erase(ranges.begin() + static_cast<std::ptrdiff_t>(closest) + 1);
}


std::optional<GuestSampler::PageRecord> GuestSampler::page_record(
	const TranslatedCode &code, std::uint64_t page,
	::uml::memory::GuestAddressSpace &memory, void *execution_context)
{
	/* Taken before the page is read: an observation of the page told to the
	 * tables after this number was reached overlapped this one. */
	const auto observed = serial_.load(std::memory_order_acquire);
	std::uint64_t identity = 0;
	std::uint64_t version = 0;
	bool immutable = false;
	bool stamped = false;
	::uml::memory::ExtendedCodePageStamp extended{};
	if (memory.extended_code_page_stamp(page, execution_context, extended)) {
		identity = extended.stamp.identity;
		version = extended.stamp.version;
		immutable = extended.immutable;
		stamped = true;
	} else {
		::uml::memory::CodePageStamp plain{};
		if (memory.code_page_stamp(page, execution_context, plain)) {
			identity = plain.identity;
			version = plain.version;
			stamped = true;
		}
	}
	const PageKey key{epoch_.load(std::memory_order_relaxed),
		code.generation, page};
	PageRecord record;
	bool hashed = false;
	{
		const std::scoped_lock lock{tables_mutex_};
		if (const auto found = pages_.find(key); found != pages_.end() &&
		    !found->second.records.empty()) {
			const auto &newest = found->second.records.back();
			if (stamped && newest.stamp_identity == identity &&
			    newest.stamp_version == version) {
				record = newest;
				hashed = true;
			}
		}
	}
	if (!hashed) {
		/* The page's content is read and hashed outside the table's lock. */
		std::array<std::byte, code_page_size> bytes;
		if (!memory.fetch(page, bytes))
			return std::nullopt;
		record = PageRecord{};
		record.digest = code_page_digest(bytes);
		record.stamp_identity = identity;
		record.stamp_version = version;
		record.immutable = immutable;
#ifdef UML_X86_GUEST_SAMPLER_TESTING
		if (hooks.after_copy)
			hooks.after_copy();
#endif
	}
	/* The run of pages around this one that the host sees with the same
	 * protection, taken afresh each time: a neighbour's mapping can change
	 * while this page's content does not. The guest kernel's own mapping
	 * boundaries are not visible to the host, so a run can span several. */
	const auto protection = protection_of(memory, page);
	record.readable = protection.readable;
	record.writable = protection.writable;
	record.executable = protection.executable;
	record.capped = false;
	const auto same_protection = [&](std::uint64_t other) {
		const auto theirs = protection_of(memory, other);
		return theirs.mapped() && theirs == protection;
	};
	record.run_begin = page;
	for (std::size_t index = 0; index < run_page_limit; ++index) {
		if (record.run_begin == 0 ||
		    !same_protection(record.run_begin - code_page_size))
			break;
		record.run_begin -= code_page_size;
		record.capped = record.capped || index + 1 == run_page_limit;
	}
	record.run_end = page + code_page_size;
	for (std::size_t index = 0; index < run_page_limit; ++index) {
		if (record.run_end + code_page_size < record.run_end ||
		    !same_protection(record.run_end))
			break;
		record.run_end += code_page_size;
		record.capped = record.capped || index + 1 == run_page_limit;
	}
	const std::scoped_lock lock{tables_mutex_};
	const auto found = pages_.find(key);
	if (found == pages_.end() && page_records_ >= capacities().pages) {
		++statistics_.dropped_pages;
		return record;
	}
	auto &entry = found != pages_.end() ? found->second : pages_[key];
	auto &records = entry.records;
	const auto same = std::find_if(records.begin(), records.end(),
		[&](const PageRecord &held) { return held.digest == record.digest; });
	if (same != records.end()) {
		*same = record;
		std::rotate(same, same + 1, records.end());
	} else if (page_records_ >= capacities().pages) {
		++statistics_.dropped_pages;
	} else {
		records.push_back(record);
		++page_records_;
	}
	/* From here the page holds this content, which the samples taken from
	 * now on name; those taken before keep the one they were taken in. The
	 * change is numbered whether or not the record fits. Another
	 * observation told to the tables while this one read the page may have
	 * seen a later content than this one did, and which of the two is the
	 * later one is not known: the page then holds no known content until
	 * the next translation of it, which no other overlaps. */
	const auto installed = serial_.fetch_add(1, std::memory_order_acq_rel) + 1;
	const bool overlapped = entry.last_install > observed;
	entry.last_install = installed;
	if (entry.current.digest != record.digest &&
	    !(overlapped && entry.current.digest == 0 && entry.current.serial != 0)) {
		entry.previous = entry.current;
		entry.current = {installed,
			overlapped && entry.current.serial != 0 ? 0 : record.digest};
	}
	statistics_.pages = page_records_;
	return record;
}

void GuestSampler::translated(const TranslatedCode &code,
	::uml::memory::GuestAddressSpace &memory,
	void *execution_context) noexcept
{
	try {
		{
			const std::scoped_lock lock{tables_mutex_};
			++statistics_.translations;
		}
		if (code.length == 0)
			return;
		const auto last = code.address + code.length - 1;
		for (auto page = code.address & ~std::uint64_t{code_page_size - 1};
		     page <= last; page += code_page_size) {
			const auto record = page_record(
				code, page, memory, execution_context);
			if (record) {
				const auto begin = std::max(code.address, page) - page;
				const auto end = std::min(
					code.address + code.length, page + code_page_size) - page;
				const std::scoped_lock lock{tables_mutex_};
				const auto found = code_.find(record->digest);
				if (found != code_.end())
					add_range(found->second,
						static_cast<std::uint16_t>(begin),
						static_cast<std::uint16_t>(end));
				else if (code_.size() >= capacities().code)
					++statistics_.dropped_code;
				else
					add_range(code_[record->digest],
						static_cast<std::uint16_t>(begin),
						static_cast<std::uint16_t>(end));
			}
			if (page + code_page_size < page)
				break;
		}
	} catch (...) {
		const std::scoped_lock lock{tables_mutex_};
		++statistics_.dropped_code;
	}
}

#ifdef UML_X86_GUEST_SAMPLER_TESTING
SamplerStatistics GuestSampler::statistics() const
{
	const std::scoped_lock lock{tables_mutex_};
	return statistics_;
}
#endif

void GuestSampler::finish() noexcept
{
	stop_.store(true, std::memory_order_relaxed);
	if (worker_.joinable())
		worker_.join();
	dump();
}

void GuestSampler::dump() noexcept
{
	if (options_.path.empty())
		return;
	try {
		const std::scoped_lock dump_lock{dump_mutex_};
		struct Block final {
			BlockKey key;
			std::uint64_t count;
		};
		struct Page final {
			PageKey key;
			PageRecord record;
		};
		std::vector<Block> blocks;
		std::vector<Page> pages;
		std::vector<std::pair<std::uint64_t, Ranges>> code;
		std::vector<std::pair<std::uintptr_t, std::uint64_t>> host;
		std::vector<std::pair<std::uintptr_t, std::uint64_t>> gadgets;
		SamplerStatistics statistics;
		{
			const std::scoped_lock lock{tables_mutex_};
			statistics = statistics_;
			blocks.reserve(blocks_.size());
			for (const auto &[key, count] : blocks_)
				blocks.push_back({key, count});
			/* Only pages a sampled block lies on are written, each in the
			 * content the block was translated from: the rest are known by
			 * their digests alone. */
			for (const auto &entry : blocks_) {
				const auto &block = entry.first.block;
				const auto first = block.begin & ~std::uint64_t{code_page_size - 1};
				for (auto page = first;
				     page < std::max(block.end, block.begin + 1);
				     page += code_page_size) {
					const auto found = pages_.find(
						{entry.first.epoch, block.generation, page});
					if (found != pages_.end()) {
						const auto &records = found->second.records;
						const auto wanted = std::find_if(records.begin(),
							records.end(), [&](const PageRecord &held) {
								return page == first &&
									held.digest == entry.first.digest;
							});
						if (wanted != records.end())
							pages.push_back({found->first, *wanted});
						else if (page != first && !records.empty())
							pages.push_back({found->first, records.back()});
					}
					if (page + code_page_size < page)
						break;
				}
			}
			code.assign(code_.begin(), code_.end());
			host.assign(host_.begin(), host_.end());
			gadgets.assign(gadget_.begin(), gadget_.end());
		}
		std::ranges::sort(blocks, [](const Block &a, const Block &b) {
			if (a.count != b.count)
				return a.count > b.count;
			if (a.key.epoch != b.key.epoch)
				return a.key.epoch < b.key.epoch;
			if (a.key.block.generation != b.key.block.generation)
				return a.key.block.generation < b.key.block.generation;
			return a.key.block.begin < b.key.block.begin;
		});
		const auto page_order = [](const Page &a, const Page &b) {
			if (a.key.epoch != b.key.epoch)
				return a.key.epoch < b.key.epoch;
			if (a.key.generation != b.key.generation)
				return a.key.generation < b.key.generation;
			if (a.key.page != b.key.page)
				return a.key.page < b.key.page;
			return a.record.digest < b.record.digest;
		};
		std::ranges::sort(pages, page_order);
		pages.erase(std::unique(pages.begin(), pages.end(),
			[](const Page &a, const Page &b) {
				return a.key == b.key && a.record.digest == b.record.digest;
			}), pages.end());
		std::ranges::sort(code, [](const auto &a, const auto &b) {
			return a.first < b.first;
		});

		const auto name_of = [&](std::uintptr_t pc) -> std::string {
			if (const auto found = symbols_.find(pc); found != symbols_.end())
				return found->second;
			auto name = host_symbol(pc);
			if (symbols_.size() < capacities().symbols)
				symbols_.emplace(pc, name);
			return name;
		};
		std::unordered_map<std::string, std::uint64_t> host_names;
		std::unordered_map<std::string, std::uint64_t> gadget_names;
		for (const auto &[pc, count] : host)
			host_names[name_of(pc)] += count;
		for (const auto &[pc, count] : gadgets)
			gadget_names[name_of(pc)] += count;
		const auto ranked = [](const auto &names) {
			std::vector<std::pair<std::uint64_t, std::string>> list;
			for (const auto &[name, count] : names)
				list.emplace_back(count, name);
			std::ranges::sort(list, std::greater{});
			return list;
		};
		const auto llu = [](std::uint64_t value) {
			return static_cast<unsigned long long>(value);
		};
		const auto write = [&](std::FILE *out) {
			std::fprintf(out,
				"# x86 guest code samples\tpasses %llu\tsamples %llu\t"
				"guest %llu\thost %llu\ttranslations %llu\t"
				"ambiguous %llu\t"
				"dropped blocks %llu\tdropped pages %llu\t"
				"dropped code %llu\tdropped host %llu\t"
				"dropped gadgets %llu\tskipped carriers %llu\t"
				"failed dumps %llu\n",
				llu(statistics.passes), llu(statistics.samples),
				llu(statistics.guest), llu(statistics.host),
				llu(statistics.translations), llu(statistics.ambiguous),
				llu(statistics.dropped_blocks),
				llu(statistics.dropped_pages), llu(statistics.dropped_code),
				llu(statistics.dropped_host), llu(statistics.dropped_gadgets),
				llu(statistics.skipped_carriers), llu(statistics.failed_dumps));
			std::fprintf(out, "# block\tcount\tepoch\tgeneration\tbegin\tend\t"
				"mode\tthread\tdigest\n");
			for (const auto &entry : blocks) {
				const auto &block = entry.key.block;
				std::fprintf(out, "block\t%llu\t%llu\t%llu\t%#llx\t%#llx\t%s\t"
					"%#llx\t%#llx\n", llu(entry.count), llu(entry.key.epoch),
					llu(block.generation), llu(block.begin), llu(block.end),
					mode_name(block.mode), llu(block.thread),
					llu(entry.key.digest));
			}
			std::fprintf(out, "# page\tepoch\tgeneration\taddress\tdigest\t"
				"protection\timmutable\trun begin\trun end\tcapped\n");
			for (const auto &[key, record] : pages)
				std::fprintf(out, "page\t%llu\t%llu\t%#llx\t%#llx\t%s\t%d\t"
					"%#llx\t%#llx\t%d\n", llu(key.epoch), llu(key.generation),
					llu(key.page), llu(record.digest),
					protection_name({record.readable, record.writable,
						record.executable}).c_str(),
					record.immutable ? 1 : 0, llu(record.run_begin),
					llu(record.run_end), record.capped ? 1 : 0);
			std::fprintf(out, "# code\tdigest\tbyte ranges within the page\n");
			for (const auto &[digest, ranges] : code) {
				std::fprintf(out, "code\t%#llx\t", llu(digest));
				for (std::size_t index = 0; index < ranges.size(); ++index)
					std::fprintf(out, "%s%x-%x", index == 0 ? "" : ",",
						static_cast<unsigned>(ranges[index].first),
						static_cast<unsigned>(ranges[index].second));
				std::fputc('\n', out);
			}
			std::fprintf(out, "# host\tcount\tsymbol\n");
			for (const auto &[count, name] : ranked(host_names))
				std::fprintf(out, "host\t%llu\t%s\n", llu(count), name.c_str());
			std::fprintf(out, "# gadget\tcount\tsymbol\n");
			for (const auto &[count, name] : ranked(gadget_names))
				std::fprintf(out, "gadget\t%llu\t%s\n", llu(count),
					name.c_str());
		};

		/* A file of this dump's own, made new: the profile's name with a
		 * suffix may already be someone else's file, and the profile that is
		 * there stays until a whole new one is. */
		static std::atomic<unsigned> serial{};
		std::string temporary;
		int descriptor = -1;
		for (int attempt = 0; attempt < temporary_attempts; ++attempt) {
			temporary = options_.path + "." + std::to_string(getpid()) + "." +
				std::to_string(serial.fetch_add(1)) + ".tmp";
			descriptor = open(temporary.c_str(),
				O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0666);
			if (descriptor >= 0 || errno != EEXIST)
				break;
		}
		bool written = false;
		if (descriptor >= 0) {
			if (std::FILE *out = fdopen(descriptor, "w"); out != nullptr) {
				write(out);
				bool ok = std::ferror(out) == 0;
#ifdef UML_X86_GUEST_SAMPLER_TESTING
				if (hooks.fail_write) {
					ok = false;
					hooks.fail_write = false;
				}
#endif
				ok = std::fclose(out) == 0 && ok;
				written = ok && std::rename(temporary.c_str(),
					options_.path.c_str()) == 0;
			} else {
				close(descriptor);
			}
			if (!written)
				unlink(temporary.c_str());
		}
		if (!written) {
			const std::scoped_lock lock{tables_mutex_};
			++statistics_.failed_dumps;
		}
	} catch (...) {
	}
}

/* The process's sampler: null unless DARWIN_UML_X86_GUEST_SAMPLES is set. */
GuestSampler *global_sampler() noexcept
{
	/* Never destroyed: carriers may still enter and leave while the process
	 * exits, and their slots live in the sampler. */
	static GuestSampler *const instance = []() -> GuestSampler * {
		try {
			auto options = sampler_options_from_setting(
				std::getenv("DARWIN_UML_X86_GUEST_SAMPLES"));
			if (!options)
				return nullptr;
			auto *created = new GuestSampler{std::move(*options)};
			std::atexit([] {
				if (auto *sampler = global_sampler())
					sampler->finish();
			});
			return created;
		} catch (...) {
			return nullptr;
		}
	}();
	return instance;
}

#ifdef UML_X86_GUEST_SAMPLER_TESTING
class Facade final : public SamplerUnderTest {
public:
	explicit Facade(SamplerOptions options) : sampler_{std::move(options)} {}
	GuestSamplingSlot *add() override { return sampler_.add(); }
	void remove(GuestSamplingSlot &slot) noexcept override { sampler_.remove(slot); }
	void bind(GuestSamplingSlot &slot) noexcept override { sampler_.bind(slot); }
	void translated(const TranslatedCode &code,
		::uml::memory::GuestAddressSpace &memory,
		void *execution_context) noexcept override
	{
		sampler_.translated(code, memory, execution_context);
	}
	void pass() override { sampler_.pass(); }
	void record(const SampledBlock &block) noexcept override { sampler_.record(block); }
	void record_taken_at(const SampledBlock &block,
		std::uint64_t serial) noexcept override
	{
		sampler_.record_taken_at(block, serial);
	}
	std::uint64_t serial() const noexcept override { return sampler_.serial(); }
	void record_pc(std::uintptr_t pc, bool in_run) noexcept override
	{
		sampler_.record_pc(pc, in_run);
	}
	SamplerStatistics statistics() const override { return sampler_.statistics(); }
	std::size_t symbol_cache_size() const noexcept override
	{
		return sampler_.symbol_cache_size();
	}
	void dump() noexcept override { sampler_.dump(); }
	void before_suspend(std::function<void()> action) override
	{
		sampler_.hooks.before_suspend = std::move(action);
	}
	void before_aggregate(std::function<void()> action) override
	{
		sampler_.hooks.before_aggregate = std::move(action);
	}
	void after_page_copy(std::function<void()> action) override
	{
		sampler_.hooks.after_copy = std::move(action);
	}
	void fail_next_write() noexcept override { sampler_.hooks.fail_write = true; }

private:
	GuestSampler sampler_;
};
#endif

} // namespace

#ifdef UML_X86_GUEST_SAMPLER_TESTING
std::unique_ptr<SamplerUnderTest> make_sampler_under_test(SamplerOptions options)
{
	return std::make_unique<Facade>(std::move(options));
}

std::optional<SamplerOptions> parse_sampler_setting(const char *setting)
{
	return sampler_options_from_setting(setting);
}
#endif

GuestSamplingSlot *guest_sampling_register() noexcept
{
	auto *sampler = global_sampler();
	if (sampler == nullptr)
		return nullptr;
	try {
		return sampler->add();
	} catch (...) {
		return nullptr;
	}
}

void guest_sampling_unregister(GuestSamplingSlot &slot) noexcept
{
	global_sampler()->remove(slot);
}

void guest_sampling_enter(GuestSamplingSlot &slot, const SampledRun &run) noexcept
{
	global_sampler()->bind(slot);
	slot.run.store(&run, std::memory_order_release);
}

void guest_sampling_leave(GuestSamplingSlot &slot, const SampledRun *outer) noexcept
{
	slot.run.store(outer, std::memory_order_release);
}

void guest_sampling_translated(const TranslatedCode &code,
	::uml::memory::GuestAddressSpace &memory,
	void *execution_context) noexcept
{
	global_sampler()->translated(code, memory, execution_context);
}

} // namespace uml::cpu::x86_64::gadgets::diagnostics
