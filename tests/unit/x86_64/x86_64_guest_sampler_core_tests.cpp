/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The x86-64 guest sampler's own logic (gadgets/guest_sampler_core.hpp), run
 * on the build of it that carries test controls
 * (uml_x86_64_guest_sampler_test_variant): which run a suspended carrier is
 * in, what a sample is tagged with, what the profile file does to what is
 * already there, and the bounds of every table. The product object has no
 * such controls; the executor-driven rows are x86_64_gadget_sampler_tests.
 *
 * usage: x86_64_guest_sampler_core_tests MODE
 *   digest settings bounded worker-start dump order attribution content
 *   protection tables carriers */
#include "cpu/x86_64/code_page_digest.hpp"
#include "cpu/x86_64/cpu_state.hpp"
#include "cpu/x86_64/gadgets/guest_sampler_core.hpp"
#include "cpu/x86_64/gadgets/native_entry.hpp"
#include "require.hpp"
#include "scratch_directory.hpp"
#include "x86_64_flat_memory.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include <pthread.h>
#include <signal.h>

namespace {

using uml::testing::fail;
using uml::testing::require;
namespace x86_64 = uml::cpu::x86_64;
namespace gadgets = uml::cpu::x86_64::gadgets;
namespace diagnostics = uml::cpu::x86_64::gadgets::diagnostics;
using Memory = uml::test::x86_64_flat_memory::FlatMemory;
using uml::memory::MemoryAccess;

constexpr std::uint64_t page = 0x1000;

/* A private directory in the test's scratch directory, removed with it. */
struct Scratch final {
	Scratch() : subdirectory{"x86-sampler-XXXXXX"} {}
	[[nodiscard]] const std::filesystem::path &directory() const noexcept
	{
		return subdirectory.path();
	}
	uml::testing::ScratchSubdirectory subdirectory;
};

[[nodiscard]] diagnostics::SamplerOptions options_for(
	const std::filesystem::path &path)
{
	diagnostics::SamplerOptions options;
	options.path = path.string();
	options.thread = false;
	return options;
}

/* The lines of the profile, split at tabs, by their first field. */
using Lines = std::multimap<std::string, std::vector<std::string>>;

[[nodiscard]] Lines read_profile(const std::filesystem::path &path,
	std::string &header)
{
	std::ifstream in{path};
	require(in.good(), "the profile was not written");
	Lines lines;
	std::string line;
	while (std::getline(in, line)) {
		if (line.rfind("# x86 guest code samples", 0) == 0)
			header = line;
		if (line.empty() || line.front() == '#')
			continue;
		std::vector<std::string> fields;
		std::stringstream stream{line};
		std::string field;
		while (std::getline(stream, field, '\t'))
			fields.push_back(field);
		lines.emplace(fields.front(),
			std::vector<std::string>(fields.begin() + 1, fields.end()));
	}
	return lines;
}

[[nodiscard]] std::string slurp(const std::filesystem::path &path)
{
	std::ifstream in{path, std::ios::binary};
	return {std::istreambuf_iterator<char>{in}, {}};
}

[[nodiscard]] std::uint64_t number(const std::string &text)
{
	return std::strtoull(text.c_str(), nullptr, 0);
}

[[nodiscard]] std::uint64_t header_value(
	const std::string &header, std::string_view key)
{
	const auto needle = "\t" + std::string{key} + " ";
	const auto at = header.find(needle);
	require(at != std::string::npos, "the header lacks a count");
	return std::strtoull(header.c_str() + at + needle.size(), nullptr, 10);
}

[[nodiscard]] std::uint64_t digest_of(Memory &memory, std::uint64_t address)
{
	return x86_64::code_page_digest(
		std::span<const std::byte, x86_64::code_page_size>{
			memory.at(address), x86_64::code_page_size});
}

/* A thread that stands for a vCPU carrier: it binds a slot of the sampler
 * and waits, and the test publishes the run it is "in". */
class Carrier final {
public:
	explicit Carrier(diagnostics::SamplerUnderTest &sampler)
		: sampler_{sampler}, slot_{sampler.add()}
	{
		run_.context = &context_;
		run_.cpu = &cpu_;
		thread_ = std::thread{[this] {
			sampler_.bind(*slot_);
			bound_.store(true);
			while (!stop_.load())
				std::this_thread::sleep_for(std::chrono::milliseconds{1});
		}};
		while (!bound_.load())
			std::this_thread::sleep_for(std::chrono::milliseconds{1});
	}

	~Carrier()
	{
		stop_.store(true);
		thread_.join();
		if (!removed_)
			sampler_.remove(*slot_);
	}

	/* The carrier enters a native run in the block [begin, end). */
	void enter(std::uint64_t generation, std::uint64_t begin, std::uint64_t end)
	{
		context_.program_begin = begin;
		context_.program_end = end;
		run_.generation = generation;
		cpu_.fs_base = 0x7000;
		slot_->run.store(&run_, std::memory_order_release);
	}

	void leave()
	{
		slot_->run.store(nullptr, std::memory_order_release);
	}

	/* The slot goes, as an executor's does at its end. */
	void remove()
	{
		removed_ = true;
		sampler_.remove(*slot_);
	}

private:
	diagnostics::SamplerUnderTest &sampler_;
	diagnostics::GuestSamplingSlot *slot_;
	gadgets::NativeExecutionContext context_{};
	x86_64::CpuState cpu_{};
	diagnostics::SampledRun run_{};
	std::atomic_bool bound_{};
	std::atomic_bool stop_{};
	bool removed_{};
	std::thread thread_;
};

/* An address space with the protection of each page named, and, when asked
 * to, a stamp that never changes: what a restarted guest kernel's first
 * address space could say as well. */
class GuestMemory final : public uml::memory::GuestAddressSpace {
public:
	struct Mode final {
		bool readable{};
		bool writable{};
		bool executable{};
	};

	explicit GuestMemory(bool stamped = false) : stamped_{stamped} {}

	void load(std::uint64_t address, std::initializer_list<std::uint8_t> bytes)
	{
		flat_.load(address, bytes);
	}
	void map(std::uint64_t address, Mode mode) { modes_[address / page] = mode; }

	[[nodiscard]] bool read(std::uint64_t address,
		std::span<std::byte> destination) override
	{
		return flat_.read(address, destination);
	}
	[[nodiscard]] bool write(std::uint64_t address,
		std::span<const std::byte> source) override
	{
		return flat_.write(address, source);
	}
	[[nodiscard]] bool validate_access(std::uint64_t address, std::size_t,
		MemoryAccess access) override
	{
		const auto found = modes_.find(address / page);
		if (found == modes_.end())
			return false;
		switch (access) {
		case MemoryAccess::read:
			return found->second.readable;
		case MemoryAccess::write:
			return found->second.writable;
		default:
			return found->second.executable;
		}
	}
	[[nodiscard]] bool code_page_stamp(std::uint64_t, void *,
		uml::memory::CodePageStamp &stamp) noexcept override
	{
		if (!stamped_)
			return false;
		stamp = {1, 1};
		return true;
	}

private:
	Memory flat_{0x5000};
	std::map<std::uint64_t, Mode> modes_;
	bool stamped_;
};

void digest_has_sixty_four_independent_bits()
{
	std::array<std::byte, x86_64::code_page_size> zero{};
	require(x86_64::code_page_digest(zero) == 0xad7f'acb2'586f'c6e9ULL,
		"digest of a zero page");
	std::array<std::byte, x86_64::code_page_size> ramp{};
	for (std::size_t index = 0; index < ramp.size(); ++index)
		ramp[index] = static_cast<std::byte>(index & 0xffU);
	require(x86_64::code_page_digest(ramp) == 0xc8f5'd034'1d54'd951ULL,
		"digest of the byte ramp");
	/* Two CRC-32 of a page differ by one constant, which left 32 bits: the
	 * halves of these digests must not. */
	std::vector<std::uint64_t> differences;
	for (unsigned index = 0; index < 12; ++index) {
		std::array<std::byte, x86_64::code_page_size> sample{};
		for (std::size_t at = 0; at < sample.size(); ++at)
			sample[at] = static_cast<std::byte>(at * 7 + index * 13 + (at >> 3));
		const auto digest = x86_64::code_page_digest(sample);
		differences.push_back((digest >> 32U) ^ (digest & 0xffff'ffffULL));
	}
	std::sort(differences.begin(), differences.end());
	require(std::unique(differences.begin(), differences.end()) ==
		differences.end(), "the two halves of a digest are independent");
	require(x86_64::unreserved_digest(0) == 1 &&
		x86_64::unreserved_digest(~std::uint64_t{0}) == 1 &&
		x86_64::unreserved_digest(2) == 2,
		"the reserved values never name a page");
}

void setting_names_a_path_and_a_rate()
{
	require(!diagnostics::parse_sampler_setting(nullptr),
		"no setting is off");
	require(!diagnostics::parse_sampler_setting(""),
		"an empty setting is off");
	require(!diagnostics::parse_sampler_setting(":5"),
		"a rate alone names no path");
	auto plain = diagnostics::parse_sampler_setting("/p/profile");
	require(plain && plain->path == "/p/profile" && plain->hz == 1000,
		"a path takes the default rate");
	auto rated = diagnostics::parse_sampler_setting("/p/profile:250");
	require(rated && rated->path == "/p/profile" && rated->hz == 250,
		"PATH:HZ names both");
	auto colon = diagnostics::parse_sampler_setting("/p:q/profile");
	require(colon && colon->path == "/p:q/profile" && colon->hz == 1000,
		"a colon that is not followed by a rate belongs to the path");
}

void tables_are_bounded()
{
	Scratch scratch;
	auto options = options_for(scratch.directory() / "profile.tsv");
	options.capacities.blocks = 3;
	options.capacities.pages = 2;
	options.capacities.code = 2;
	const auto sampler_owner = diagnostics::make_sampler_under_test(options);
	auto &sampler = *sampler_owner;
	[[maybe_unused]] auto *slot = sampler.add();

	/* Three pages with different content into room for two pages and two
	 * contents. */
	Memory memory{16384};
	for (std::uint64_t index = 0; index < 3; ++index)
		memory.load(index * page, {0x90, static_cast<std::uint8_t>(index + 1)});
	for (std::uint64_t index = 0; index < 3; ++index)
		sampler.translated({1, index * page, 2}, memory, nullptr);
	auto statistics = sampler.statistics();
	require(statistics.translations == 3, "three translations were told");
	require(statistics.dropped_pages == 1, "the third page did not fit");
	require(statistics.dropped_code == 1, "the third content did not fit");

	/* Five distinct blocks into a table of three: two are dropped, and a
	 * block the table holds still counts. */
	for (std::uint64_t index = 0; index < 5; ++index)
		sampler.record({1, 0x1000 + index * 16, 0x1004 + index * 16, 9,
			x86_64::ExecutionMode::long64});
	sampler.record({1, 0x1000, 0x1004, 9, x86_64::ExecutionMode::long64});
	statistics = sampler.statistics();
	require(statistics.dropped_blocks == 2, "two blocks did not fit");
	/* The page the third translation could not hold has no content to name
	 * a block of it by. */
	sampler.record({1, 0x2000, 0x2004, 9, x86_64::ExecutionMode::long64});
	require(sampler.statistics().ambiguous == 1 &&
		sampler.statistics().dropped_blocks == 2,
		"a block of a page that was refused is counted apart");

	/* A pass with no carrier is a pass and nothing more. */
	sampler.pass();
	require(sampler.statistics().passes == 1 && sampler.statistics().samples == 0,
		"an empty pass counts itself");

	sampler.dump();
	std::string header;
	const auto lines = read_profile(options.path, header);
	require(lines.count("block") == 3, "three blocks were kept");
	for (const auto &[kind, fields] : lines)
		if (kind == "block" && number(fields[3]) == 0x1000)
			require(number(fields[0]) == 2, "a held block counts again");
	require(header_value(header, "dropped blocks") == 2 &&
		header_value(header, "dropped pages") == 1 &&
		header_value(header, "dropped code") == 1 &&
		header_value(header, "ambiguous") == 1,
		"the header says what was refused");
}

/* A worker that cannot start must not leave the thread's signal mask the way
 * the start blocked it. */
void failed_worker_start_restores_the_signal_mask()
{
	sigset_t unblock;
	sigemptyset(&unblock);
	sigaddset(&unblock, SIGALRM);
	sigaddset(&unblock, SIGUSR1);
	pthread_sigmask(SIG_UNBLOCK, &unblock, nullptr);
	diagnostics::SamplerOptions options;
	options.hz = 100;
	options.fail_worker_start = true;
	bool threw = false;
	try {
		const auto sampler = diagnostics::make_sampler_under_test(options);
		require(sampler != nullptr, "a sampler");
	} catch (const std::system_error &) {
		threw = true;
	}
	require(threw, "the worker's failure is the constructor's");
	sigset_t now;
	pthread_sigmask(SIG_BLOCK, nullptr, &now);
	require(sigismember(&now, SIGALRM) == 0 && sigismember(&now, SIGUSR1) == 0,
		"the carrier's signals are not left blocked");
	/* A sampler that starts leaves them as they were too. */
	options.fail_worker_start = false;
	{
		const auto sampler = diagnostics::make_sampler_under_test(options);
		require(sampler != nullptr, "a sampler");
	}
	pthread_sigmask(SIG_BLOCK, nullptr, &now);
	require(sigismember(&now, SIGALRM) == 0 && sigismember(&now, SIGUSR1) == 0,
		"nor after a start that worked");
}

void dump_keeps_what_it_does_not_own()
{
	Scratch scratch;
	const auto path = scratch.directory() / "profile.tsv";
	/* A file of the profile's name plus a suffix that something else owns. */
	const auto sibling = scratch.directory() / "profile.tsv.tmp";
	{
		std::ofstream out{sibling};
		out << "someone else's file\n";
	}
	const auto sampler_owner = diagnostics::make_sampler_under_test(options_for(path));
	auto &sampler = *sampler_owner;
	[[maybe_unused]] auto *slot = sampler.add();
	Memory memory{0x5000};
	memory.load(0x1000, {0x90, 0xeb, 0xfd});
	memory.load(0x2000, {0x90, 0x90, 0xeb, 0xfc});
	sampler.translated({1, 0x1000, 3}, memory, nullptr);
	sampler.translated({1, 0x2000, 4}, memory, nullptr);
	sampler.record({1, 0x1000, 0x1005, 9, x86_64::ExecutionMode::long64});
	sampler.dump();
	require(slurp(sibling) == "someone else's file\n",
		"a dump leaves a sibling file alone");
	const auto first = slurp(path);
	require(first.find("# x86 guest code samples") == 0, "the profile is there");
	std::size_t files = 0;
	for ([[maybe_unused]] const auto &entry :
		std::filesystem::directory_iterator{scratch.directory()})
		++files;
	require(files == 2, "no temporary file remains");

	/* A write that fails keeps the profile that was there. */
	sampler.record({1, 0x2000, 0x2005, 9, x86_64::ExecutionMode::long64});
	sampler.fail_next_write();
	sampler.dump();
	require(slurp(path) == first, "a failed write does not replace the profile");
	files = 0;
	for ([[maybe_unused]] const auto &entry :
		std::filesystem::directory_iterator{scratch.directory()})
		++files;
	require(files == 2, "a failed write leaves no temporary file");
	require(sampler.statistics().failed_dumps == 1, "the failure is counted");
	sampler.dump();
	std::string header;
	const auto lines = read_profile(path, header);
	require(lines.count("block") == 2 && header_value(header, "failed dumps") == 1,
		"the next dump writes it all and says what failed");
}

/* A carrier that enters a native run after it was chosen and before it was
 * stopped is a guest sample; one that left is a host sample. */
void attribution_is_read_with_the_carrier_stopped()
{
	diagnostics::SamplerOptions options;
	options.thread = false;
	const auto sampler_owner = diagnostics::make_sampler_under_test(options);
	auto &sampler = *sampler_owner;
	Carrier carrier{sampler};
	sampler.before_suspend([&] { carrier.enter(7, 0x1000, 0x1005); });
	sampler.pass();
	auto statistics = sampler.statistics();
	require(statistics.samples == 1 && statistics.guest == 1 &&
		statistics.host == 0,
		"a carrier that entered a run before it stopped is in it");
	sampler.before_suspend([&] { carrier.leave(); });
	sampler.pass();
	statistics = sampler.statistics();
	require(statistics.samples == 2 && statistics.guest == 1 &&
		statistics.host == 1,
		"a carrier that left a run before it stopped is not in it");
}

void a_pass_never_suspends_its_own_thread()
{
	diagnostics::SamplerOptions options;
	options.thread = false;
	const auto sampler_owner = diagnostics::make_sampler_under_test(options);
	auto &sampler = *sampler_owner;
	auto *own = sampler.add();
	std::promise<void> done;
	auto finished = done.get_future();
	std::thread thread{[&] {
		sampler.bind(*own);
		sampler.pass();
		done.set_value();
	}};
	if (finished.wait_for(std::chrono::seconds{20}) != std::future_status::ready)
		fail("a pass on a carrier's own thread did not return");
	thread.join();
	require(sampler.statistics().passes == 1 && sampler.statistics().samples == 0,
		"the thread that sampled was not sampled");
	sampler.remove(*own);
}

/* The profile the last slot's removal writes holds the samples of the pass
 * that was under way. */
void last_removal_waits_for_the_pass_in_flight()
{
	Scratch scratch;
	const auto path = scratch.directory() / "profile.tsv";
	auto options = options_for(path);
	const auto sampler_owner = diagnostics::make_sampler_under_test(options);
	auto &sampler = *sampler_owner;
	Carrier carrier{sampler};
	Memory memory{0x5000};
	memory.load(0x1000, {0x90, 0x90, 0x90, 0xeb, 0xfb});
	sampler.translated({7, 0x1000, 5}, memory, nullptr);
	carrier.enter(7, 0x1000, 0x1005);
	std::atomic_bool in_pass{};
	std::promise<void> release;
	auto released = release.get_future().share();
	sampler.before_aggregate([&] {
		in_pass.store(true);
		released.wait();
	});
	std::thread passing{[&] { sampler.pass(); }};
	while (!in_pass.load())
		std::this_thread::sleep_for(std::chrono::milliseconds{1});
	std::atomic_bool removed{};
	std::thread removing{[&] {
		carrier.remove();
		removed.store(true);
	}};
	std::this_thread::sleep_for(std::chrono::milliseconds{200});
	require(!removed.load(),
		"the last removal went ahead of the pass that was counting");
	release.set_value();
	passing.join();
	removing.join();
	std::string header;
	const auto lines = read_profile(path, header);
	require(header_value(header, "guest") == 1 && lines.count("block") == 1,
		"the final profile has the pass's sample");
}

/* A retranslation re-tags nothing already sampled, and a restarted runtime
 * numbers its address spaces again without confusing the contents. */
void samples_keep_the_content_they_were_taken_from()
{
	Scratch scratch;
	const auto path = scratch.directory() / "profile.tsv";
	GuestMemory memory;
	memory.map(page, {true, true, true});
	memory.load(page, {0x48, 0xff, 0xc0, 0xeb, 0xfb});
	const auto sampler_owner = diagnostics::make_sampler_under_test(options_for(path));
	auto &sampler = *sampler_owner;
	[[maybe_unused]] auto *slot = sampler.add();
	const diagnostics::SampledBlock block{3, page, page + 5, 9,
		x86_64::ExecutionMode::long64};
	sampler.translated({3, page, 5}, memory, nullptr);
	Memory flat{0x5000};
	flat.load(page, {0x48, 0xff, 0xc0, 0xeb, 0xfb});
	const auto first = digest_of(flat, page);
	for (int index = 0; index < 9; ++index)
		sampler.record(block);
	/* The code at the address changes and is translated again. */
	memory.load(page, {0x48, 0xff, 0xc8, 0xeb, 0xfb});
	flat.load(page, {0x48, 0xff, 0xc8, 0xeb, 0xfb});
	const auto second = digest_of(flat, page);
	require(first != second, "the two contents differ");
	sampler.translated({3, page, 5}, memory, nullptr);
	sampler.record(block);
	sampler.dump();
	std::string header;
	const auto lines = read_profile(path, header);
	std::map<std::uint64_t, std::uint64_t> counts;
	for (const auto &[kind, fields] : lines)
		if (kind == "block")
			counts[number(fields[7])] += number(fields[0]);
	require(counts.size() == 2 && counts[first] == 9 && counts[second] == 1,
		"nine samples of the old code and one of the new stay apart");
	std::size_t pages = 0;
	for (const auto &[kind, fields] : lines)
		pages += kind == "page" ? 1 : 0;
	require(pages == 2, "each content has its page record");
}

/* The content of a sample is the one its page held when the sample was
 * taken, not the one it holds when the sample counts. */
void a_sample_keeps_the_content_of_the_moment_it_was_taken()
{
	Scratch scratch;
	const auto path = scratch.directory() / "profile.tsv";
	GuestMemory memory;
	memory.map(page, {true, true, true});
	memory.load(page, {0x48, 0xff, 0xc0, 0xeb, 0xfb});
	const auto sampler_owner = diagnostics::make_sampler_under_test(options_for(path));
	auto &sampler = *sampler_owner;
	Carrier carrier{sampler};
	Memory flat{0x5000};
	flat.load(page, {0x48, 0xff, 0xc0, 0xeb, 0xfb});
	const auto first = digest_of(flat, page);
	const auto counts_now = [&](std::string &header) {
		sampler.dump();
		std::map<std::uint64_t, std::uint64_t> counts;
		for (const auto &[kind, fields] : read_profile(path, header))
			if (kind == "block")
				counts[number(fields[7])] += number(fields[0]);
		return counts;
	};
	std::string header;
	sampler.translated({7, page, 5}, memory, nullptr);
	carrier.enter(7, page, page + 5);
	/* The carrier is stopped in the old code and let go; its page is
	 * translated again as other code before the sample counts. */
	sampler.before_aggregate([&] {
		memory.load(page, {0x48, 0xff, 0xc8, 0xeb, 0xfb});
		sampler.translated({7, page, 5}, memory, nullptr);
	});
	sampler.pass();
	sampler.before_aggregate({});
	flat.load(page, {0x48, 0xff, 0xc8, 0xeb, 0xfb});
	const auto second = digest_of(flat, page);
	require(first != second, "the two contents differ");
	auto counts = counts_now(header);
	require(counts.size() == 1 && counts[first] == 1 &&
		header_value(header, "ambiguous") == 0,
		"a sample of the old code stays with it when the page is translated again");
	/* A sample after it is of the new one. */
	sampler.pass();
	counts = counts_now(header);
	require(counts.size() == 2 && counts[first] == 1 && counts[second] == 1,
		"a sample taken after the change is of the new code");

	/* The same, for a sample told to the sampler by the time it was taken. */
	const auto taken = sampler.serial();
	memory.load(page, {0x48, 0xff, 0xc0, 0xeb, 0xfb});
	sampler.translated({7, page, 5}, memory, nullptr);
	sampler.record_taken_at({7, page, page + 5, 0x7000,
		x86_64::ExecutionMode::long64}, taken);
	counts = counts_now(header);
	require(counts.size() == 2 && counts[first] == 1 && counts[second] == 2,
		"a sample is of the content of the moment it was told to be taken at");

	/* Two changes after a sample leave nothing that names its content. */
	sampler.before_aggregate([&] {
		memory.load(page, {0x48, 0xff, 0xc8, 0xeb, 0xfb});
		sampler.translated({7, page, 5}, memory, nullptr);
		memory.load(page, {0x90, 0x90, 0x90, 0xeb, 0xfb});
		sampler.translated({7, page, 5}, memory, nullptr);
	});
	sampler.pass();
	sampler.before_aggregate({});
	counts = counts_now(header);
	require(counts.size() == 2 && counts[first] == 1 && counts[second] == 2 &&
		header_value(header, "ambiguous") == 1 && header_value(header, "guest") == 3,
		"a sample whose content changed twice since is counted apart");
}

/* A page whose new content the table had no room for is not still the old
 * content. */
void a_refused_record_is_not_the_content_before_it()
{
	Scratch scratch;
	const auto path = scratch.directory() / "profile.tsv";
	auto options = options_for(path);
	options.capacities.pages = 1;
	GuestMemory memory;
	memory.map(page, {true, true, true});
	memory.load(page, {0x48, 0xff, 0xc0, 0xeb, 0xfb});
	const auto sampler_owner = diagnostics::make_sampler_under_test(options);
	auto &sampler = *sampler_owner;
	[[maybe_unused]] auto *slot = sampler.add();
	const diagnostics::SampledBlock block{3, page, page + 5, 9,
		x86_64::ExecutionMode::long64};
	Memory flat{0x5000};
	flat.load(page, {0x48, 0xff, 0xc0, 0xeb, 0xfb});
	const auto first = digest_of(flat, page);
	sampler.translated({3, page, 5}, memory, nullptr);
	for (int index = 0; index < 9; ++index)
		sampler.record(block);
	memory.load(page, {0x48, 0xff, 0xc8, 0xeb, 0xfb});
	sampler.translated({3, page, 5}, memory, nullptr);
	require(sampler.statistics().dropped_pages == 1, "the new content was refused");
	sampler.record(block);
	sampler.dump();
	std::string header;
	const auto lines = read_profile(path, header);
	std::map<std::uint64_t, std::uint64_t> counts;
	for (const auto &[kind, fields] : lines)
		if (kind == "block")
			counts[number(fields[7])] += number(fields[0]);
	require(counts.size() == 1 && counts[first] == 9 &&
		header_value(header, "ambiguous") == 1,
		"nine samples of the old code and one of the refused new code are not ten of the old");
}

/* An executor that read the page before another one translated the changed
 * page, and tells the tables later, must not make its older content the
 * page's current one. */
void an_older_observation_does_not_replace_a_newer_one()
{
	Scratch scratch;
	const auto path = scratch.directory() / "profile.tsv";
	GuestMemory memory;
	memory.map(page, {true, true, true});
	memory.load(page, {0x48, 0xff, 0xc0, 0xeb, 0xfb});
	const auto sampler_owner = diagnostics::make_sampler_under_test(options_for(path));
	auto &sampler = *sampler_owner;
	[[maybe_unused]] auto *slot = sampler.add();
	const diagnostics::SampledBlock block{3, page, page + 5, 9,
		x86_64::ExecutionMode::long64};
	Memory flat{0x5000};
	flat.load(page, {0x48, 0xff, 0xc0, 0xeb, 0xfb});
	const auto old_code = digest_of(flat, page);
	flat.load(page, {0x48, 0xff, 0xc8, 0xeb, 0xfb});
	const auto new_code = digest_of(flat, page);
	require(old_code != new_code, "the two contents differ");
	std::uint64_t published = 0;
	/* Executor A has copied the old page; B translates the changed page and
	 * publishes it; A then tells what it copied. */
	bool entered = false;
	sampler.after_page_copy([&] {
		if (entered)
			return;
		entered = true;
		memory.load(page, {0x48, 0xff, 0xc8, 0xeb, 0xfb});
		sampler.translated({3, page, 5}, memory, nullptr);
		published = sampler.serial();
	});
	sampler.translated({3, page, 5}, memory, nullptr);
	require(published != 0, "the second executor translated");
	sampler.after_page_copy({});
	const auto counts_now = [&](std::string &header) {
		sampler.dump();
		std::map<std::uint64_t, std::uint64_t> counts;
		for (const auto &[kind, fields] : read_profile(path, header))
			if (kind == "block")
				counts[number(fields[7])] += number(fields[0]);
		return counts;
	};
	std::string header;
	/* Nothing says which of the two the page holds. */
	for (int index = 0; index < 3; ++index)
		sampler.record(block);
	auto counts = counts_now(header);
	require(counts.empty() && header_value(header, "ambiguous") == 3,
		"a page two executors saw differently holds no known content");
	/* A sample from the time between B's publication and A's is B's. */
	sampler.record_taken_at(block, published);
	counts = counts_now(header);
	require(counts.size() == 1 && counts[new_code] == 1,
		"a sample taken after the new content was published is of it");
	/* The next translation of the page, which no other overlaps, settles it. */
	sampler.translated({3, page, 5}, memory, nullptr);
	sampler.record(block);
	sampler.record(block);
	counts = counts_now(header);
	require(counts.size() == 1 && counts[new_code] == 3 &&
		counts.count(old_code) == 0 && header_value(header, "ambiguous") == 3,
		"the next translation names the page's content again");
}

void a_restarted_runtime_is_a_new_epoch()
{
	Scratch scratch;
	const auto path = scratch.directory() / "profile.tsv";
	/* The same stamp for every page of every address space, which is what a
	 * kernel that numbers its address spaces afresh can hand out again. */
	GuestMemory memory{true};
	memory.map(page, {true, false, true});
	memory.load(page, {0x90, 0x90, 0xeb, 0xfc});
	Memory flat{0x5000};
	flat.load(page, {0x90, 0x90, 0xeb, 0xfc});
	const auto first = digest_of(flat, page);
	const auto sampler_owner = diagnostics::make_sampler_under_test(options_for(path));
	auto &sampler = *sampler_owner;
	const diagnostics::SampledBlock block{1, page, page + 4, 9,
		x86_64::ExecutionMode::long64};
	auto *slot = sampler.add();
	sampler.translated({1, page, 4}, memory, nullptr);
	sampler.record(block);
	sampler.record(block);
	sampler.remove(*slot);
	/* The runtime restarts with other code at the address. */
	memory.load(page, {0x90, 0xcc, 0xeb, 0xfc});
	flat.load(page, {0x90, 0xcc, 0xeb, 0xfc});
	const auto second = digest_of(flat, page);
	slot = sampler.add();
	sampler.translated({1, page, 4}, memory, nullptr);
	sampler.record(block);
	sampler.dump();
	std::string header;
	const auto lines = read_profile(path, header);
	std::map<std::pair<std::uint64_t, std::uint64_t>, std::uint64_t> counts;
	for (const auto &[kind, fields] : lines)
		if (kind == "block")
			counts[{number(fields[1]), number(fields[7])}] += number(fields[0]);
	require(counts.size() == 2 && counts[{1, first}] == 2 &&
		counts[{2, second}] == 1,
		"each runtime's samples carry its own epoch and content");
	sampler.remove(*slot);
}

void a_run_is_what_the_protection_says()
{
	Scratch scratch;
	const auto path = scratch.directory() / "profile.tsv";
	GuestMemory memory{true};
	/* An r-x page between an unmapped one and a read-only one, then more
	 * r-x beyond that. */
	memory.map(page, {true, false, true});
	memory.map(page * 2, {true, false, false});
	memory.map(page * 3, {true, false, true});
	memory.load(page, {0x90, 0xeb, 0xfd});
	const auto sampler_owner = diagnostics::make_sampler_under_test(options_for(path));
	auto &sampler = *sampler_owner;
	[[maybe_unused]] auto *slot = sampler.add();
	sampler.translated({1, page, 3}, memory, nullptr);
	sampler.record({1, page, page + 3, 9, x86_64::ExecutionMode::long64});
	sampler.dump();
	std::string header;
	auto lines = read_profile(path, header);
	require(lines.count("page") == 1, "the page is described");
	const auto &fields = lines.find("page")->second;
	require(fields[4] == "r-x", "the protection names execute");
	require(number(fields[6]) == page && number(fields[7]) == page * 2,
		"a read-only page is not part of an executable run");
	/* The neighbour changes protection while the page's own stamp does not. */
	memory.map(page * 2, {true, false, true});
	sampler.translated({1, page, 3}, memory, nullptr);
	sampler.dump();
	lines = read_profile(path, header);
	require(lines.count("page") == 1, "still one page");
	const auto &after = lines.find("page")->second;
	require(number(after[6]) == page && number(after[7]) == page * 4,
		"the run is taken again when the mapping around the page changed");
}

void program_counters_and_names_are_bounded()
{
	Scratch scratch;
	auto options = options_for(scratch.directory() / "profile.tsv");
	options.capacities.host = 2;
	options.capacities.gadgets = 2;
	options.capacities.symbols = 1;
	const auto sampler_owner = diagnostics::make_sampler_under_test(options);
	auto &sampler = *sampler_owner;
	for (std::uintptr_t pc = 0x100; pc < 0x500; pc += 0x100) {
		sampler.record_pc(pc, false);
		sampler.record_pc(pc, true);
	}
	sampler.record_pc(0x100, false);
	auto statistics = sampler.statistics();
	require(statistics.samples == 9 && statistics.host == 5 &&
		statistics.guest == 4, "every sample counts");
	require(statistics.dropped_host == 2 && statistics.dropped_gadgets == 2,
		"each table refuses what it cannot hold and counts it");
	sampler.dump();
	require(sampler.symbol_cache_size() <= 1, "the name cache has a bound");
	std::string header;
	const auto lines = read_profile(options.path, header);
	require(header_value(header, "dropped host") == 2 &&
		header_value(header, "dropped gadgets") == 2,
		"the profile says what each table refused");
	std::uint64_t hosts = 0;
	for (const auto &[kind, fields] : lines)
		if (kind == "host")
			hosts += number(fields[0]);
	require(hosts == 3, "the kept program counters keep their counts");
}

void carriers_beyond_a_pass_are_counted()
{
	diagnostics::SamplerOptions options;
	options.thread = false;
	const auto sampler_owner = diagnostics::make_sampler_under_test(options);
	auto &sampler = *sampler_owner;
	constexpr std::size_t carriers = 258;
	std::atomic_bool stop{};
	std::atomic<std::size_t> bound{};
	std::vector<diagnostics::GuestSamplingSlot *> slots;
	for (std::size_t index = 0; index < carriers; ++index)
		slots.push_back(sampler.add());
	/* The last two carriers hold a second slot each. */
	slots.push_back(sampler.add());
	slots.push_back(sampler.add());
	std::vector<std::thread> threads;
	for (std::size_t index = 0; index < carriers; ++index)
		threads.emplace_back([&, index] {
			sampler.bind(*slots[index]);
			if (index + 2 >= carriers)
				sampler.bind(*slots[index + 2]);
			bound.fetch_add(1);
			while (!stop.load())
				std::this_thread::sleep_for(std::chrono::milliseconds{5});
		});
	while (bound.load() < carriers)
		std::this_thread::sleep_for(std::chrono::milliseconds{1});
	sampler.pass();
	const auto statistics = sampler.statistics();
	stop.store(true);
	for (auto &thread : threads)
		thread.join();
	for (auto *slot : slots)
		sampler.remove(*slot);
	require(statistics.samples <= 256 && statistics.skipped_carriers == 2,
		"the carriers past the pass's limit are counted, once each");
}

} // namespace

int main(int argc, char **argv)
{
	if (argc != 2)
		fail("usage: x86_64_guest_sampler_core_tests MODE");
	const std::string_view mode = argv[1];
	if (mode == "digest") {
		digest_has_sixty_four_independent_bits();
	} else if (mode == "settings") {
		setting_names_a_path_and_a_rate();
	} else if (mode == "bounded") {
		tables_are_bounded();
	} else if (mode == "worker-start") {
		failed_worker_start_restores_the_signal_mask();
	} else if (mode == "dump") {
		dump_keeps_what_it_does_not_own();
	} else if (mode == "order") {
		a_pass_never_suspends_its_own_thread();
		last_removal_waits_for_the_pass_in_flight();
	} else if (mode == "attribution") {
		attribution_is_read_with_the_carrier_stopped();
	} else if (mode == "content") {
		samples_keep_the_content_they_were_taken_from();
		a_restarted_runtime_is_a_new_epoch();
	} else if (mode == "retranslation") {
		a_sample_keeps_the_content_of_the_moment_it_was_taken();
	} else if (mode == "history") {
		a_refused_record_is_not_the_content_before_it();
	} else if (mode == "observers") {
		an_older_observation_does_not_replace_a_newer_one();
	} else if (mode == "protection") {
		a_run_is_what_the_protection_says();
	} else if (mode == "tables") {
		program_counters_and_names_are_bounded();
	} else if (mode == "carriers") {
		carriers_beyond_a_pass_are_counted();
	} else {
		fail("unknown mode");
	}
	std::puts("x86-64 guest sampler core tests passed");
	return 0;
}
