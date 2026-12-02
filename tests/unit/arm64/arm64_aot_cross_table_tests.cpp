// SPDX-License-Identifier: GPL-2.0-or-later
/* The cross-library lookup of the ahead-of-time runtime: the table rewritten
 * code branches through (aot_runtime.hpp: CrossTable) answers every address
 * exactly as the scan over its entries does, whatever the guess in its hint
 * holds, and keeps the layout the generated code reads (tools/aot/rewrite.py).
 *
 * argv[1] is the directory of tools/aot, whose rewrite.py states the offsets
 * the table is held to. The binder's own tables (real instances, the answer
 * that follows the entry, the counters) are held to the scan only where the
 * runtime has its test hooks (a diagnostics build). */
#include "cpu/arm64/aot/aot_runtime.hpp"

#if UML_AOT_DIAGNOSTICS
#include "cpu/arm64/aot/aot_diagnostics.hpp"
#endif

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace aot = uml::cpu::arm64::aot;
using Table = aot::CrossTable;
using Entry = aot::CrossEntry;

#define require(condition) \
	do { \
		if (!(condition)) { \
			std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, \
				#condition); \
			return false; \
		} \
	} while (false)

/* The layout the generated thunks read, and the sizes of what each executor
 * thread holds. */
static_assert(sizeof(Entry) == 40);
static_assert(offsetof(Entry, bias) == 16 && offsetof(Entry, pages) == 24);
static_assert(offsetof(Table, refill) == 0 && offsetof(Table, lookup) == 8 &&
	offsetof(Table, mops) == 16 && offsetof(Table, cross) == 24);
static_assert(offsetof(Table, count) == 32 && offsetof(Table, entries) == 40);
static_assert(Table::capacity == 128);
static_assert(Table::hint_slots == 512);
static_assert(sizeof(Table) == 5680);

constexpr std::uint64_t max_address = ~std::uint64_t{0};

/* A table's entries as the binder writes them: any order, then sealed. */
struct Range final {
	std::uint64_t low, high;
};

void load(Table &table, const std::vector<Range> &ranges)
{
	table.count = ranges.size();
	for (std::size_t at = 0; at < ranges.size(); ++at)
		table.entries[at] = {ranges[at].low, ranges[at].high,
			ranges[at].low, nullptr, static_cast<std::uint32_t>(at), 0};
	table.seal();
}

/* The entries of a table that hold nothing, or that overlap the next. */
bool sound_ranges(const std::vector<Range> &ranges)
{
	auto sorted = ranges;
	std::sort(sorted.begin(), sorted.end(),
		[](const Range &a, const Range &b) { return a.low < b.low; });
	for (std::size_t at = 0; at < sorted.size(); ++at)
		if (sorted[at].low >= sorted[at].high ||
		    (at != 0 && sorted[at - 1].high > sorted[at].low))
			return false;
	return true;
}

/* `count` ranges that do not overlap: some adjacent, some a byte or a page
 * or a gigabyte apart, some of a byte, some of megabytes, edges on the
 * hint's regions, and (`top`) up against the end of the address space. */
std::vector<Range> disjoint_ranges(std::mt19937_64 &rng, std::size_t count,
	bool top)
{
	std::vector<Range> ranges;
	std::uint64_t cursor = top ? max_address - (std::uint64_t{count} << 30) :
		0x1000 + (rng() & 0x7fff'ffff'ffffULL);
	for (std::size_t at = 0; at < count; ++at) {
		std::uint64_t gap = 0;
		switch (rng() % 5) {
		case 0:
			gap = 0;
			break;
		case 1:
			gap = 1 + rng() % 16;
			break;
		case 2:
			gap = 4096 * (1 + rng() % 8);
			break;
		case 3:
			gap = (rng() % 3) << aot::CrossTable::hint_shift;
			break;
		default:
			gap = rng() % (std::uint64_t{1} << 28);
			break;
		}
		std::uint64_t size = 0;
		switch (rng() % 4) {
		case 0:
			size = 1 + rng() % 64;
			break;
		case 1:
			size = 4096 * (1 + rng() % 64);
			break;
		case 2:
			size = (1 + rng() % 4) << aot::CrossTable::hint_shift;
			break;
		default:
			size = 1 + rng() % (std::uint64_t{1} << 23);
			break;
		}
		if (cursor > max_address - gap - size - 1)
			break;
		const auto low = cursor + gap;
		ranges.push_back({low, low + size});
		cursor = low + size;
	}
	return ranges;
}

/* `count` ranges that may overlap, nest, repeat, share a start, or hold
 * nothing. */
std::vector<Range> tangled_ranges(std::mt19937_64 &rng, std::size_t count)
{
	std::vector<Range> ranges;
	const std::uint64_t base = 0x7000'0000'0000ULL;
	for (std::size_t at = 0; at < count; ++at) {
		const auto low = base + (rng() % 64) * 4096;
		switch (rng() % 6) {
		case 0:
			ranges.push_back({low, low}); // empty
			break;
		case 1:
			ranges.push_back({low + 8, low}); // inverted
			break;
		case 2:
			ranges.push_back({low, low + 4096 * (1 + rng() % 4)});
			if (!ranges.empty())
				ranges.push_back(ranges.back()); // repeated
			break;
		default:
			ranges.push_back({low, low + 4096 * (1 + rng() % 16)});
			break;
		}
	}
	if (ranges.size() > Table::capacity)
		ranges.resize(Table::capacity);
	return ranges;
}

/* The addresses to ask: both sides of every edge, between entries, random
 * ones everywhere and inside, and the edges of the hint's regions. */
std::vector<std::uint64_t> probes(std::mt19937_64 &rng,
	const std::vector<Range> &ranges, std::size_t random)
{
	std::vector<std::uint64_t> out{0, 1, max_address, max_address - 1,
		std::uint64_t{1} << 63};
	std::uint64_t lowest = max_address, highest = 0;
	for (const auto &range : ranges) {
		lowest = std::min(lowest, range.low);
		highest = std::max(highest, range.high);
		for (const std::uint64_t edge : {range.low, range.high})
			for (const std::int64_t shift : {-2, -1, 0, 1, 2})
				out.push_back(edge + static_cast<std::uint64_t>(shift));
		out.push_back(range.low + (range.high - range.low) / 2);
	}
	for (std::size_t at = 0; at < random && !ranges.empty(); ++at) {
		const auto &range = ranges[rng() % ranges.size()];
		switch (rng() % 4) {
		case 0:
			out.push_back(rng());
			break;
		case 1:
			out.push_back(lowest - (rng() % (std::uint64_t{1} << 21)) +
				rng() % (highest - lowest + (std::uint64_t{1} << 22)));
			break;
		case 2:
			out.push_back(range.low +
				rng() % (range.high > range.low ? range.high - range.low : 1));
			break;
		default: {
			const auto region = (range.low >> Table::hint_shift) +
				rng() % 8 - 2;
			out.push_back((region << Table::hint_shift) +
				static_cast<std::uint64_t>(rng() % 3) - 1);
			break;
		}
		}
	}
	return out;
}

/* find() equals the scan for every probe, and learns the entry it found. */
bool find_equals_the_scan(Table &table, const std::vector<std::uint64_t> &asks,
	std::size_t &found, std::size_t &missed)
{
	for (const auto address : asks) {
		const auto *const want = table.find_by_scan(address);
		const auto *const have = table.find(address);
		if (want != have) {
			std::fprintf(stderr, "address %llx: scan %p, find %p (count %llu "
				"indexed %d)\n", static_cast<unsigned long long>(address),
				static_cast<const void *>(want),
				static_cast<const void *>(have),
				static_cast<unsigned long long>(table.count),
				table.indexed ? 1 : 0);
		}
		require(want == have);
		if (have != nullptr) {
			++found;
			/* An indexed table learns the entry the search found. */
			if (table.indexed)
				require(table.hint[Table::hint_slot(address)] ==
					static_cast<std::size_t>(have - table.entries.data()));
		} else {
			++missed;
		}
	}
	return true;
}

/* Each size of table, disjoint: find() is indexed and equals the scan, with
 * the entries in the order the scan reads them. */
bool disjoint_tables_equal_the_scan()
{
	std::mt19937_64 rng{20261127};
	std::size_t found = 0, missed = 0, tables = 0;
	for (const std::size_t size : {std::size_t{0}, std::size_t{1},
		     std::size_t{2}, std::size_t{3}, std::size_t{63},
		     std::size_t{64}, std::size_t{65}, std::size_t{89},
		     std::size_t{127}, std::size_t{128}}) {
		for (const bool top : {false, true}) {
			for (int round = 0; round < 4; ++round) {
				auto ranges = disjoint_ranges(rng, size, top);
				if (ranges.size() != size)
					continue;
				/* The binder hands the entries over in any order. */
				std::shuffle(ranges.begin(), ranges.end(), rng);
				Table table{};
				load(table, ranges);
				require(table.count == size);
				require(table.indexed == true);
				for (std::size_t at = 1; at < size; ++at)
					require(table.entries[at - 1].low < table.entries[at].low);
				require(find_equals_the_scan(table,
					probes(rng, ranges, 20000), found, missed));
				++tables;
			}
		}
	}
	require(tables >= 60);
	require(found > 100000 && missed > 100000);
	std::printf("disjoint tables: %zu tables, %zu addresses held, %zu not\n",
		tables, found, missed);
	return true;
}

/* Tables the hint cannot serve (overlapping, repeated, empty or inverted
 * entries): the answer is the scan's, the first entry of the table that
 * holds the address. */
bool tangled_tables_equal_the_scan()
{
	std::mt19937_64 rng{424242};
	std::size_t found = 0, missed = 0, indexed = 0, scanned = 0;
	for (int round = 0; round < 400; ++round) {
		const auto ranges = tangled_ranges(rng, 1 + rng() % 40);
		Table table{};
		load(table, ranges);
		require(table.indexed == sound_ranges(ranges));
		(table.indexed ? indexed : scanned) += 1;
		require(find_equals_the_scan(table, probes(rng, ranges, 400), found,
			missed));
	}
	/* Both kinds of table must have been met. */
	require(indexed > 0 && scanned > 100);
	std::printf("tangled tables: %zu served by the hint, %zu by the scan\n",
		indexed, scanned);
	return true;
}

/* Entries that touch, that end a byte before the next, and addresses just
 * outside: no guess can take an address into the wrong entry. */
bool neighbours_never_blur()
{
	for (const std::uint64_t gap : {std::uint64_t{0}, std::uint64_t{1}}) {
		std::vector<Range> ranges;
		std::uint64_t cursor = std::uint64_t{5} << Table::hint_shift;
		for (int at = 0; at < 100; ++at) {
			const std::uint64_t size = 1 + (at % 7) * 4096;
			ranges.push_back({cursor, cursor + size});
			cursor += size + gap;
		}
		Table table{};
		load(table, ranges);
		require(table.indexed);
		for (std::size_t at = 0; at < ranges.size(); ++at) {
			const auto *const inside = table.find(ranges[at].low);
			require(inside == &table.entries[at]);
			require(table.find(ranges[at].high - 1) == &table.entries[at]);
			const auto *const after = table.find(ranges[at].high);
			if (gap == 0 && at + 1 < ranges.size())
				require(after == &table.entries[at + 1]);
			else
				require(after == nullptr);
			if (at != 0 && gap == 1)
				require(table.find(ranges[at].low - 1) == nullptr);
		}
	}
	std::printf("adjacent entries and one-byte gaps: no address blurs\n");
	return true;
}

/* A table the binder rebuilds in place keeps the guesses of the one before:
 * none may change an answer, whatever the new table is (shorter than a
 * guess, shifted, overlapping, empty, the same). */
bool a_stale_hint_never_changes_an_answer()
{
	std::mt19937_64 rng{777};
	Table table{};
	std::size_t found = 0, missed = 0, rebuilds = 0;
	auto ranges = disjoint_ranges(rng, 89, false);
	load(table, ranges);
	require(find_equals_the_scan(table, probes(rng, ranges, 30000), found,
		missed));
	/* Every slot of the hint now names an entry of the 89. */
	for (int round = 0; round < 60; ++round) {
		std::vector<Range> next;
		switch (round % 6) {
		case 0:
			next = disjoint_ranges(rng, 1 + rng() % 4, false); // fewer
			break;
		case 1:
			next = ranges; // the same table, rebuilt
			break;
		case 2:
			next = disjoint_ranges(rng, 128, false); // other places
			break;
		case 3:
			next = tangled_ranges(rng, 30); // not indexable
			break;
		case 4:
			next.clear(); // nothing
			break;
		default:
			next = disjoint_ranges(rng, 89, false);
			break;
		}
		std::shuffle(next.begin(), next.end(), rng);
		load(table, next);
		++rebuilds;
		auto asks = probes(rng, next.empty() ? ranges : next, 3000);
		const auto old_asks = probes(rng, ranges, 3000);
		asks.insert(asks.end(), old_asks.begin(), old_asks.end());
		require(find_equals_the_scan(table, asks, found, missed));
		/* The next round starts from what this one learned. */
		if (round % 6 == 5)
			ranges = next;
	}
	/* The entries past `count` still hold the old table's: a guess that
	 * names one is no answer. */
	std::vector<Range> few{{0x10, 0x20}, {0x30, 0x40}};
	Table shrunk{};
	auto many = disjoint_ranges(rng, 128, false);
	load(shrunk, many);
	require(find_equals_the_scan(shrunk, probes(rng, many, 50000), found,
		missed));
	load(shrunk, few);
	auto old = probes(rng, many, 50000);
	require(find_equals_the_scan(shrunk, old, found, missed));
	require(shrunk.find(0x18) == &shrunk.entries[0]);
	require(shrunk.find(many[0].low) == nullptr);
	std::printf("stale guesses: %zu rebuilds, %zu addresses held, %zu not\n",
		rebuilds, found, missed);
	return true;
}

/* The `wanted` integers of the right-hand side of an assignment: decimal
 * numbers separated by commas and nothing else (a comment aside). An
 * expression such as "24 + 8" is refused, not read as 24. */
bool plain_integers(std::string_view text, unsigned long long *values,
	int wanted)
{
	std::size_t at = 0;
	const auto blanks = [&] {
		while (at < text.size() && (text[at] == ' ' || text[at] == '\t'))
			++at;
	};
	for (int index = 0; index < wanted; ++index) {
		blanks();
		if (index > 0) {
			if (at >= text.size() || text[at] != ',')
				return false;
			++at;
			blanks();
		}
		std::size_t digits = 0;
		unsigned long long value = 0;
		while (at < text.size() && text[at] >= '0' && text[at] <= '9') {
			value = value * 10 + static_cast<unsigned>(text[at] - '0');
			++at;
			++digits;
		}
		if (digits == 0 || digits > 9)
			return false;
		values[index] = value;
	}
	blanks();
	return at == text.size() || text[at] == '#';
}

bool only_plain_integers_are_read()
{
	unsigned long long values[4]{};
	require(plain_integers("0, 8, 16, 24", values, 4));
	require(values[0] == 0 && values[1] == 8 && values[2] == 16 &&
		values[3] == 24);
	require(plain_integers(" 0,8,16,24  # a comment", values, 4));
	require(plain_integers("16, 24", values, 2) && values[1] == 24);
	for (const char *refused : {"0, 8, 16, 24 + 8", "0, 8, 16, 24, 32",
		"0, 8, 16", "0x0, 8, 16, 24", "0, 8, 16, 24.0", "0, 8, 16, (24)",
		"0, 8, 16, 24 * 2", "0, 8,, 16, 24", "", "0, 8, 16, 2400000000000"})
		require(!plain_integers(refused, values, 4));
	return true;
}

/* The generated code's offsets, as the generator declares them (what the
 * generator emits is held to the header by arm64-aot-cross-table-layout). */
bool the_generator_states_the_offsets(const char *path)
{
	std::ifstream file{std::string{path} + "/rewrite.py"};
	require(file.good());
	std::stringstream text;
	text << file.rdbuf();
	const auto source = text.str();
	const auto read = [&](const char *names, unsigned long long (&values)[4],
		int wanted) {
		const auto at = source.find(names);
		if (at == std::string::npos)
			return false;
		const auto equals = source.find('=', at);
		if (equals == std::string::npos)
			return false;
		const std::string line = source.substr(equals + 1,
			source.find('\n', equals) - equals - 1);
		return plain_integers(line, values, wanted);
	};
	unsigned long long table[4]{}, entry[4]{};
	require(read("XTAB_REFILL, XTAB_LOOKUP, XTAB_MOPS, XTAB_CROSS", table, 4));
	require(read("CROSS_BIAS, CROSS_PAGES", entry, 2));
	require(table[0] == offsetof(Table, refill));
	require(table[1] == offsetof(Table, lookup));
	require(table[2] == offsetof(Table, mops));
	require(table[3] == offsetof(Table, cross));
	require(entry[0] == offsetof(Entry, bias));
	require(entry[1] == offsetof(Entry, pages));
	std::printf("rewrite.py reads the table at %llu, %llu, %llu, %llu and the "
		"entry at %llu, %llu\n", table[0], table[1], table[2], table[3],
		entry[0], entry[1]);
	return true;
}

#if UML_AOT_DIAGNOSTICS
/* The binder's tables of real instances, sorted, up to the capacity: the
 * lookup a table answers with is the scan's, hits and refusals and the
 * counters alike. */
struct Span final {
	std::uint64_t base, end;
};

/* The text span of a library, from an instance in a generation of its own. */
Span span_of(aot::Binder &binder, std::uint32_t library,
	unsigned long generation)
{
	if (!binder.bind_for_test(generation, library, 0))
		return {};
	const auto &table = binder.cross(generation, 0);
	for (std::uint64_t at = 0; at < table.count; ++at)
		if (table.entries[at].library == library)
			return {table.entries[at].low, table.entries[at].high};
	return {};
}

bool binder_tables_answer_like_the_scan()
{
	/* The smallest libraries, so that the page states of a hundred and more
	 * instances fit the binder's ring. */
	std::vector<std::uint32_t> libraries;
	for (std::uint32_t id = 0; aot::Binder::library_pages_for_test(id) != 0;
	     ++id)
		libraries.push_back(id);
	require(libraries.size() >= 16);
	std::sort(libraries.begin(), libraries.end(), [](auto a, auto b) {
		return aot::Binder::library_pages_for_test(a) <
			aot::Binder::library_pages_for_test(b);
	});
	libraries.resize(std::min<std::size_t>(libraries.size(), 24));
	std::mt19937_64 rng{9001};
	std::size_t hits = 0, refused = 0, outside = 0, tables = 0;
	for (const std::size_t size : {std::size_t{1}, std::size_t{2},
		     std::size_t{63}, std::size_t{64}, std::size_t{65},
		     std::size_t{89}, std::size_t{128}, std::size_t{129}}) {
		aot::Binder binder;
		require(binder.has_tables());
		const unsigned long generation = 7;
		/* Spans of the libraries, from generations of their own. */
		std::vector<Span> spans;
		for (std::size_t at = 0; at < libraries.size(); ++at)
			spans.push_back(span_of(binder, libraries[at], 1000 + at));
		struct Place final {
			std::uint64_t bias;
			Span span;
		};
		std::vector<Place> placed;
		std::uint64_t cursor = std::uint64_t{0x40} << 36;
		for (std::size_t at = 0; at < size; ++at) {
			const auto library = libraries[at % libraries.size()];
			const auto span = spans[at % libraries.size()];
			require(span.end > span.base);
			/* Touching, a byte apart or far: the instance's low edge is
			 * where the cursor says. */
			const std::uint64_t gap = at % 3 == 0 ? 0 : at % 3 == 1 ? 1 :
				(std::uint64_t{1} << 24);
			const auto bias = cursor + gap - span.base;
			require(binder.bind_for_test(generation, library, bias));
			placed.push_back({bias, span});
			cursor += gap + (span.end - span.base);
		}
		const auto &built = binder.cross(generation, 0);
		const std::size_t held = std::min<std::size_t>(size,
			aot::CrossTable::capacity);
		require(built.count == held);
		require(built.indexed);
		for (std::uint64_t at = 1; at < built.count; ++at)
			require(built.entries[at - 1].low < built.entries[at].low);
		/* The instance a full table has no room for is left to the engine. */
		std::set<std::uint64_t> listed;
		for (std::uint64_t at = 0; at < built.count; ++at) {
			require(std::count_if(placed.begin(), placed.end(),
				[&](const Place &place) {
					return place.bias == built.entries[at].bias;
				}) == 1);
			listed.insert(built.entries[at].bias);
		}
		require(listed.size() == held);
		/* Rewritten code reads the verified page states: some instances are
		 * verified whole, some in part, some not at all. */
		aot::CrossTable table = built;
		for (std::uint64_t at = 0; at < table.count; ++at) {
			auto *const pages =
				const_cast<std::uint8_t *>(table.entries[at].pages);
			const auto count = aot::Binder::library_pages_for_test(
				table.entries[at].library);
			for (std::size_t page = 0; page < count; ++page)
				pages[page] = at % 3 == 0 ? 1 : at % 3 == 1 ?
					static_cast<std::uint8_t>(rng() & 1U) : 0;
		}
		std::vector<Range> ranges;
		for (std::uint64_t at = 0; at < table.count; ++at)
			ranges.push_back({table.entries[at].low, table.entries[at].high});
		auto asks = probes(rng, ranges, 30000);
		/* Words of each instance: aligned ones, which may have an entry, and
		 * the bytes between them. */
		for (std::uint64_t at = 0; at < table.count; ++at)
			for (int word = 0; word < 400; ++word)
				asks.push_back(table.entries[at].low +
					rng() % (table.entries[at].high - table.entries[at].low));
		std::size_t native = 0, none = 0;
		namespace diag = aot::diagnostics;
		diag::reset_stats();
		std::vector<aot::Target> got;
		for (const auto address : asks)
			got.push_back(table.lookup(&table, address));
		const auto after_find = diag::stats();
		diag::reset_stats();
		for (std::size_t at = 0; at < asks.size(); ++at) {
			const auto want = aot::lookup_by_scan(&table, asks[at]);
			if (want.native != got[at].native || want.entry != got[at].entry) {
				std::fprintf(stderr, "address %llx: scan %p/%p, table %p/%p\n",
					static_cast<unsigned long long>(asks[at]), want.native,
					static_cast<const void *>(want.entry), got[at].native,
					static_cast<const void *>(got[at].entry));
			}
			require(want.native == got[at].native);
			require(want.entry == got[at].entry);
			(want.native != nullptr ? native : none) += 1;
			/* A hit is in the entry the address is in. */
			if (want.native != nullptr)
				require(asks[at] >= want.entry->low &&
					asks[at] < want.entry->high &&
					want.entry == table.find_by_scan(asks[at]));
		}
		const auto after_scan = diag::stats();
		/* The counters of the lookups: the same hits and the same refusals. */
		require(after_find.cross_hits == after_scan.cross_hits);
		require(after_find.cross_misses == after_scan.cross_misses);
		require(after_find.cross_hits == native);
		require(after_find.cross_misses == none);
		hits += native;
		for (const auto address : asks)
			if (table.find_by_scan(address) == nullptr)
				++outside;
		refused += none;
		++tables;
		require(native > 0 && none > 0);
		/* The instance a full table has no room for is in no entry: its
		 * addresses are nobody's, and a lookup of them answers nothing. */
		if (size > held) {
			std::size_t left_out = 0;
			for (const auto &place : placed) {
				if (listed.count(place.bias) != 0)
					continue;
				++left_out;
				for (const auto address : {place.span.base + place.bias,
					     place.span.end + place.bias - 1}) {
					require(table.find(address) == nullptr);
					require(table.lookup(&table, address).native == nullptr);
				}
			}
			require(left_out == size - held);
		}
	}
	require(hits > 1000 && refused > 1000 && outside > 1000);
	std::printf("binder tables: %zu tables of 1 to 129 instances, %zu hits, "
		"%zu refusals, %zu addresses in no entry\n", tables, hits, refused,
		outside);
	return true;
}

#endif // UML_AOT_DIAGNOSTICS

} // namespace

int main(int argc, char **argv)
{
	if (argc != 2) {
		std::fprintf(stderr, "usage: %s <tools/aot directory>\n", argv[0]);
		return 2;
	}
	const bool ok = only_plain_integers_are_read() &&
		the_generator_states_the_offsets(argv[1]) &&
		disjoint_tables_equal_the_scan() && tangled_tables_equal_the_scan() &&
		neighbours_never_blur() && a_stale_hint_never_changes_an_answer()
#if UML_AOT_DIAGNOSTICS
		/* The binder's own tables, with the lookup's tail and the counters,
		 * need the diagnostics runtime's test hooks. */
		&& binder_tables_answer_like_the_scan()
#endif
		;
	if (!ok)
		return 1;
	std::printf("the cross-library lookup answers as the scan does\n");
	return 0;
}
