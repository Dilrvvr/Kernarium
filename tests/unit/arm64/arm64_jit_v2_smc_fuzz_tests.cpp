// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * A self-modifying-code fuzzer for the v2 backend's links. A ring of blocks
 * (each counts down x2, leaves for the program's end at zero, adds to x0 and
 * goes on by a direct, conditional, calling, register or returning branch)
 * is run by both JIT backends and the gadget engine, between mutations of its
 * words that are published as a guest's IC
 * IVAU publishes them: a different immediate, another terminator to another
 * block, a rewrite to the same word, a burst of changes on a page no block is
 * on (which no history of ranges can name). Each engine must reach the same
 * end PC, registers and retired count despite the changes to its cache.
 * One pass runs with tables of links and units so small
 * that the cache is recycled every few runs.
 */
#include "arm64_jit_gadget_reference.hpp"

#include <algorithm>
#include <chrono>
#include <memory>
#include <optional>

namespace {

using namespace v2_rows;

constexpr unsigned runs_per_mutation = 3;
constexpr std::size_t block_count = 32;
constexpr std::size_t leaf_count = 4;
constexpr std::size_t blocks_per_page = 8;
/* The pages of the blocks, the page of the leaves and the program's end, and
 * a page nothing is on. */
constexpr std::size_t block_pages = block_count / blocks_per_page + 1;
constexpr std::size_t leaf_page = block_pages;
constexpr std::size_t spare_page = leaf_page + 1;
constexpr std::size_t code_pages = spare_page + 1;

constexpr std::uint64_t leaf_at(std::size_t leaf) noexcept
{
	return leaf_page * page + 64 + 64 * leaf;
}
constexpr std::uint64_t end_at = leaf_page * page + 2048;

/* A block's first word. The last of a page's blocks begins eight bytes before
 * the page's end, so that its unit is made from two pages. */
constexpr std::uint64_t block_at(std::size_t block) noexcept
{
	const auto slot = block % blocks_per_page;
	const auto base = (block / blocks_per_page) * page;
	return slot == blocks_per_page - 1 ? base + page - 8
					   : base + 64 + slot * 512;
}

[[nodiscard]] constexpr std::uint32_t imm19(std::uint64_t from,
					    std::uint64_t to) noexcept
{
	return static_cast<std::uint32_t>(((to - from) >> 2U) & 0x7ffffU);
}
[[nodiscard]] constexpr std::uint32_t imm26(std::uint64_t from,
					    std::uint64_t to) noexcept
{
	return static_cast<std::uint32_t>(((to - from) >> 2U) & 0x03ff'ffffU);
}

constexpr std::uint32_t sub_x2_one = 0xd100'0442U;
constexpr std::uint32_t ret_x30 = 0xd65f'03c0U;
constexpr std::uint32_t br_x16 = 0xd61f'0200U;

[[nodiscard]] constexpr std::uint32_t cbz_x2(std::uint64_t from,
					     std::uint64_t to) noexcept
{
	return 0xb400'0002U | (imm19(from, to) << 5U);
}
[[nodiscard]] constexpr std::uint32_t add_x0(unsigned k) noexcept
{
	return 0x9100'0000U | ((k & 0xfffU) << 10U);
}
[[nodiscard]] constexpr std::uint32_t sub_x0(unsigned k) noexcept
{
	return 0xd100'0000U | ((k & 0xfffU) << 10U);
}
[[nodiscard]] constexpr std::uint32_t b(std::uint64_t from, std::uint64_t to) noexcept
{
	return 0x1400'0000U | imm26(from, to);
}
[[nodiscard]] constexpr std::uint32_t bl(std::uint64_t from, std::uint64_t to) noexcept
{
	return 0x9400'0000U | imm26(from, to);
}
[[nodiscard]] constexpr std::uint32_t cbnz_x0(std::uint64_t from,
					      std::uint64_t to) noexcept
{
	return 0xb500'0000U | (imm19(from, to) << 5U);
}
[[nodiscard]] constexpr std::uint32_t tbnz_x0(unsigned bit, std::uint64_t from,
					      std::uint64_t to) noexcept
{
	return 0x3700'0000U | (bit << 19U) |
	       ((static_cast<std::uint32_t>((to - from) >> 2U) & 0x3fffU) << 5U);
}
[[nodiscard]] constexpr std::uint32_t adr_x16(std::uint64_t from,
					      std::uint64_t to) noexcept
{
	const auto offset = static_cast<std::uint32_t>(to - from) & 0x1f'ffffU;
	return 0x1000'0010U | ((offset & 3U) << 29U) | ((offset >> 2U) << 5U);
}

struct Rng final {
	std::uint64_t state;
	[[nodiscard]] std::uint64_t next() noexcept
	{
		state ^= state << 13U;
		state ^= state >> 7U;
		state ^= state << 17U;
		return state;
	}
	[[nodiscard]] std::size_t below(std::size_t limit) noexcept
	{
		return static_cast<std::size_t>(next() % limit);
	}
};

struct Write final {
	std::uint64_t address;
	std::uint32_t word;
};

/* The most words one node of the generated graph holds. */
constexpr std::size_t node_capacity = 8;

/* The words of a block from its first: the count-down, the exit at zero, the
 * add, and a terminator of one of five kinds. */
struct BlockWords final {
	std::array<std::uint32_t, node_capacity> words{};
	std::size_t count{};
};

[[nodiscard]] BlockWords make_block(std::size_t block, unsigned kind,
				    std::size_t target, std::size_t other,
				    std::size_t leaf, unsigned k, bool negative,
				    unsigned bit)
{
	const auto at = block_at(block);
	BlockWords out;
	auto put = [&](std::uint32_t word) { out.words[out.count++] = word; };
	put(sub_x2_one);
	put(cbz_x2(at + 4, end_at));
	put(negative ? sub_x0(k) : add_x0(k));
	const auto pc = [&] { return at + 4 * out.count; };
	switch (kind) {
	case 0: /* b target */
		put(b(pc(), block_at(target)));
		break;
	case 1: /* cbnz x0, target; b other */
		put(cbnz_x0(pc(), block_at(target)));
		put(b(pc(), block_at(other)));
		break;
	case 2: /* bl leaf; b other (the return goes here) */
		put(bl(pc(), leaf_at(leaf)));
		put(b(pc(), block_at(other)));
		break;
	case 3: /* adr x16, target; br x16 */
		put(adr_x16(pc(), block_at(target)));
		put(br_x16);
		break;
	default: /* tbnz x0, #bit, target; b other */
		put(tbnz_x0(bit, pc(), block_at(target)));
		put(b(pc(), block_at(other)));
		break;
	}
	return out;
}

struct Mutation final {
	std::vector<Write> writes;
	/* The addresses a guest's IC IVAU names after the writes. */
	std::vector<std::uint64_t> publish;
	unsigned burst{};
	unsigned iterations{};
	std::uint64_t x0{};
};

[[nodiscard]] BlockWords random_block(Rng &rng, std::size_t block)
{
	return make_block(block, static_cast<unsigned>(rng.below(5)),
			  rng.below(block_count), rng.below(block_count),
			  rng.below(leaf_count),
			  static_cast<unsigned>(1 + rng.below(200)),
			  rng.below(4) == 0, static_cast<unsigned>(rng.below(16)));
}

void put_block(Mutation &mutation, std::size_t block, const BlockWords &words)
{
	for (std::size_t index = 0; index < words.count; ++index)
		mutation.writes.push_back(
			{block_at(block) + 4 * index, words.words[index]});
}

[[nodiscard]] std::vector<Write> initial_image(Rng &rng)
{
	Mutation mutation;
	for (std::size_t block = 0; block < block_count; ++block)
		put_block(mutation, block, random_block(rng, block));
	for (std::size_t leaf = 0; leaf < leaf_count; ++leaf) {
		mutation.writes.push_back(
			{leaf_at(leaf), add_x0(static_cast<unsigned>(3 + leaf))});
		mutation.writes.push_back({leaf_at(leaf) + 4, ret_x30});
	}
	mutation.writes.push_back({end_at, svc});
	return mutation.writes;
}

[[nodiscard]] Mutation random_mutation(Rng &rng)
{
	Mutation mutation;
	mutation.iterations = static_cast<unsigned>(8 + rng.below(56));
	mutation.x0 = rng.next();
	const auto changes = 1 + rng.below(3);
	for (std::size_t change = 0; change < changes; ++change) {
		const auto block = rng.below(block_count);
		switch (rng.below(8)) {
		case 0:
		case 1:
		case 2: /* another terminator, to another block */
			put_block(mutation, block, random_block(rng, block));
			break;
		case 3: /* another add */
			mutation.writes.push_back(
				{block_at(block) + 8,
				 rng.below(2) == 0
					 ? add_x0(static_cast<unsigned>(1 + rng.below(200)))
					 : sub_x0(static_cast<unsigned>(1 + rng.below(200)))});
			break;
		case 4: { /* a leaf: another add, or an indirect return */
			const auto leaf = rng.below(leaf_count);
			mutation.writes.push_back(
				{leaf_at(leaf),
				 add_x0(static_cast<unsigned>(1 + rng.below(100)))});
			mutation.writes.push_back(
				{leaf_at(leaf) + 4,
				 rng.below(2) == 0 ? ret_x30 : 0xd61f'03c0U});
			break;
		}
		case 5: /* a word of the page that no block holds */
			mutation.writes.push_back(
				{(block / blocks_per_page) * page + 3000,
				 static_cast<std::uint32_t>(rng.next())});
			break;
		case 6: /* a word that is the second page of a block's unit */
			put_block(mutation, block, random_block(rng, block));
			mutation.publish.push_back(block_at(block) + 12);
			break;
		default: /* a block's add and its exit test together */
			mutation.writes.push_back(
				{block_at(block) + 4, cbz_x2(block_at(block) + 4, end_at)});
			mutation.writes.push_back(
				{block_at(block) + 8,
				 add_x0(static_cast<unsigned>(1 + rng.below(50)))});
			break;
		}
	}
	for (const auto &write : mutation.writes)
		mutation.publish.push_back(write.address);
	/* Now and then more changes than any history of ranges holds, on a page
	 * no block is on. */
	if (rng.below(40) == 0)
		mutation.burst = 40;
	return mutation;
}

struct Outcome final {
	Event event{};
	std::size_t executed{};
	std::uint64_t x0{};
	std::uint64_t x2{};
	std::uint64_t pc{};
};

struct Totals final {
	std::uint64_t mutations{};
	std::uint64_t runs{};
	std::uint64_t retired{};
	std::uint64_t dispatches{};
	/* The most instructions one warm run_block that entered a v2 unit
	 * retired (see play()). */
	std::uint64_t widest_dispatch{};
	/* How many such blocks were measured, and how many retired more than a
	 * node holds. */
	std::uint64_t warm_blocks{};
	std::uint64_t wide_blocks{};
	V2Counts v2;
};

void add(V2Counts &sum, const V2Counts &counts)
{
	sum.units += counts.units;
	sum.guest_instructions += counts.guest_instructions;
	sum.dispatches += counts.dispatches;
	sum.links += counts.links;
	sum.link_refusals += counts.link_refusals;
	sum.link_site_exits += counts.link_site_exits;
	sum.indirect_misses += counts.indirect_misses;
	sum.indirect_trains += counts.indirect_trains;
	sum.edge_pool_resets += counts.edge_pool_resets;
	sum.unit_pool_resets += counts.unit_pool_resets;
	sum.ranged_passes += counts.ranged_passes;
	sum.units_retired += counts.units_retired;
	sum.link_wipes += counts.link_wipes;
	sum.retired_lookups += counts.retired_lookups;
	sum.indirect_clears += counts.indirect_clears;
	sum.superblock_units += counts.superblock_units;
	sum.superblock_entries += counts.superblock_entries;
	sum.retired += counts.retired;
	sum.superblock_retired += counts.superblock_retired;
}

/* One run_block of a warm pass, from the pass's own start: the program is
 * compiled and, on a pass that went through its links, linked. A dispatch
 * that enters a v2 unit retires one node's words, or more when it takes the
 * links (a backend that hands part of the graph to legacy, or takes no link,
 * is no wider than a node). Only a block that moved the v2 entry counter is
 * measured, and the program has no memory access, so the block changes
 * nothing the next run sees. */
void measure_warm_block(JitExecutor &executor, const Machine &machine,
			const Mutation &mutation, unsigned pass, Totals &totals)
{
	auto cpu = arm64::CpuState{};
	cpu.pc = code_base + block_at(0);
	cpu.registers[0] = mutation.x0 + pass;
	cpu.registers[2] = mutation.iterations + 7 * pass;
	const auto block = run(executor, machine, cpu, 1);
	if (block.v2_counts.dispatches == 0)
		return;
	const auto width = block.executed / block.v2_counts.dispatches;
	totals.widest_dispatch = std::max<std::uint64_t>(totals.widest_dispatch, width);
	++totals.warm_blocks;
	totals.wide_blocks += width > node_capacity;
}

/* The whole script on one backend: the outcome after each mutation. */
[[nodiscard]] std::vector<Outcome> play(bool compiled,
					const std::vector<Write> &image,
					const std::vector<Mutation> &script,
					JitExecutorDiagnosticsOptions options,
					Totals *totals)
{
	std::vector<std::uint32_t> words(page * code_pages / 4, 0);
	for (const auto &write : image)
		words[static_cast<std::size_t>(write.address / 4)] = write.word;
	Machine machine{next_generation++, words, data_pages, true, code_pages};
	std::optional<JitExecutor> executor;
	std::unique_ptr<uml::cpu::CpuEngine> gadgets;
	StaticGuestMemory gadget_memory;
	if (compiled)
		executor.emplace(JitExecutorOptions{}, options);
	else {
		gadgets = uml::cpu::make_cpu_engine(uml::cpu::EngineKind::gadgets);
		require(gadgets != nullptr);
	}
	std::vector<Outcome> outcomes;
	outcomes.reserve(script.size() * runs_per_mutation);
	for (const auto &mutation : script) {
		for (const auto &write : mutation.writes) {
			void *destination = nullptr;
			require(darwin_uml_static_vm_translate(
					machine.generation(), code_base + write.address,
					DARWIN_UML_STATIC_WRITE, &destination) ==
				DARWIN_UML_STATIC_TRANSLATED);
			std::memcpy(destination, &write.word, sizeof(write.word));
		}
		for (const auto address : mutation.publish)
			darwin_uml_static_vm_invalidate_code(code_base + address);
		for (unsigned change = 0; change < mutation.burst; ++change)
			darwin_uml_static_vm_invalidate_code(code_base +
							     spare_page * page);
		if (totals != nullptr)
			++totals->mutations;
		/* The first run after a mutation links what it passes through; the
		 * runs after it go through the links. */
		for (unsigned pass = 0; pass < runs_per_mutation; ++pass) {
			auto cpu = arm64::CpuState{};
			cpu.pc = code_base + block_at(0);
			cpu.registers[0] = mutation.x0 + pass;
			cpu.registers[2] = mutation.iterations + 7 * pass;
			if (gadgets) {
				const auto result = run_gadget_reference(*gadgets, gadget_memory, machine, cpu);
				if (result.reason != uml::cpu::ExitReason::system_call)
					std::fprintf(stderr, "gadget run %zu: reason=%u PC=%#llx "
						     "retired=%zu x0=%#llx x2=%llu fault=%#llx\n",
						     outcomes.size(), static_cast<unsigned>(result.reason),
						     static_cast<unsigned long long>(cpu.pc),
						     result.retired_instructions,
						     static_cast<unsigned long long>(cpu.registers[0]),
						     static_cast<unsigned long long>(cpu.registers[2]),
						     static_cast<unsigned long long>(result.fault.address));
				require(result.reason == uml::cpu::ExitReason::system_call,
					"the gadget SMC reference did not reach the system call");
				outcomes.push_back({Event::system_call, result.retired_instructions,
						    cpu.registers[0], cpu.registers[2], cpu.pc});
				continue;
			}
			const auto result = run(*executor, machine, cpu, 100000);
			outcomes.push_back({result.event, result.executed,
					    cpu.registers[0], cpu.registers[2], cpu.pc});
			if (totals != nullptr) {
				++totals->runs;
				totals->retired += result.executed;
				add(totals->v2, result.v2_counts);
			}
			if (totals != nullptr)
				measure_warm_block(*executor, machine, mutation, pass,
						   *totals);
		}
	}
	return outcomes;
}

void fuzz(const char *name, std::size_t mutations, std::uint64_t seed,
	  JitExecutorDiagnosticsOptions options, bool recycles)
{
	Rng rng{seed};
	const auto image = initial_image(rng);
	std::vector<Mutation> script;
	script.reserve(mutations);
	for (std::size_t index = 0; index < mutations; ++index)
		script.push_back(random_mutation(rng));
	Totals v2_totals;
	const auto v2 = play(true, image, script, options, &v2_totals);
	const auto gadgets = play(false, image, script, {}, nullptr);
	require(v2.size() == script.size() * runs_per_mutation &&
		gadgets.size() == v2.size());
	for (std::size_t index = 0; index < v2.size(); ++index) {
		require(v2[index].event == Event::system_call);
		require(gadgets[index].event == v2[index].event);
		require(gadgets[index].executed == v2[index].executed,
			"the gadget SMC reference retired a different count");
		require(gadgets[index].x0 == v2[index].x0,
			"the gadget SMC reference read a different rewritten program");
		require(gadgets[index].x2 == v2[index].x2);
		require(gadgets[index].pc == v2[index].pc);
	}
	const auto &c = v2_totals.v2;
	std::printf("v2 smc fuzzer %s: mutations=%llu runs=%llu retired=%llu "
		    "dispatches=%llu units-compiled=%llu links-made=%llu "
		    "link-site-exits=%llu links-refused=%llu "
		    "indirect-misses=%llu indirect-trains=%llu "
		    "indirect-entries-cleared=%llu ranged-passes=%llu "
		    "units-retired=%llu retired-lookups=%llu link-wipes=%llu "
		    "edge-pool-resets=%llu unit-pool-resets=%llu "
		    "superblock-units=%llu superblock-entries=%llu "
		    "superblock-retired=%llu\n",
		    name, static_cast<unsigned long long>(v2_totals.mutations),
		    static_cast<unsigned long long>(v2_totals.runs),
		    static_cast<unsigned long long>(v2_totals.retired),
		    static_cast<unsigned long long>(c.dispatches),
		    static_cast<unsigned long long>(c.units),
		    static_cast<unsigned long long>(c.links),
		    static_cast<unsigned long long>(c.link_site_exits),
		    static_cast<unsigned long long>(c.link_refusals),
		    static_cast<unsigned long long>(c.indirect_misses),
		    static_cast<unsigned long long>(c.indirect_trains),
		    static_cast<unsigned long long>(c.indirect_clears),
		    static_cast<unsigned long long>(c.ranged_passes),
		    static_cast<unsigned long long>(c.units_retired),
		    static_cast<unsigned long long>(c.retired_lookups),
		    static_cast<unsigned long long>(c.link_wipes),
		    static_cast<unsigned long long>(c.edge_pool_resets),
		    static_cast<unsigned long long>(c.unit_pool_resets),
		    static_cast<unsigned long long>(c.superblock_units),
		    static_cast<unsigned long long>(c.superblock_entries),
		    static_cast<unsigned long long>(c.superblock_retired));
	/* Every node holds a conditional branch that does not end it (the
	 * count-down's exit), so the fuzzer's units are superblocks: the links
	 * it fuzzes are the ones between them. */
	require(c.superblock_units > 0 && c.superblock_entries > 0);
	/* The fuzzer is a fuzzer of the links: they were made, trained, retired
	 * and wiped in the run, and the legacy backend ran none of it. */
	require(c.links > 0 && c.indirect_trains > 0 && c.units_retired > 0 &&
		c.link_wipes > 0 && c.indirect_clears > 0 &&
		c.retired_lookups > 0);
	/* And the links were taken: a dispatch of a unit is at most one node's
	 * words, so a run that retires more per dispatch than a node holds went
	 * through the links (a patch that branched to the next word, or an
	 * indirect hit that fell through to the miss, would make the same
	 * counts of links and trains and retire no more than a node). */
	std::printf("v2 smc fuzzer %s: widest dispatch %llu instructions, a node "
		    "holds %zu words; %llu of %llu warm blocks are wider\n",
		    name, static_cast<unsigned long long>(v2_totals.widest_dispatch),
		    node_capacity,
		    static_cast<unsigned long long>(v2_totals.wide_blocks),
		    static_cast<unsigned long long>(v2_totals.warm_blocks));
	require(v2_totals.widest_dispatch > node_capacity);
	/* With tables that are not recycled every few runs, a warm block goes
	 * through the links nearly always: a backend that hands a share of the
	 * graph to legacy has a widest block (a loop between the units it keeps)
	 * and few wide ones. */
	require(recycles ||
		v2_totals.wide_blocks * 10 >= v2_totals.warm_blocks * 9);
	require(!recycles || (c.edge_pool_resets > 0 && c.unit_pool_resets > 0));
}

void ten_thousand_mutations_match_the_gadget_reference()
{
	fuzz("default-tables", 10000, 0x9e37'79b9'7f4a'7c15ULL, {}, false);
}

/* Tables of 48 units and 12 links: the cache is recycled every few runs, in
 * the middle of the mutations. */
void mutations_under_tables_that_recycle_the_cache_every_few_runs()
{
	fuzz("small-tables", 2500, 0x2545'f491'4f6c'dd1dULL,
	     {.v2_unit_capacity = 48, .v2_edge_capacity = 12}, true);
}

} // namespace

int main(int argc, char **argv)
{
	const uml::testing::RuntimeTestRoute runtime_route;
	require(arm64::set_jit_cache_budget(256U * 1024U * 1024U, 2));
	require(jit_available() == 1);
	if (argc > 1)
		only_row = argv[1];
	std::signal(SIGABRT, &report_row);
	ROW(ten_thousand_mutations_match_the_gadget_reference);
	ROW(mutations_under_tables_that_recycle_the_cache_every_few_runs);
	if (rows_run == 0) {
		std::fprintf(stderr, "no row matches \"%s\"\n", only_row);
		return 1;
	}
	return 0;
}
