// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The link table of the v2 backend (v2_patch_table.hpp) on words in plain
 * memory: when a link is made, what a retirement and a wipe restore, and that
 * a retired unit is never written to; and the table of indirect targets
 * (v2_indirect.hpp): what an entry names, which a retirement clears and when
 * the tags run out. The rows that run the patched code are in the executor's
 * rows (arm64_jit_v2_chain_tests.cpp).
 */
#include "arm64_jit_v2_table_inspectors.hpp"
#include "jit_test_support.hpp"
#include "cpu/arm64/jit/v2/v2_indirect.hpp"
#include "cpu/arm64/jit/v2/v2_patch_table.hpp"
#include "cpu/arm64/jit/jit_runtime_contract.hpp"
#include "cpu/arm64/aarch32/guest_key.hpp"

#include <array>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <unistd.h>
#include <vector>

using namespace uml::emulator::tests;

namespace {

namespace v2 = uml::cpu::arm64::jit::v2;
using v2::LinkOutcome;
using v2::UnitId;
using Walk = v2::PatchTableInspector;
using Indirect = v2::IndirectTableInspector;

/* The arena: words that the table reads, and a writer that records what it is
 * asked to write. */
struct Memory final {
	std::array<std::uint32_t, 4096> words{};
	std::vector<std::uint32_t> written;
	bool refuse{};

	[[nodiscard]] static bool write(void *self, void *site,
					std::uint32_t word) noexcept
	{
		auto &memory = *static_cast<Memory *>(self);
		if (memory.refuse)
			return false;
		std::memcpy(site, &word, sizeof(word));
		memory.written.push_back(static_cast<std::uint32_t>(
			(static_cast<std::uint32_t *>(site) - memory.words.data())));
		return true;
	}
	[[nodiscard]] v2::WordWriter writer() noexcept
	{
		return {this, &write};
	}
	[[nodiscard]] const void *at(std::size_t word) const noexcept
	{
		return &words[word];
	}
};

constexpr std::uint64_t epoch = 7;
constexpr std::uint64_t pc_a = 0x4000'1000;
constexpr std::uint64_t pc_b = 0x4000'1100;

/* A unit of `words` words at word `first` of the memory, each of its sites a
 * nop (the words the table patches are the ones the test names). */
[[nodiscard]] UnitId add(v2::PatchTable &table, Memory &memory,
			 std::size_t first, std::size_t words, std::uint64_t key,
			 std::uint16_t span = 64)
{
	for (std::size_t index = 0; index < words; ++index)
		memory.words[first + index] = v2::site_nop;
	const auto unit = table.add_unit({.key = key,
					  .entry = memory.at(first),
					  .code_bytes = static_cast<std::uint32_t>(4 * words),
					  .span_bytes = span});
	require(unit != v2::no_unit);
	return unit;
}

void activate(v2::PatchTable &table, UnitId unit)
{
	table.activate(unit, 0, epoch);
}

/* A link branches the site to the target's entry, and a retirement of the
 * target puts the nop back. */
void a_link_patches_its_site_and_a_retirement_restores_it()
{
	Memory memory;
	v2::PatchTable table{16, 16, memory.words.data()};
	const auto a = add(table, memory, 0, 16, pc_a);
	const auto b = add(table, memory, 32, 16, pc_b);
	activate(table, a);
	activate(table, b);
	require(table.link(memory.writer(), a, memory.at(7), b, epoch) ==
		LinkOutcome::linked);
	/* b imm26: from word 7 to word 32 is 25 words. */
	require(memory.words[7] == (v2::site_branch | 25U));
	require(Walk::out_edges(table, a) == 1 && Walk::in_edges(table, b) == 1);
	require(table.edges() == 1);
	/* A site that is no longer a nop does not link again. */
	require(table.link(memory.writer(), a, memory.at(7), b, epoch) ==
		LinkOutcome::not_linkable);
	const std::array<v2::CodeRange, 1> change{{{pc_b + 4, 4}}};
	require(table.retire_overlapping(memory.writer(), 0, change) == 1);
	require(table.dead(b) && !table.dead(a));
	require(memory.words[7] == v2::site_nop);
	require(table.edges() == 0 && Walk::out_edges(table, a) == 0);
	/* The retired unit is never a target again. */
	require(table.link(memory.writer(), a, memory.at(7), b, epoch) ==
		LinkOutcome::not_linkable);
}

/* A unit is on the list of one context at a time: activated in a second
 * context while it is still on the first's (the first has not been wiped),
 * it stays where it is, and the second context's pass does not find it. */
void a_unit_is_listed_in_one_context_only()
{
	Memory memory;
	v2::PatchTable table{16, 16, memory.words.data()};
	const auto a = add(table, memory, 0, 16, pc_a);
	activate(table, a);
	table.activate(a, 1, epoch + 1);
	require(!table.active(a, epoch + 1) && table.active(a, epoch));
	const std::array<v2::CodeRange, 1> change{{{pc_a, 4}}};
	require(table.retire_overlapping(memory.writer(), 1, change) == 0);
	require(!table.dead(a));
	require(table.retire_overlapping(memory.writer(), 0, change) == 1);
	require(table.dead(a));
}

/* A unit only a dispatch may enter (it restores guest state from CpuState on
 * a path out) is not a link target: the site stays a nop and no edge is
 * made. */
void a_unit_only_a_dispatch_may_enter_is_not_linked_to()
{
	Memory memory;
	v2::PatchTable table{16, 16, memory.words.data()};
	const auto a = add(table, memory, 0, 16, pc_a);
	for (std::size_t index = 0; index < 16; ++index)
		memory.words[32 + index] = v2::site_nop;
	const auto b = table.add_unit({.key = pc_b,
				       .entry = memory.at(32),
				       .code_bytes = 64,
				       .span_bytes = 64,
				       .dispatch_only = true});
	require(b != v2::no_unit && table.dispatch_only(b) && !table.dispatch_only(a));
	activate(table, a);
	activate(table, b);
	memory.written.clear();
	require(table.link(memory.writer(), a, memory.at(7), b, epoch) ==
		LinkOutcome::dispatch_only);
	require(memory.written.empty() && memory.words[7] == v2::site_nop);
	require(table.edges() == 0);
	/* It links onward as a source as any unit does. */
	require(table.link(memory.writer(), b, memory.at(39), a, epoch) ==
		LinkOutcome::linked);
}

/* A unit keyed with the tracked bit, or with it and the top-byte-ignore bit,
 * holds the guest bytes of its masked address: a write over them retires it
 * with its ordinary twin, a write beside them retires neither, and the
 * tracked unit is no link target. */
void a_tracked_key_names_the_guest_bytes_of_its_address()
{
	namespace aarch32 = uml::cpu::arm64::aarch32;
	Memory memory;
	v2::PatchTable table{16, 16, memory.words.data()};
	const auto plain = add(table, memory, 0, 16, pc_a);
	const auto tracked = add(table, memory, 32, 16,
				 pc_a | aarch32::a64_tracked_key_bit);
	const auto both = add(table, memory, 64, 16,
			      pc_a | aarch32::a64_tracked_key_bit |
				      aarch32::a64_tbi_key_bit);
	activate(table, plain);
	activate(table, tracked);
	activate(table, both);
	require(aarch32::key_fetch_address(
			pc_a | aarch32::a64_tracked_key_bit) == pc_a);
	/* A write beside the 64 bytes of the guest span retires none. */
	require(table.retire_overlapping(memory.writer(), 0,
					 std::array<v2::CodeRange, 1>{
						 {{pc_a + 64, 4}}}) == 0);
	require(!table.dead(plain) && !table.dead(tracked) && !table.dead(both));
	/* A write over its guest bytes retires all three. */
	require(table.retire_overlapping(memory.writer(), 0,
					 std::array<v2::CodeRange, 1>{
						 {{pc_a + 4, 4}}}) == 3);
	require(table.dead(plain) && table.dead(tracked) && table.dead(both));
}

/* A source that is retired gets no write when its target is retired later:
 * its edge went with it. */
void a_retired_source_receives_no_unpatch_write()
{
	Memory memory;
	v2::PatchTable table{16, 16, memory.words.data()};
	const auto a = add(table, memory, 0, 16, pc_a);
	const auto b = add(table, memory, 32, 16, pc_b);
	activate(table, a);
	activate(table, b);
	require(table.link(memory.writer(), a, memory.at(7), b, epoch) ==
		LinkOutcome::linked);
	memory.written.clear();
	/* The source goes first. */
	require(table.retire_overlapping(memory.writer(), 0,
					 std::array<v2::CodeRange, 1>{{{pc_a, 4}}}) == 1);
	require(Walk::in_edges(table, b) == 0 && table.edges() == 0);
	require(memory.written.empty());
	require(table.retire_overlapping(memory.writer(), 0,
					 std::array<v2::CodeRange, 1>{{{pc_b, 4}}}) == 1);
	require(memory.written.empty());
	/* Both in one pass: nothing is written either. */
	Memory both;
	v2::PatchTable pair{16, 16, both.words.data()};
	const auto c = add(pair, both, 0, 16, pc_a);
	const auto d = add(pair, both, 32, 16, pc_b);
	activate(pair, c);
	activate(pair, d);
	require(pair.link(both.writer(), c, both.at(7), d, epoch) == LinkOutcome::linked);
	both.written.clear();
	require(pair.retire_overlapping(both.writer(), 0,
					std::array<v2::CodeRange, 1>{{{pc_a, 0x400}}}) == 2);
	require(both.written.empty() && pair.edges() == 0);
}

/* The edge is reserved before the word is written: with none left the link is
 * refused and the site is as it was; a word that cannot be written leaves
 * no edge behind. */
void an_edge_is_reserved_before_the_word_is_written()
{
	Memory memory;
	v2::PatchTable table{16, 1, memory.words.data()};
	const auto a = add(table, memory, 0, 16, pc_a);
	const auto b = add(table, memory, 32, 16, pc_b);
	activate(table, a);
	activate(table, b);
	memory.refuse = true;
	require(table.link(memory.writer(), a, memory.at(7), b, epoch) ==
		LinkOutcome::write_failed);
	require(table.edges() == 0 && memory.words[7] == v2::site_nop);
	memory.refuse = false;
	require(table.link(memory.writer(), a, memory.at(7), b, epoch) ==
		LinkOutcome::linked);
	memory.written.clear();
	require(table.link(memory.writer(), a, memory.at(8), b, epoch) ==
		LinkOutcome::edge_pool_full);
	require(memory.written.empty() && memory.words[8] == v2::site_nop);
	/* Freeing the edge gives it back. */
	table.wipe_context(memory.writer(), 0);
	require(table.edges() == 0);
	activate(table, a);
	activate(table, b);
	require(table.link(memory.writer(), a, memory.at(8), b, epoch) ==
		LinkOutcome::linked);
}

/* A wipe restores every patch of the context and leaves the units live and
 * linkable again at a new epoch; another context's links stay. */
void a_wipe_restores_every_patch_of_its_context_only()
{
	Memory memory;
	v2::PatchTable table{16, 16, memory.words.data()};
	const auto a = add(table, memory, 0, 16, pc_a);
	const auto b = add(table, memory, 32, 16, pc_b);
	const auto c = add(table, memory, 64, 16, pc_a + 0x40);
	const auto d = add(table, memory, 96, 16, pc_b + 0x40);
	table.activate(a, 0, epoch);
	table.activate(b, 0, epoch);
	table.activate(c, 1, epoch + 1);
	table.activate(d, 1, epoch + 1);
	require(table.link(memory.writer(), a, memory.at(7), b, epoch) == LinkOutcome::linked);
	require(table.link(memory.writer(), b, memory.at(40), a, epoch) == LinkOutcome::linked);
	require(table.link(memory.writer(), c, memory.at(71), d, epoch + 1) == LinkOutcome::linked);
	table.wipe_context(memory.writer(), 0);
	require(memory.words[7] == v2::site_nop && memory.words[40] == v2::site_nop);
	require(memory.words[71] == (v2::site_branch | 25U));
	require(table.edges() == 1);
	require(Walk::active_count(table, 0) == 0 && Walk::active_count(table, 1) == 2);
	require(!table.active(a, epoch) && !table.dead(a));
	/* The units relink once they are valid again. */
	table.activate(a, 0, epoch + 2);
	table.activate(b, 0, epoch + 2);
	require(table.link(memory.writer(), a, memory.at(7), b, epoch + 2) == LinkOutcome::linked);
}

/* A unit is retired by a change on any page of its extent. */
void a_change_on_either_page_of_a_unit_retires_it()
{
	Memory memory;
	v2::PatchTable table{16, 16, memory.words.data()};
	/* A unit of 64 words that begins 8 bytes before a 4 KiB boundary. */
	const std::uint64_t start = 0x4000'1ff8;
	const auto a = add(table, memory, 0, 16, start, 256);
	const auto b = add(table, memory, 32, 16, pc_b);
	activate(table, a);
	activate(table, b);
	require(table.link(memory.writer(), b, memory.at(40), a, epoch) == LinkOutcome::linked);
	/* The second page. */
	require(table.retire_overlapping(memory.writer(), 0,
					 std::array<v2::CodeRange, 1>{{{0x4000'2010, 4}}}) == 1);
	require(table.dead(a) && memory.words[40] == v2::site_nop);
	/* A range just past the extent, and one just before it, leave a unit. */
	Memory other;
	v2::PatchTable second{16, 16, other.words.data()};
	const auto c = add(second, other, 0, 16, start, 256);
	activate(second, c);
	require(second.retire_overlapping(other.writer(), 0,
					  std::array<v2::CodeRange, 2>{{{start + 256, 8},
									 {start - 8, 8}}}) == 0);
	require(second.retire_overlapping(other.writer(), 0,
					  std::array<v2::CodeRange, 1>{{{start + 255, 1}}}) == 1);
	/* A range of length zero, with no end, names a whole address space. */
	Memory whole;
	v2::PatchTable third{16, 16, whole.words.data()};
	const auto d = add(third, whole, 0, 16, pc_a);
	activate(third, d);
	require(third.retire_overlapping(whole.writer(), 0,
					 std::array<v2::CodeRange, 1>{{{0, ~std::uint64_t{0}}}}) == 1);
}

/* A live unit is on one context's list and in one bucket of the page index,
 * and a unit that is dead or not active anywhere is on neither. */
void require_indexed(const v2::PatchTable &table)
{
	require(Walk::linked_both_ways(table));
	for (UnitId unit = 1; unit <= table.units(); ++unit) {
		const auto listed = Walk::active_places(table, unit);
		require(listed <= 1 && Walk::index_places(table, unit) == listed);
		require(!table.dead(unit) || listed == 0);
	}
}

[[nodiscard]] std::size_t change(v2::PatchTable &table, Memory &memory,
				 unsigned context, std::uint64_t address,
				 std::uint64_t length = 4)
{
	const auto retired = table.retire_overlapping(memory.writer(), context,
		std::array<v2::CodeRange, 1>{{{address, length}}});
	require_indexed(table);
	return retired;
}

/* A table with many more buckets than the rows have pages, so that a page
 * looked up in the wrong bucket is not found by a shared one. */
constexpr std::size_t wide_table = 4096;
constexpr std::uint64_t page_size = v2::unit_page_bytes;
constexpr std::uint64_t page_c = 0x5000'0000;

/* A unit is indexed by its first page, and a change to either of the pages
 * it lies on finds it. */
void a_change_to_either_page_of_a_unit_finds_it_in_the_index()
{
	for (const auto address : {page_c + page_size - 8, page_c + page_size}) {
		Memory memory;
		v2::PatchTable table{wide_table, 16, memory.words.data()};
		const auto a = add(table, memory, 0, 16,
				   page_c + page_size - 8, 64);
		activate(table, a);
		require_indexed(table);
		require(change(table, memory, 0, address) == 1);
		require(table.dead(a));
	}
	/* A page further on has nothing of it. */
	Memory memory;
	v2::PatchTable table{wide_table, 16, memory.words.data()};
	const auto a = add(table, memory, 0, 16, page_c + page_size - 8, 64);
	activate(table, a);
	require(change(table, memory, 0, page_c + 2 * page_size) == 0);
	require(change(table, memory, 0, page_c - page_size) == 0);
	require(!table.dead(a));
}

/* A unit with no extent, or one too long for two pages, is found by a change
 * anywhere. */
void a_unit_with_no_extent_is_found_by_every_change()
{
	for (const auto span : {std::uint16_t{0}, std::uint16_t{4097}}) {
		Memory memory;
		v2::PatchTable table{wide_table, 16, memory.words.data()};
		const auto a = add(table, memory, 0, 16, pc_a, span);
		activate(table, a);
		require_indexed(table);
		const std::uint64_t address =
			span == 0 ? page_c : pc_a + page_size;
		require(change(table, memory, 0, address) == 1);
		require(table.dead(a));
	}
}

/* Two address spaces' units on one page: a change in one retires its own. */
void a_change_retires_the_units_of_its_own_context()
{
	Memory memory;
	v2::PatchTable table{wide_table, 16, memory.words.data()};
	const auto a = add(table, memory, 0, 16, pc_a);
	const auto b = add(table, memory, 32, 16, pc_a);
	table.activate(a, 0, epoch);
	table.activate(b, 1, epoch + 1);
	require_indexed(table);
	require(change(table, memory, 0, pc_a) == 1);
	require(table.dead(a) && !table.dead(b));
	require(change(table, memory, 1, pc_a) == 1);
	require(table.dead(b));
}

/* A page emptied by a change holds units again, and a wipe takes a context's
 * units off the index without retiring them. */
void a_page_is_filled_again_and_a_wipe_empties_the_index()
{
	Memory memory;
	v2::PatchTable table{wide_table, 16, memory.words.data()};
	const auto a = add(table, memory, 0, 16, pc_a);
	const auto b = add(table, memory, 32, 16, pc_a + 0x40);
	activate(table, a);
	activate(table, b);
	require(change(table, memory, 0, pc_a, 0x80) == 2);
	const auto c = add(table, memory, 64, 16, pc_a);
	const auto d = add(table, memory, 96, 16, pc_b);
	activate(table, c);
	activate(table, d);
	require_indexed(table);
	require(change(table, memory, 0, pc_a) == 1);
	require(table.dead(c) && !table.dead(d));

	table.wipe_context(memory.writer(), 0);
	require_indexed(table);
	require(Walk::index_places(table, d) == 0);
	require(change(table, memory, 0, pc_b) == 0);
	require(!table.dead(d));
	table.activate(d, 0, epoch + 1);
	require(change(table, memory, 0, pc_b) == 1);
	require(table.dead(d));

	table.reset();
	const auto e = add(table, memory, 0, 16, pc_a);
	activate(table, e);
	require_indexed(table);
	require(change(table, memory, 0, pc_a) == 1);
}

/* A change of more pages than are looked up walks the context's units: the
 * ones inside it are retired and the ones outside it are not. */
void a_change_of_many_pages_walks_the_contexts_units()
{
	Memory memory;
	v2::PatchTable table{wide_table, 16, memory.words.data()};
	const auto first = add(table, memory, 0, 16, page_c);
	const auto middle = add(table, memory, 32, 16, page_c + 40 * page_size);
	const auto last = add(table, memory, 64, 16, page_c + 99 * page_size);
	const auto outside = add(table, memory, 96, 16, page_c + 100 * page_size);
	for (const auto unit : {first, middle, last, outside})
		activate(table, unit);
	require(change(table, memory, 0, page_c, 100 * page_size) == 3);
	require(table.dead(first) && table.dead(middle) && table.dead(last));
	require(!table.dead(outside));
}

/* Against a plain walk of the units: whatever is activated, changed, wiped
 * and reset, a change retires exactly the units its ranges cover. */
void the_index_retires_what_a_walk_of_the_units_would()
{
	Memory memory;
	v2::PatchTable table{256, 16, memory.words.data()};
	std::uint64_t state = 0x2545'f491'4f6c'dd1dULL;
	const auto next = [&](std::uint64_t bound) {
		state ^= state << 13;
		state ^= state >> 7;
		state ^= state << 17;
		return state % bound;
	};
	struct Model final {
		std::uint64_t address;
		std::uint16_t span;
		int context;
		bool dead;
	};
	std::vector<Model> units;
	std::size_t words = 0;
	std::uint64_t epochs[3] = {1, 2, 3};
	const auto pick = [&]() -> std::uint64_t {
		return page_c + next(6) * page_size + 4 * next(1024);
	};
	for (unsigned step = 0; step < 20000; ++step) {
		switch (next(8)) {
		case 0:
		case 1: {
			if (units.size() >= 200 || words + 4 > memory.words.size())
				break;
			const auto address = pick();
			const auto span = static_cast<std::uint16_t>(
				next(16) == 0 ? 0 : 4 * (1 + next(64)));
			const auto unit = add(table, memory, words, 4, address,
					      span);
			require(unit == units.size() + 1);
			words += 4;
			units.push_back({address, span, -1, false});
			break;
		}
		case 2:
		case 3: {
			if (units.empty())
				break;
			const auto item = next(units.size());
			const auto context = static_cast<int>(next(3));
			const auto unit = static_cast<UnitId>(item + 1);
			auto &model = units[item];
			const bool listed = table.activate(unit,
				static_cast<unsigned>(context),
				epochs[context]);
			require(listed == (!model.dead &&
				(model.context < 0 || model.context == context)));
			if (listed)
				model.context = context;
			break;
		}
		case 4:
		case 5: {
			const auto context = static_cast<int>(next(3));
			const auto address = pick();
			const std::uint64_t length = next(10) == 0 ?
				1 + next(80) * page_size : 4 * (1 + next(8));
			std::size_t expected = 0;
			for (auto &model : units) {
				if (model.dead || model.context != context)
					continue;
				if (model.span != 0 &&
				    !(address < model.address + model.span &&
				      address + length > model.address))
					continue;
				model.dead = true;
				model.context = -1;
				++expected;
			}
			require(change(table, memory,
				static_cast<unsigned>(context), address,
				length) == expected);
			break;
		}
		case 6: {
			const auto context = static_cast<int>(next(3));
			table.wipe_context(memory.writer(),
					   static_cast<unsigned>(context));
			for (auto &model : units)
				if (model.context == context)
					model.context = -1;
			epochs[context] += 3;
			break;
		}
		default:
			if (next(64) == 0) {
				table.reset();
				units.clear();
				words = 0;
			}
			break;
		}
		if (step % 97 == 0)
			require_indexed(table);
		for (std::size_t item = 0; item < units.size(); ++item)
			require(table.dead(static_cast<UnitId>(item + 1)) ==
				units[item].dead);
	}
}

/* What a link needs: both ends active in the epoch, one mode, and a target
 * within the reach of `b`. What the target needs of the dispatch that ran its
 * source (the vectors, the FP environment) is no condition: the target tests
 * it at its own entry. */
void a_link_is_made_only_between_units_that_may_chain()
{
	Memory memory;
	v2::PatchTable table{16, 16, memory.words.data()};
	const auto a = add(table, memory, 0, 16, pc_a);
	const auto b = add(table, memory, 32, 16, pc_b);
	const auto c = add(table, memory, 64, 16, pc_b + 0x40);
	const auto tbi = add(table, memory, 96, 16,
			     uml::cpu::arm64::translation_key(pc_b + 0x80,
							      uml::cpu::arm64::translation_mode_tbi));
	activate(table, a);
	activate(table, b);
	activate(table, c);
	activate(table, tbi);
	/* Not active at another epoch. */
	require(table.link(memory.writer(), a, memory.at(7), b, epoch + 1) ==
		LinkOutcome::not_linkable);
	/* Units link to each other whichever of them holds vector words. */
	require(table.link(memory.writer(), a, memory.at(7), b, epoch) ==
		LinkOutcome::linked);
	require(table.link(memory.writer(), b, memory.at(40), a, epoch) == LinkOutcome::linked);
	require(table.link(memory.writer(), b, memory.at(41), c, epoch) == LinkOutcome::linked);
	/* Another mode never links, either way. */
	require(table.link(memory.writer(), a, memory.at(8), tbi, epoch) ==
		LinkOutcome::other_mode);
	require(table.link(memory.writer(), tbi, memory.at(104), a, epoch) ==
		LinkOutcome::other_mode);
	/* A site outside the source, or not word-aligned, is no site of it. */
	require(table.link(memory.writer(), a, memory.at(40), a, epoch) ==
		LinkOutcome::not_linkable);
	require(table.link(memory.writer(),
			   a, reinterpret_cast<const char *>(memory.at(9)) + 2, a, epoch) ==
		LinkOutcome::not_linkable);
	require(table.link(memory.writer(), a, memory.at(16), a, epoch) ==
		LinkOutcome::not_linkable);
	/* A unit links to itself. */
	require(table.link(memory.writer(), a, memory.at(9), a, epoch) == LinkOutcome::linked);
	require(memory.words[9] == (v2::site_branch | (0x03ff'ffffU & static_cast<std::uint32_t>(-9))));
}

/* Reach is the range of `b`: a unit 192 MiB from the site is refused, one
 * 100 MiB from it is linked. */
void a_target_beyond_the_reach_of_b_stays_unlinked()
{
	constexpr std::size_t span = std::size_t{192} * 1024 * 1024;
	void *mapping = ::mmap(nullptr, span + 4096, PROT_READ | PROT_WRITE,
			       MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
	require(mapping != MAP_FAILED);
	auto *words = static_cast<std::uint32_t *>(mapping);
	v2::PatchTable table{4, 4, mapping};
	words[4] = v2::site_nop;
	const auto a = table.add_unit({.key = pc_a, .entry = &words[0],
				       .code_bytes = 64, .span_bytes = 64});
	const auto near = table.add_unit(
		{.key = pc_b, .entry = &words[std::size_t{100} * 1024 * 256],
		 .code_bytes = 64, .span_bytes = 64});
	const auto far = table.add_unit(
		{.key = pc_b + 0x100, .entry = &words[span / 4 - 32],
		 .code_bytes = 64, .span_bytes = 64});
	require(a != v2::no_unit && near != v2::no_unit && far != v2::no_unit);
	for (const auto unit : {a, near, far})
		table.activate(unit, 0, epoch);
	std::vector<std::uint32_t> written;
	struct Spy final {
		std::vector<std::uint32_t> *written;
		static bool write(void *self, void *, std::uint32_t word) noexcept
		{
			static_cast<Spy *>(self)->written->push_back(word);
			return true;
		}
	} spy{&written};
	const v2::WordWriter writer{&spy, &Spy::write};
	require(table.link(writer, a, &words[4], far, epoch) == LinkOutcome::out_of_reach);
	require(written.empty() && table.edges() == 0);
	require(table.link(writer, a, &words[4], near, epoch) == LinkOutcome::linked);
	require(written.size() == 1 && table.edges() == 1);
	::munmap(mapping, span + 4096);
}

/* The unit that holds an address, by binary search over the units placed in
 * order; a unit that does not follow the last one is refused. */
void a_unit_is_found_by_an_address_in_its_code()
{
	Memory memory;
	v2::PatchTable table{4, 4, memory.words.data()};
	const auto a = add(table, memory, 0, 16, pc_a);
	const auto b = add(table, memory, 32, 16, pc_b);
	require(table.unit_containing(memory.at(0)) == a);
	require(table.unit_containing(memory.at(15)) == a);
	require(table.unit_containing(memory.at(16)) == v2::no_unit);
	require(table.unit_containing(memory.at(31)) == v2::no_unit);
	require(table.unit_containing(memory.at(32)) == b);
	require(table.unit_containing(memory.at(47)) == b);
	require(table.unit_containing(memory.at(48)) == v2::no_unit);
	/* A unit that begins inside the last, or before it. */
	require(table.add_unit({.key = pc_a, .entry = memory.at(40), .code_bytes = 16,
				.span_bytes = 4}) == v2::no_unit);
	require(table.add_unit({.key = pc_a, .entry = memory.at(2), .code_bytes = 16,
				.span_bytes = 4}) == v2::no_unit);
	/* A full table refuses, and a reset forgets the units. */
	require(add(table, memory, 64, 4, pc_a + 4) != v2::no_unit);
	require(add(table, memory, 72, 4, pc_a + 8) != v2::no_unit);
	require(table.add_unit({.key = pc_a, .entry = memory.at(80), .code_bytes = 16,
				.span_bytes = 4}) == v2::no_unit);
	table.reset();
	require(table.units() == 0 && table.unit_containing(memory.at(0)) == v2::no_unit);
	require(add(table, memory, 0, 4, pc_a) == 1);
}

/* A reset drops the lists with the units: a stale id never names a unit of
 * the next fill. */
void a_reset_forgets_the_lists_and_the_edges()
{
	Memory memory;
	v2::PatchTable table{16, 4, memory.words.data()};
	const auto a = add(table, memory, 0, 16, pc_a);
	const auto b = add(table, memory, 32, 16, pc_b);
	activate(table, a);
	activate(table, b);
	require(table.link(memory.writer(), a, memory.at(7), b, epoch) == LinkOutcome::linked);
	table.reset();
	require(table.edges() == 0 && Walk::active_count(table, 0) == 0 && table.units() == 0);
	/* The next fill's units start unlinked. */
	const auto c = add(table, memory, 0, 16, pc_a);
	require(c == 1 && !table.active(c, epoch) && Walk::in_edges(table, c) == 0 &&
		Walk::out_edges(table, c) == 0);
}


/* An entry holds the target with the tag, the unit's entry and its owner; a
 * target no probe can match is not trained. */
void an_indirect_entry_names_its_target_under_the_tag_of_its_dispatch()
{
	v2::IndirectTable table;
	const std::uint64_t tag = v2::indirect_tag_bits(5, 4);
	require(tag == ((std::uint64_t{5} << 51U) | (std::uint64_t{4} << 48U)));
	const std::uint64_t target = 0x4000'1234 & ~std::uint64_t{3};
	const char host = 0;
	require(table.train(target, tag, &host, 3));
	const auto &entry = table.entries()[v2::IndirectTable::index_of(target)];
	require(entry.key == (target | tag));
	require(entry.entry == reinterpret_cast<std::uint64_t>(&host));
	/* No entry of a probe can hold these: a bit above 47 (the probe misses
	 * for it before it indexes), a target that is not a word's, a zero tag
	 * (which a cleared entry would match), no entry and no owner. */
	require(!table.train(target | (std::uint64_t{1} << 48U), tag, &host, 3));
	require(!table.train(target | 2U, tag, &host, 3));
	require(!table.train(target, 0, &host, 3));
	require(!table.train(target, tag, nullptr, 3));
	require(!table.train(target, tag, &host, v2::no_unit));
	/* Another tag is another key. */
	const auto other = v2::indirect_tag_bits(6, 4);
	require(table.train(target, other, &host, 3));
	require(table.entries()[v2::IndirectTable::index_of(target)].key ==
		(target | other));
}

bool is_dead_unit(const void *self, UnitId unit) noexcept
{
	return unit == *static_cast<const UnitId *>(self);
}

/* A ranged retirement clears the entries its units own and no others. */
void a_retirement_clears_the_entries_the_retired_unit_owned()
{
	v2::IndirectTable table;
	const auto tag = v2::indirect_tag_bits(1, 0);
	const char host = 0;
	require(table.train(0x1000, tag, &host, 1));
	require(table.train(0x1004, tag, &host, 2));
	require(table.train(0x1008, tag, &host, 2));
	const UnitId dead = 2;
	require(table.clear_dead(&is_dead_unit, &dead) == 2);
	require(table.entries()[v2::IndirectTable::index_of(0x1000)].key != 0);
	require(table.entries()[v2::IndirectTable::index_of(0x1004)].key == 0 &&
		table.entries()[v2::IndirectTable::index_of(0x1004)].entry == 0);
	require(table.entries()[v2::IndirectTable::index_of(0x1008)].key == 0);
	/* Nothing is left to clear, and the entry of the live owner stays. */
	require(table.clear_dead(&is_dead_unit, &dead) == 0);
	require(table.entries()[v2::IndirectTable::index_of(0x1000)].key != 0);
}

/* More entries than the list holds set overflow, and the next retirement
 * looks at every entry: the one of the 1,025th target is the retired
 * unit's. */
void a_list_that_overflowed_is_cleared_from_every_entry()
{
	v2::IndirectTable table;
	const auto tag = v2::indirect_tag_bits(1, 0);
	const char host = 0;
	for (std::size_t index = 0; index < v2::indirect_dirty_capacity; ++index)
		require(table.train(4U * (index + 1U), tag, &host, 1));
	require(!Indirect::overflowed(table) && Indirect::listed(table) == v2::indirect_dirty_capacity);
	const std::uint64_t last = 4U * (v2::indirect_dirty_capacity + 1U);
	require(table.train(last, tag, &host, 9));
	require(Indirect::overflowed(table));
	/* Training the same index again lists nothing more. */
	require(table.train(last, tag, &host, 9));
	require(Indirect::listed(table) == v2::indirect_dirty_capacity);
	const UnitId dead = 9;
	require(table.clear_dead(&is_dead_unit, &dead) == 1);
	require(table.entries()[v2::IndirectTable::index_of(last)].key == 0);
	/* A whole clear forgets the overflow. */
	table.clear();
	require(!Indirect::overflowed(table) && Indirect::listed(table) == 0);
	require(table.entries()[v2::IndirectTable::index_of(4)].key == 0);
}

/* A context draws one tag, whatever its dispatches set up, and a tag is never
 * zero. A wipe takes it: the next dispatch has a tag no key of the old entries
 * carries. */
void a_wipe_gives_the_context_a_tag_no_old_entry_carries()
{
	v2::IndirectTable table;
	v2::PatchTable::Context context;
	const auto first = table.tag_for(context);
	require(first != 0);
	require(table.tag_for(context) == first);
	v2::IndirectTable::drop_tags(context);
	const auto second = table.tag_for(context);
	require(second != 0 && second != first);
	/* Another context has its own. */
	v2::PatchTable::Context other;
	const auto third = table.tag_for(other);
	require(third != 0 && third != first && third != second);
}

/* When the 13-bit counter has run out the table is cleared whole and every
 * context takes tags again: no tag value names two contexts. */
void the_tags_running_out_clears_the_table_and_starts_a_round()
{
	v2::IndirectTable table;
	std::vector<v2::PatchTable::Context> contexts(v2::indirect_tag_limit + 2U);
	const char host = 0;
	require(table.train(0x2000, v2::indirect_tag_bits(1, 0), &host, 1));
	const auto round = Indirect::round(table);
	std::size_t drawn = 0;
	/* Each context draws one tag; stop short of the last. */
	for (auto &context : contexts) {
		if (drawn == v2::indirect_tag_limit)
			break;
		require(table.tag_for(context) != 0);
		++drawn;
	}
	require(drawn == v2::indirect_tag_limit && Indirect::round(table) == round);
	require(table.entries()[v2::IndirectTable::index_of(0x2000)].key != 0);
	const auto before = contexts[0].tag;
	/* The next draw has none to give. */
	v2::PatchTable::Context late;
	const auto tag = table.tag_for(late);
	require(tag == 1 && Indirect::round(table) == round + 1);
	require(table.entries()[v2::IndirectTable::index_of(0x2000)].key == 0);
	/* A context of the earlier round draws again, and gets another value than
	 * it had. */
	const auto again = table.tag_for(contexts[0]);
	require(contexts[0].round == Indirect::round(table) && again != before &&
		again != tag);
}

const char *current_row = "";

void report_row(int)
{
	constexpr char prefix[] = "row: ";
	(void)!::write(2, prefix, sizeof(prefix) - 1);
	(void)!::write(2, current_row, std::strlen(current_row));
	(void)!::write(2, "\n", 1);
	std::signal(SIGABRT, SIG_DFL);
	std::raise(SIGABRT);
}

const char *only_row = nullptr;
std::size_t rows_run = 0;

void row(const char *name, void (*body)())
{
	if (only_row != nullptr && std::strstr(name, only_row) == nullptr)
		return;
	current_row = name;
	++rows_run;
	body();
}

#define ROW(name) row(#name, &name)

} // namespace

int main(int argc, char **argv)
{
	if (argc > 1)
		only_row = argv[1];
	std::signal(SIGABRT, &report_row);
	ROW(a_link_patches_its_site_and_a_retirement_restores_it);
	ROW(a_tracked_key_names_the_guest_bytes_of_its_address);
	ROW(a_retired_source_receives_no_unpatch_write);
	ROW(a_unit_is_listed_in_one_context_only);
	ROW(a_unit_only_a_dispatch_may_enter_is_not_linked_to);
	ROW(an_edge_is_reserved_before_the_word_is_written);
	ROW(a_wipe_restores_every_patch_of_its_context_only);
	ROW(a_change_on_either_page_of_a_unit_retires_it);
	ROW(a_change_to_either_page_of_a_unit_finds_it_in_the_index);
	ROW(a_unit_with_no_extent_is_found_by_every_change);
	ROW(a_change_retires_the_units_of_its_own_context);
	ROW(a_page_is_filled_again_and_a_wipe_empties_the_index);
	ROW(a_change_of_many_pages_walks_the_contexts_units);
	ROW(the_index_retires_what_a_walk_of_the_units_would);
	ROW(a_link_is_made_only_between_units_that_may_chain);
	ROW(a_target_beyond_the_reach_of_b_stays_unlinked);
	ROW(a_unit_is_found_by_an_address_in_its_code);
	ROW(a_reset_forgets_the_lists_and_the_edges);
	ROW(an_indirect_entry_names_its_target_under_the_tag_of_its_dispatch);
	ROW(a_retirement_clears_the_entries_the_retired_unit_owned);
	ROW(a_list_that_overflowed_is_cleared_from_every_entry);
	ROW(a_wipe_gives_the_context_a_tag_no_old_entry_carries);
	ROW(the_tags_running_out_clears_the_table_and_starts_a_round);
	if (rows_run == 0) {
		std::fprintf(stderr, "no row matches \"%s\"\n", only_row);
		return 1;
	}
	return 0;
}
