// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/arm64/jit/jit_arena.hpp"
#include "cpu/arm64/jit/jit_linking.hpp"
#include "cpu/arm64/jit/v2/v2_links.hpp"
#include "cpu/jit_memory/executable_memory.hpp"
#include "cpu/jit_memory/executable_memory_testing.hpp"
#include "require.hpp"

#include <mach/mach.h>
#include <mach/vm_map.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <functional>
#include <memory>
#include <random>
#include <utility>
#include <string>
#include <thread>
#include <vector>

/* What a prepared region costs the process, on a host, through the owner's own
 * code. An iOS device's kernel charges the process for every page-table entry
 * that maps a page, and the region is mapped twice: read-execute, which the
 * debugger touches page by page, and writable, which the process wires. The
 * test stands in for the debugger (set_blessing) and reads the footprint the
 * kernel keeps (TASK_VM_INFO), the wired bytes the way the application counts
 * them, and the protections of both mappings.
 *
 * The program runs one of its scenarios, each in a process of its own because
 * a process prepares one region:
 *   retired        the default: the region costs its size once, at preparation
 *                  and while eight executors fill and reset their arenas;
 *   refused        the kernel refuses to give the alias's entries back: the
 *                  region works, costs twice, and says so once;
 *   refused-later  the kernel refuses after the preparation: the same, from the
 *                  first arena page that would have been given back;
 *   unwired        the kernel takes the wire with the entries: the owner wires
 *                  the region again, which costs twice, and says so once;
 *   patched        a filled arena whose pages were all given back has one
 *                  word of each page rewritten (the link patches of the v2
 *                  backend): the pages those writes map are given back in
 *                  batches, so the footprint grows by at most 512 KiB;
 *   patched-shapes batches of pages in other shapes (apart, in runs, in any
 *                  order, patched twice), given back in a call for each run
 *                  of pages that follow each other. */
namespace {

namespace jit_memory = ::uml::cpu::jit_memory;
namespace hooks = ::uml::cpu::jit_memory::testing;
namespace jit = ::uml::cpu::arm64::jit::detail;
using uml::testing::require;

/* AddressSanitizer intercepts mlock() and does nothing, so no region is ever
 * wired under it. */
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define UML_FOOTPRINT_TEST_UNDER_ASAN 1
#endif
#endif

constexpr std::size_t kib = 1024U;
constexpr std::size_t mib = 1024U * kib;
constexpr std::size_t granule = jit_memory::host_page_bytes;
constexpr std::size_t region_bytes = 48U * mib;
constexpr unsigned executors = 8;
/* One executor's three arenas, as the JIT makes them, smaller. */
constexpr std::size_t code_bytes = 4U * mib;
constexpr std::size_t tracked_bytes = 1U * mib;
constexpr std::size_t single_bytes = 2U * granule;
/* Records of one executor's link table: a fill of the code arena makes about
 * four thousand blocks. */
constexpr std::size_t link_capacity = 8000;
/* The finished bytes an arena lets gather before it gives their entries back:
 * the constant of jit_arena.cpp. */
constexpr std::size_t arena_chunk = 256U * kib;
/* How many times an executor fills its code arena before the measurement. */
constexpr unsigned fills_per_executor = 12;

enum class Scenario { retired, refused, refused_later, unwired };

[[nodiscard]] std::uint64_t footprint()
{
	task_vm_info_data_t information{};
	mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
	require(task_info(mach_task_self(), TASK_VM_INFO,
			reinterpret_cast<task_info_t>(&information),
			&count) == KERN_SUCCESS,
		"TASK_VM_INFO");
	return information.phys_footprint;
}

/* The resident pages of every mapping that holds a wire: what the
 * application's budget counts as wired. */
[[nodiscard]] std::uint64_t wired_bytes()
{
	std::uint64_t wired = 0;
	vm_address_t address = 0;
	natural_t depth = 0;
	for (;;) {
		vm_size_t size = 0;
		vm_region_submap_info_data_64_t information{};
		mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
		if (vm_region_recurse_64(mach_task_self(), &address, &size, &depth,
			    reinterpret_cast<vm_region_recurse_info_t>(&information),
			    &count) != KERN_SUCCESS)
			break;
		if (information.is_submap) {
			++depth;
			continue;
		}
		if (information.user_wired_count != 0)
			wired += static_cast<std::uint64_t>(information.pages_resident) *
				vm_page_size;
		address += size;
	}
	return wired;
}

/* Whether the page at `page` lies in a mapping that holds a wire. It is one
 * lookup of the map, so a call that splits or merges the alias meanwhile cannot
 * show it half: a walk of every region (wired_bytes) takes the map's lock anew
 * for each region, and sums a mapping that changes between two of them wrongly. */
[[nodiscard]] bool page_is_wired(const void *page)
{
	const auto wanted = reinterpret_cast<vm_address_t>(page);
	auto address = wanted;
	vm_size_t size = 0;
	natural_t depth = 0;
	vm_region_submap_info_data_64_t information{};
	mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
	if (vm_region_recurse_64(mach_task_self(), &address, &size, &depth,
		    reinterpret_cast<vm_region_recurse_info_t>(&information),
		    &count) != KERN_SUCCESS)
		return false;
	return !information.is_submap && address <= wanted &&
		wanted < address + size && information.user_wired_count != 0;
}

/* Every map entry of [address, address + size) has exactly these protections:
 * the executable mapping is never writable and the alias never executable. It
 * returns the number of entries, which the kernel merges again after each call
 * that splits one. */
std::size_t require_protection(const void *start, std::size_t size,
	vm_prot_t expected, const char *name)
{
	auto address = reinterpret_cast<vm_address_t>(start);
	const auto end = address + size;
	std::size_t entries = 0;
	while (address < end) {
		++entries;
		vm_size_t length = 0;
		vm_region_basic_info_data_64_t information{};
		mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
		mach_port_t object = MACH_PORT_NULL;
		require(vm_region_64(mach_task_self(), &address, &length,
				VM_REGION_BASIC_INFO_64,
				reinterpret_cast<vm_region_info_t>(&information), &count,
				&object) == KERN_SUCCESS,
			"vm_region");
		require(information.protection == expected, name);
		address += length;
	}
	return entries;
}

/* The debugger's stand-in: one byte written into every page through the
 * executable mapping, which makes the kernel map the page there. */
void touch_every_page(void *executable, std::size_t bytes) noexcept
{
	const auto address = reinterpret_cast<vm_address_t>(executable);
	(void)vm_protect(mach_task_self(), address, bytes, FALSE,
		VM_PROT_READ | VM_PROT_WRITE);
	for (std::size_t offset = 0; offset < bytes; offset += granule)
		*(static_cast<volatile std::uint8_t *>(executable) + offset) = 0x69;
	(void)vm_protect(mach_task_self(), address, bytes, FALSE,
		VM_PROT_READ | VM_PROT_EXECUTE);
}

/* The descriptors of the real standard error and of the file that holds it
 * while the owner's diagnostics are counted. */
int real_stderr = -1;
int diagnostics_fd = -1;

/* A failed requirement aborts with its message in the file: show the file. */
void on_abort(int)
{
	char buffer[512];
	off_t offset = 0;
	for (;;) {
		const auto got = pread(diagnostics_fd, buffer, sizeof buffer, offset);
		if (got <= 0)
			break;
		(void)!write(real_stderr, buffer, static_cast<std::size_t>(got));
		offset += got;
	}
	_exit(134);
}

void on_fault(int signal_number, siginfo_t *information, void *)
{
	char text[96];
	const auto length = std::snprintf(text, sizeof text,
		"a thread faulted (signal %d) at %p\n", signal_number,
		information->si_addr);
	(void)!write(STDERR_FILENO, text, static_cast<std::size_t>(length));
	_exit(3);
}

[[nodiscard]] std::uint32_t call(const void *code)
{
	return reinterpret_cast<std::uint32_t (*)()>(const_cast<void *>(code))();
}

/* `mov w0, #value; ret`, then `padding` words of nop. */
void constant(std::vector<std::uint32_t> &words, std::uint16_t value,
	std::size_t padding)
{
	words.assign(2 + padding, 0xd503201fU);
	words[0] = 0x52800000U | (std::uint32_t{value} << 5U);
	words[1] = 0xd65f03c0U;
}

/* What the footprint of a region may be above the process's own growth, in
 * each state, and the wires and protections that hold in all of them. */
struct Measure {
	std::uint64_t base_footprint{};
	std::uint64_t base_wired{};
	void *executable{};
	void *alias{};

	[[nodiscard]] std::uint64_t charged() const
	{
		return footprint() - base_footprint;
	}

	void require_wired_and_protected() const
	{
		require(wired_bytes() - base_wired == region_bytes,
			"the region is not wired in full");
		require(require_protection(executable, region_bytes,
				VM_PROT_READ | VM_PROT_EXECUTE,
				"the executable mapping changed") == 1,
			"the executable mapping is split");
		/* The calls that drop entries split the mapping, and the kernel merges
		 * a piece with the one behind it: each arena's frontier is a
		 * boundary, so entries stay a few for each arena and never one for
		 * each chunk (192). */
		require(require_protection(alias, region_bytes,
				VM_PROT_READ | VM_PROT_WRITE,
				"the writable mapping changed") <= 4U * executors,
			"the writable mapping is fragmented");
	}
};

/* One executor: its three arenas filled the way the JIT fills them, reset
 * when full, with every block run from the executable mapping. It stops with
 * its code arena three quarters full on its last fill, waits for the main
 * thread to measure, then lets its arenas go. */
void run_executor(unsigned index, std::barrier<> &filled,
	std::barrier<> &measured)
{
	jit::ExecutableArena code{code_bytes};
	jit::ExecutableArena tracked{tracked_bytes};
	jit::ExecutableArena single{single_bytes};
	require(code.valid() && tracked.valid() && single.valid(),
		"an executor's arenas did not fit the region");
	::uml::cpu::arm64::JitBlockLinkTable links{link_capacity};
	::uml::cpu::arm64::JitBlockLink empty{.guest_pc = 1};
	std::mt19937 random{index + 1U};
	std::vector<std::uint32_t> words;
	std::uint64_t key = std::uint64_t{index} << 32U;
	std::size_t stored_bytes = 0;
	unsigned fills = 0;
	unsigned blocks = 0;
	while (fills < fills_per_executor || stored_bytes < code_bytes / 4U * 3U) {
		const auto value = static_cast<std::uint16_t>(1U + random() % 60000U);
		constant(words, value, random() % 500U);
		const auto stored = code.store_block(
			++key, words, {}, {}, links, empty);
		if (!stored) {
			/* The executor's recycle: the cache and the arena together. */
			links.clear();
			code.reset();
			stored_bytes = 0;
			++fills;
			continue;
		}
		stored_bytes += words.size() * sizeof(std::uint32_t);
		if (++blocks % 4U == 0)
			require(call(stored.code) == value, "arena code did not run");
		/* The tracked store's variants and the single-instruction slot. */
		constant(words, static_cast<std::uint16_t>(value + 1U), random() % 60U);
		void *variant = tracked.store(words);
		if (variant == nullptr) {
			tracked.reset();
			variant = tracked.store(words);
		}
		require(variant != nullptr, "the tracked arena stored nothing");
		require(call(variant) == value + 1U, "tracked code did not run");
		single.reset();
		constant(words, static_cast<std::uint16_t>(value + 2U), 0);
		void *once = single.store(words);
		require(once != nullptr && call(once) == value + 2U,
			"single-instruction code did not run");
	}
	filled.arrive_and_wait();
	measured.arrive_and_wait();
	/* The blocks written before the measurement still run. */
}

/* Stores 1 KiB blocks of code until the arena holds `bytes` of them. */
void fill_to(jit::ExecutableArena &arena, std::size_t bytes)
{
	std::vector<std::uint32_t> words;
	constant(words, 5, 253);
	for (std::size_t stored = 0; stored < bytes; stored += kib) {
		void *code = arena.store(words);
		require(code != nullptr && call(code) == 5,
			"the arena did not take a block");
	}
}

/* One arena filled and reset again and again, each fill ending a chunk earlier
 * than the last, as the JIT's resets do when a link table or a tracked store
 * fills first: a page written by a fill that no later fill passes is charged
 * until the arena goes unless the reset gives it back. Returns what the
 * footprint grew by. */
[[nodiscard]] std::uint64_t grown_by_partial_resets()
{
	const auto before = footprint();
	jit::ExecutableArena arena{8U * mib};
	require(arena.valid(), "no arena for the partial resets");
	for (std::size_t chunks = 32; chunks != 0; --chunks) {
		fill_to(arena, chunks * arena_chunk - kib);
		arena.reset();
	}
	return footprint() - before;
}

/* Many arenas written to just under a chunk, which gives none a call of its
 * own, then released: what they hold before, and what is left after. */
struct Released {
	std::uint64_t written{};
	std::uint64_t left{};
};

[[nodiscard]] Released written_then_released()
{
	const auto before = footprint();
	Released result;
	{
		std::vector<std::unique_ptr<jit::ExecutableArena>> arenas;
		for (unsigned index = 0; index != 32; ++index) {
			arenas.push_back(
				std::make_unique<jit::ExecutableArena>(arena_chunk));
			require(arenas.back()->valid(), "no arena to release");
			fill_to(*arenas.back(), arena_chunk - 16U * kib);
		}
		result.written = footprint() - before;
	}
	result.left = footprint() - before;
	return result;
}

[[nodiscard]] std::size_t lines_with(std::FILE *file, const char *text)
{
	std::rewind(file);
	std::size_t count = 0;
	char line[512];
	while (std::fgets(line, sizeof line, file) != nullptr)
		if (std::strstr(line, text) != nullptr)
			++count;
	return count;
}

/* Batches of sixteen pages in the shapes that tell a call for each run of
 * pages that follow each other from a call for each page: the owner asks the
 * kernel once for a run, whatever the order the patches came in, and a page
 * that no patch wrote is in no call. Each page is patched through the first
 * block of the page, or through its second as well (a page that is in the set
 * already is not in it twice). */
int run_patched_shapes(jit::ExecutableArena &arena,
	const std::vector<std::byte *> &blocks,
	const uml::cpu::arm64::jit::v2::WordWriter &writer,
	std::uint64_t before)
{
	constexpr std::uint32_t branch_over_the_ret = 0x1400'0002U;
	const auto base = static_cast<const std::byte *>(arena.base());
	std::vector<std::vector<std::byte *>> of_page(4U * mib / granule);
	for (auto *block : blocks)
		of_page[static_cast<std::size_t>(block - base) / granule].push_back(
			block);
	struct Shape final {
		const char *name;
		std::vector<std::size_t> pages;
		unsigned runs;
		unsigned writes_per_page;
	};
	const auto range = [](std::size_t first, std::size_t last) {
		std::vector<std::size_t> pages;
		for (auto page = first; page <= last; ++page)
			pages.push_back(page);
		return pages;
	};
	const auto append = [&](std::vector<std::size_t> &to, std::size_t first,
				std::size_t last) {
		const auto more = range(first, last);
		to.insert(to.end(), more.begin(), more.end());
	};
	std::mt19937 order{7};
	std::vector<Shape> shapes;
	auto in_a_row = range(10, 25);
	std::shuffle(in_a_row.begin(), in_a_row.end(), order);
	shapes.push_back({"sixteen pages in a row, in any order", in_a_row, 1, 1});
	std::vector<std::size_t> every_other;
	for (std::size_t page = 30; page <= 60; page += 2)
		every_other.push_back(page);
	shapes.push_back({"every other page: none joins its neighbour", every_other,
		16, 1});
	std::vector<std::size_t> mixed;
	for (const auto [first, last] : {std::pair<std::size_t, std::size_t>{70, 72},
		     {74, 74}, {76, 77}, {79, 83}, {85, 85}, {87, 88}, {90, 91}})
		append(mixed, first, last);
	require(mixed.size() == jit::PatchedPageSet::batch, "a shape of the wrong size");
	std::shuffle(mixed.begin(), mixed.end(), order);
	shapes.push_back({"runs of 3, 1, 2, 5, 1, 2 and 2 pages", mixed, 7, 1});
	shapes.push_back({"sixteen pages in a row, each but the last patched twice", range(100, 115),
		1, 2});
	auto descending = range(130, 145);
	std::reverse(descending.begin(), descending.end());
	shapes.push_back({"sixteen pages in a row, last first", descending, 1, 1});
	std::size_t pages_patched = 0;
	for (const auto &shape : shapes) {
		require(shape.pages.size() == jit::PatchedPageSet::batch, shape.name);
		const auto asked = hooks::retirement_attempts();
		for (std::size_t index = 0; index < shape.pages.size(); ++index) {
			/* The last page of the batch is written once: its first
			 * write gives the batch back, and a second would map the
			 * page again and begin the next. */
			const auto writes = index + 1 == shape.pages.size()
						    ? 1U
						    : shape.writes_per_page;
			for (unsigned write = 0; write < writes; ++write) {
				auto *block = of_page[shape.pages[index]][write];
				require(writer.write(writer.self, block + 4,
						branch_over_the_ret),
					"a word of the arena was not patched");
			}
			require(index + 1 == shape.pages.size() ||
					hooks::retirement_attempts() == asked,
				"a batch was given back before it was full");
		}
		require(hooks::retirement_attempts() - asked == shape.runs, shape.name);
		for (std::size_t index = 0; index < shape.pages.size(); ++index)
			for (unsigned write = 0;
			     write < (index + 1 == shape.pages.size()
					      ? 1U
					      : shape.writes_per_page);
			     ++write)
				require(call(of_page[shape.pages[index]][write]) == 9,
					"a patch was lost when its page was given back");
		pages_patched += shape.pages.size();
	}
	/* A set the arena's own patches never make, with a page twice (the
	 * set's callers keep one of each): one call for the pages 10 to 12 and
	 * one for 20, and not one for each of the five. */
	{
		jit::PatchedPageSet set;
		for (const std::uint32_t page : {12U, 10U, 11U, 20U, 11U})
			(void)set.add(page);
		const auto asked = hooks::retirement_attempts();
		arena.give_back_patched(set);
		require(hooks::retirement_attempts() - asked == 2 && set.size() == 0,
			"a page that is in a set twice was given back apart");
	}
	/* What the calls leave is what a call for each page left: the writable
	 * mapping is readable and writable in full, in a few entries, and the
	 * pages are not held. */
	require(require_protection(jit_memory::writable_alias(const_cast<void *>(arena.base())),
			4U * mib, VM_PROT_READ | VM_PROT_WRITE,
			"the writable mapping changed") <= 4U,
		"the writable mapping is fragmented");
	require(footprint() - before <= 512U * kib,
		"the pages the patches wrote were not given back");
	std::printf("%zu pages patched in %zu shapes\n", pages_patched,
		shapes.size());
	return EXIT_SUCCESS;
}

/* Rewrites one word in each page of a filled arena, as links patch the
 * exits of units a long while after they were stored. With `shapes` it
 * patches batches of pages in the shapes that tell a call for each run of
 * pages that follow each other from a call for each page. */
int run_patched(bool shapes)
{
	struct sigaction fault {};
	fault.sa_sigaction = on_fault;
	fault.sa_flags = SA_SIGINFO;
	sigemptyset(&fault.sa_mask);
	(void)sigaction(SIGSEGV, &fault, nullptr);
	(void)sigaction(SIGBUS, &fault, nullptr);
	hooks::set_blessing(touch_every_page);
	require(jit_memory::prepare_debugger_region(region_bytes) ==
			jit_memory::RegionStatus::ready,
		"the region was not prepared");
	jit::ExecutableArena arena{4U * mib};
	require(arena.valid(), "no arena for the patches");
	/* `mov w0, #5; nop; ret; mov w0, #9; ret`, then nops: the nop is the
	 * exit site of a unit, and a patch that branches over the first ret
	 * selects the second return value. */
	std::vector<std::uint32_t> words(255, 0xd503201fU);
	words[0] = 0x52800000U | (5U << 5U);
	words[2] = 0xd65f03c0U;
	words[3] = 0x52800000U | (9U << 5U);
	words[4] = 0xd65f03c0U;
	constexpr std::uint32_t branch_over_the_ret = 0x1400'0002U;
	std::vector<std::byte *> blocks;
	for (std::size_t stored = 0; stored + kib < 4U * mib; stored += kib) {
		void *code = arena.store(words);
		require(code != nullptr && call(code) == 5,
			"the arena did not take a block");
		blocks.push_back(static_cast<std::byte *>(code));
	}
	const auto base = static_cast<const std::byte *>(arena.base());
	/* The patches go through the v2 link state, as the executor's do, and it
	 * gives the pages back when it resets. */
	uml::cpu::arm64::jit::v2::LinkState links{4, 4, arena};
	const auto writer = links.writer();
	const auto before = footprint();
	const auto asked_before = hooks::retirement_attempts();
	if (shapes)
		return run_patched_shapes(arena, blocks, writer, before);
	/* One word of the first block of each of 235 pages: the arena gave back
	 * the pages below its last chunk (about 240 of the 256), and each write
	 * maps its page again. */
	constexpr std::size_t wanted = 235;
	std::size_t patched = 0;
	std::size_t last_page = ~std::size_t{0};
	std::vector<std::byte *> patched_blocks;
	for (auto *block : blocks) {
		if (patched == wanted)
			break;
		const auto page = static_cast<std::size_t>(block - base) / granule;
		if (page == last_page)
			continue;
		last_page = page;
		/* The nop of the block becomes a branch over its ret. */
		require(writer.write(writer.self, block + 4, branch_over_the_ret),
			"a word of the arena was not patched");
		++patched;
		patched_blocks.push_back(block);
		require(call(block) == 9, "a patched block did not take its patch");
	}
	require(patched == wanted, "too few pages were patched");
	/* The first pages' writable entries have been given back by now: their
	 * patches are in the executable mapping all the same. */
	for (auto *block : patched_blocks)
		require(call(block) == 9,
			"a patch was lost when its writable page was given back");
	const auto grown = footprint() - before;
	/* Fourteen batches of sixteen pages in a row are given back, a call for
	 * each (one per page before the pages that follow each other went
	 * together: 224), and eleven wait. */
	require(hooks::retirement_attempts() - asked_before == 14,
		"the patched pages were not given back in a call for each batch");
	/* Without the batches every page would hold its entry: patched * 16 KiB. */
	require(grown <= 512U * kib,
		"the pages the patches wrote were not given back");
	/* The cache is cleared, which resets the link state, before the arena
	 * resets. */
	links.reset();
	arena.reset();
	/* The eleven that waited (one call: they follow each other), and the
	 * chunk the fill had not given back. */
	require(hooks::retirement_attempts() - asked_before == 14 + 1 + 1,
		"a reset did not give back the pages that waited");
	/* The footprint may fall below where it was: the reset also gives back
	 * the last chunk the fill had not. */
	const auto after = static_cast<std::int64_t>(footprint()) -
			   static_cast<std::int64_t>(before);
	require(after <= static_cast<std::int64_t>(512U * kib),
		"a reset left the patched pages charged");
	std::printf("%zu pages patched: footprint grew by %.2f MiB, %.2f MiB "
		    "after the reset\n",
		patched, static_cast<double>(grown) / mib,
		static_cast<double>(after) / mib);
	return EXIT_SUCCESS;
}

int run(Scenario scenario)
{
	struct sigaction fault {};
	fault.sa_sigaction = on_fault;
	fault.sa_flags = SA_SIGINFO;
	sigemptyset(&fault.sa_mask);
	(void)sigaction(SIGSEGV, &fault, nullptr);
	(void)sigaction(SIGBUS, &fault, nullptr);

	/* The owner's diagnostics go to a file, to be counted. */
	std::FILE *const diagnostics = std::tmpfile();
	require(diagnostics != nullptr, "no file for the diagnostics");
	std::fflush(stderr);
	const int saved_stderr = dup(STDERR_FILENO);
	require(saved_stderr >= 0, "dup of stderr");
	real_stderr = saved_stderr;
	diagnostics_fd = fileno(diagnostics);
	(void)signal(SIGABRT, on_abort);
	require(dup2(diagnostics_fd, STDERR_FILENO) >= 0, "dup2 of stderr");

	Measure measure;
	measure.base_footprint = footprint();
	measure.base_wired = wired_bytes();
	hooks::set_blessing(touch_every_page);
	hooks::refuse_retirement(scenario == Scenario::refused);
	hooks::unwire_on_retirement(scenario == Scenario::unwired);

	require(jit_memory::prepare_debugger_region(region_bytes) ==
			jit_memory::RegionStatus::ready,
		"the region was not prepared");
	require(jit_memory::prepared_region_bytes() == region_bytes,
		"the region has another size");
	/* The preparation asked the kernel once. */
	require(hooks::retirement_attempts() == 1,
		"the preparation did not ask the kernel exactly once");
	{
		void *first = jit_memory::allocate(granule);
		require(first != nullptr, "no first granule");
		measure.executable = first;
		measure.alias = jit_memory::writable_alias(first);
		require(measure.alias != first, "the alias is the executable mapping");
		jit_memory::release(first, granule);
	}
	const auto prepared = measure.charged();
	measure.require_wired_and_protected();
	if (scenario == Scenario::refused || scenario == Scenario::unwired) {
		/* The double charge this fix removes: the proof that the test sees it. */
		require(prepared >= region_bytes + region_bytes / 2U,
			"a refused region is not charged twice: the kernel no longer "
			"charges the writable mapping, and the owner's call is moot");
	} else {
		/* Once: the region and the pages the preparation's own stub and the
		 * process's growth touched. */
		require(prepared < region_bytes + mib,
			"a prepared region is charged more than once");
	}

	const auto attempts_before_stage = hooks::retirement_attempts();
	if (scenario == Scenario::refused_later)
		hooks::refuse_retirement(true);

	/* Eight executors fill and reset their arenas while each flushes its own
	 * finished pages: a fault in any of them ends the program (on_fault). */
	std::barrier<> filled{executors + 1};
	std::barrier<> measured{executors + 1};
	std::vector<std::thread> threads;
	/* While they run, a thread looks up pages across the alias again and again:
	 * every one stays wired through every flush, in whichever of the entries
	 * the flushes split the mapping into. */
	std::atomic<bool> stop_watching{false};
	std::atomic<std::uint64_t> lookups{0};
	std::thread watcher{[&] {
		while (!stop_watching.load()) {
			for (std::size_t offset = 0; offset < region_bytes;
			     offset += 5U * granule + granule / 2U)
				require(page_is_wired(static_cast<std::byte *>(measure.alias) +
						offset),
					"a page of the region was not wired");
			lookups.fetch_add(1);
		}
	}};
	for (unsigned index = 0; index != executors; ++index)
		threads.emplace_back(run_executor, index, std::ref(filled),
			std::ref(measured));
	filled.arrive_and_wait();
	stop_watching.store(true);
	watcher.join();
	require(lookups.load() > 0, "the watcher never finished a sweep");
	const auto steady = measure.charged();
	measure.require_wired_and_protected();
	measured.arrive_and_wait();
	for (auto &thread : threads)
		thread.join();
	const auto released = measure.charged();
	measure.require_wired_and_protected();
	const auto attempts_after_stage = hooks::retirement_attempts();

	/* What the arenas leave behind when they reset before they fill and when
	 * they go, and whether a kernel that stopped refusing is asked again. */
	std::uint64_t reset_growth = 0;
	Released gone;
	switch (scenario) {
	case Scenario::retired:
		reset_growth = grown_by_partial_resets();
		gone = written_then_released();
		break;
	case Scenario::refused_later:
		/* The kernel refuses no more: the owner has stopped asking. */
		hooks::refuse_retirement(false);
		[[fallthrough]];
	case Scenario::refused:
	case Scenario::unwired: {
		jit::ExecutableArena arena{4U * mib};
		require(arena.valid(), "no arena after the refusal");
		fill_to(arena, 4U * mib - kib);
		break;
	}
	}
	measure.require_wired_and_protected();

	std::fflush(stderr);
	require(dup2(saved_stderr, STDERR_FILENO) >= 0, "restoring stderr");
	(void)close(saved_stderr);
	const auto notices = lines_with(diagnostics, "charged twice");
	const auto lines = lines_with(diagnostics, "Kernarium: JIT memory:");
	std::printf("region %zu MiB: charged %.2f MiB prepared, %.2f MiB with %u "
		    "executors' arenas filled, %.2f MiB after they went; the kernel "
		    "was asked %u times\n",
		region_bytes / mib, static_cast<double>(prepared) / mib,
		static_cast<double>(steady) / mib, executors,
		static_cast<double>(released) / mib, hooks::retirement_attempts());
	if (scenario == Scenario::retired)
		std::printf("partial resets grew the footprint by %.2f MiB; %.2f MiB "
			    "written by arenas under a chunk, %.2f MiB left after "
			    "they went\n",
			static_cast<double>(reset_growth) / mib,
			static_cast<double>(gone.written) / mib,
			static_cast<double>(gone.left) / mib);

	/* The tolerance is a quarter of the region. A page written through the
	 * alias holds its entry until its writer's chunk is complete, which is at
	 * most a chunk and a page of each of an executor's two arenas that retire
	 * (about 5 MiB of the 48 for eight executors), and the executors' own
	 * memory counts as well (their link tables, stacks and block lists, about 3
	 * MiB). The entries of every page the filled arenas hold, which is what
	 * stays when none is given back, are 40 MiB: a footprint of 1.9 times the
	 * region. */
	const std::uint64_t tolerance = region_bytes / 4U;
	switch (scenario) {
	case Scenario::retired:
		require(steady < region_bytes + tolerance,
			"the filled arenas' pages hold the alias's entries");
		require(released < region_bytes + tolerance,
			"released arenas leave the alias's entries behind");
		require(lines == 0, "a healthy region wrote a diagnostic");
		/* A reset gives the pages of a fill that no later fill passes back,
		 * so the footprint grows by about the last chunk and not by what
		 * the fills left: 8 MiB without it. */
		require(reset_growth < mib,
			"arenas that reset early leave charged pages behind");
		/* Thirty-two arenas hold 7.5 MiB of written pages, none of them given
		 * back by a call of its own: release gives them back. */
		require(gone.written >= 6U * mib,
			"the arenas' written pages were not charged");
		require(gone.left < mib, "release leaves charged pages behind");
		break;
	case Scenario::refused:
	case Scenario::unwired:
		require(steady >= region_bytes + region_bytes / 2U &&
				released >= region_bytes + region_bytes / 2U,
			"a refused region lost its charge");
		require(notices == 1 && lines == 1,
			"a refusal is not reported once");
		/* Only the preparation asked, and nothing asked again. */
		require(hooks::retirement_attempts() == 1,
			"the owner asked a kernel that refused again");
		break;
	case Scenario::refused_later:
		/* The pages the executors wrote keep their entries. */
		require(steady >= region_bytes + region_bytes / 2U,
			"a refusal did not leave the written pages charged");
		require(notices == 1 && lines == 1,
			"a refusal is not reported once");
		/* The first refusal, and the one call each other executor already
		 * inside the owner could make before it stopped them. */
		require(attempts_after_stage > attempts_before_stage &&
				attempts_after_stage <= attempts_before_stage + executors,
			"the owner went on asking a kernel that refused");
		require(hooks::retirement_attempts() == attempts_after_stage,
			"the owner asked again once the kernel stopped refusing");
		break;
	}
	return EXIT_SUCCESS;
}

} // namespace

int main(int argc, char **argv)
{
#if defined(UML_FOOTPRINT_TEST_UNDER_ASAN)
	/* Every row reads what the region costs while it is wired. */
	std::puts("unsupported: AddressSanitizer ignores mlock()");
	return EXIT_SUCCESS;
#endif
	try {
		Scenario scenario = Scenario::retired;
		if (argc > 1 && std::strcmp(argv[1], "refused") == 0)
			scenario = Scenario::refused;
		else if (argc > 1 && std::strcmp(argv[1], "refused-later") == 0)
			scenario = Scenario::refused_later;
		else if (argc > 1 && std::strcmp(argv[1], "unwired") == 0)
			scenario = Scenario::unwired;
		else if (argc > 1 && (std::strcmp(argv[1], "patched") == 0 ||
				      std::strcmp(argv[1], "patched-shapes") == 0)) {
			const auto status =
				run_patched(std::strcmp(argv[1], "patched-shapes") == 0);
			std::puts("JIT debugger footprint tests passed");
			return status;
		}
		else if (argc > 1)
			return std::fprintf(stderr, "unknown scenario %s\n", argv[1]),
			       EXIT_FAILURE;
		const auto status = run(scenario);
		std::puts("JIT debugger footprint tests passed");
		return status;
	} catch (const std::exception &error) {
		return std::fprintf(stderr, "JIT debugger footprint test failed: %s\n",
			error.what()), EXIT_FAILURE;
	}
}
