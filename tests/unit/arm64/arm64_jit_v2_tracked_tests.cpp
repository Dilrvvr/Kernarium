// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The tracked v2 unit: a unit built to record, for each store it makes, the
 * host range written, at the index of the store's instruction, in the array
 * the context names (UML_V2_CTX_STORES). Each row runs a unit through the
 * trampoline on a TLB that maps two guest pages, and compares the records
 * with the bytes the program wrote.
 */
#include "arm64_exclusive_retry.hpp"
#include "jit_test_support.hpp"
#include "cpu/arm64/jit/jit_runtime_contract.hpp"
#include "cpu/arm64/jit/v2/v2_compiler.hpp"
#include "cpu/arm64/jit/v2/v2_exclusive.hpp"
#include "cpu/arm64/jit/v2/v2_memory.hpp"
#include "cpu/arm64/jit/v2/v2_runtime.hpp"
#include "cpu/arm64/jit/v2/v2_unit.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <thread>
#include <vector>

using namespace uml::emulator::tests;

namespace {

namespace arm64 = uml::cpu::arm64;
namespace v2 = uml::cpu::arm64::jit::v2;
using arm64::CpuState;
using uml::cpu::arm64::JitStoreRange;
using uml::cpu::arm64::jit::detail::ExecutableArena;
using Event = uml::cpu::EngineEvent;

constexpr std::uint64_t unit_pc = 0x4f00'0000;
/* The two guest pages the TLB maps, and where they are. */
constexpr std::uint64_t guest_base = 0x6000'0000ULL;
constexpr std::uint64_t page = 4096;

struct Outcome final {
	Event event{};
	std::size_t retired{};
	/* The unit's words. */
	std::size_t words{};
};

class Fixture final {
public:
	Fixture()
		: arena{1024 * 1024}, tlb{std::make_unique<uml::memory::Tlb>()},
		  memory(2 * page + page)
	{
		require(arena.valid());
		v2::use_slabs(arena);
		/* A page-aligned window of the vector for the two pages. */
		auto address = reinterpret_cast<std::uintptr_t>(memory.data());
		address = (address + page - 1U) & ~(page - 1U);
		host = reinterpret_cast<std::uint8_t *>(address);
		for (std::uint64_t index = 0; index < 2; ++index) {
			const auto key = (guest_base >> 12U) + index;
			auto &entry = tlb->entries[key & (uml::memory::tlb_entry_count - 1U)];
			const auto delta = reinterpret_cast<std::uintptr_t>(host) -
					   static_cast<std::uintptr_t>(guest_base);
			entry.read_page = key;
			entry.read_data_minus_address = delta;
			entry.write_page = key;
			entry.write_data_minus_address = delta;
		}
		reset();
	}

	/* A fresh page pair and empty records. */
	void reset()
	{
		for (std::uint64_t index = 0; index < 2 * page; ++index)
			host[index] = static_cast<std::uint8_t>(index * 7U + 3U);
		stores.fill({});
		context.tracked_stores = stores.data();
	}

	[[nodiscard]] std::uint64_t host_of(std::uint64_t guest) const noexcept
	{
		return reinterpret_cast<std::uint64_t>(host) + (guest - guest_base);
	}

	Outcome run(const std::vector<std::uint32_t> &words, CpuState &cpu,
		    v2::UnitMode mode = v2::UnitMode::tracked,
		    std::int64_t budget = v2::dispatch_budget)
	{
		const auto length =
			v2::unit_length(words, mode == v2::UnitMode::tracked);
		require(length != 0);
		v2::UnitBuilder unit{unit_pc, length, false, mode};
		v2::lower_unit(unit, std::span{words}.first(length));
		require(unit.ok());
		const auto installed = v2::install(arena, unit, 0);
		require(installed.status == v2::InstallStatus::installed);
		context.flags = (unit.uses_vectors() ? UML_V2_FLAG_VECTORS : 0) |
				(unit.uses_fp_environment() ? UML_V2_FLAG_NATIVE_FP : 0);
		context.indirect_miss = 0;
		const auto result = uml_arm64_jit_v2_enter(
			&cpu, tlb.get(), installed.code, budget, budget, &context);
		const auto [event, retired] = arm64::unpack_jit_result(result);
		return {event, retired, unit.words().size()};
	}

	ExecutableArena arena;
	std::unique_ptr<uml::memory::Tlb> tlb;
	std::vector<std::uint8_t> memory;
	std::uint8_t *host{};
	std::array<JitStoreRange, 64> stores{};
	v2::RuntimeContext context;
};

[[nodiscard]] CpuState state()
{
	CpuState cpu{};
	for (unsigned index = 0; index < 31; ++index)
		cpu.registers[index] = 0x1000U + index;
	cpu.sp = guest_base + 0x800;
	cpu.pc = unit_pc;
	return cpu;
}

/* What instruction `index` recorded: the host address of `guest` and
 * `bytes`. */
void require_record(const Fixture &fixture, std::size_t index,
		    std::uint64_t guest, std::uint64_t bytes)
{
	require(fixture.stores[index].address == fixture.host_of(guest));
	require(fixture.stores[index].size == bytes);
}

void require_no_record(const Fixture &fixture, std::size_t index)
{
	require(fixture.stores[index].address == 0 && fixture.stores[index].size == 0,
		"an instruction that wrote nothing left a store record");
}

/* Every form of store records the host range it wrote, at its instruction's
 * index, and a load records nothing. */
void a_tracked_unit_records_the_range_of_each_store()
{
	Fixture fixture;
	struct Case {
		const char *what;
		std::uint32_t word;
		/* The guest address and the bytes of the store. */
		std::uint64_t offset;
		std::uint64_t bytes;
	};
	/* x1 = the first page + 0x100, x2 = 0x10, x3 and x4 data. */
	const std::array cases{
		Case{"str x3, [x1]", 0xf900'0023U, 0x100, 8},
		Case{"strb w3, [x1, #8]", 0x3900'2023U, 0x108, 1},
		Case{"strh w3, [x1, #10]", 0x7900'1423U, 0x10a, 2},
		Case{"str w3, [x1, #12]", 0xb900'0c23U, 0x10c, 4},
		Case{"stur x3, [x1, #17]", 0xf801'1023U, 0x111, 8},
		Case{"stp x3, x4, [x1, #32]", 0xa902'1023U, 0x120, 16},
		Case{"stp w3, w4, [x1, #8]", 0x2901'1023U, 0x108, 8},
		Case{"stnp x3, x4, [x1, #64]", 0xa804'1023U, 0x140, 16},
		Case{"str x3, [x1, x2, lsl #3]", 0xf822'7823U, 0x180, 8},
		Case{"str q0, [x1]", 0x3d80'0020U, 0x100, 16},
		Case{"str d1, [x1, #16]", 0xfd00'0821U, 0x110, 8},
		Case{"stp q0, q1, [x1, #32]", 0xad01'0420U, 0x120, 32},
		Case{"st1 {v0.16b}, [x1]", 0x4c00'7020U, 0x100, 16},
		Case{"st1 {v0.4s, v1.4s}, [x1]", 0x4c00'a820U, 0x100, 32},
		Case{"st1 {v0.16b}, [x1], #16", 0x4c9f'7020U, 0x100, 16},
		Case{"stlr x3, [x1]", 0xc89f'fc23U, 0x100, 8},
		Case{"stlur x3, [x1, #8]", 0xd900'8023U, 0x108, 8},
		Case{"swp x3, x4, [x1]", 0xf823'8024U, 0x100, 8},
		Case{"ldadd x3, x4, [x1]", 0xf823'0024U, 0x100, 8},
		Case{"cas x3, x4, [x1]", 0xc8a3'7c24U, 0x100, 8},
		Case{"dc zva, x1", 0xd50b'7421U, 0x100, 64},
	};
	for (const auto &c : cases) {
		/* The instruction after a load (ldr x5, [x1]) records nothing, and
		 * the store is the second: the record is at its own index. */
		const std::vector<std::uint32_t> words{0xf940'0025U, c.word, 0xf940'0026U};
		/* A form the host's features leave to the legacy backend. */
		if (!v2::decode_memory(c.word))
			continue;
		fixture.reset();
		auto cpu = state();
		cpu.registers[1] = guest_base + 0x100;
		cpu.registers[2] = 0x10;
		const auto outcome = fixture.run(words, cpu);
		require(outcome.event == Event::continued);
		require(outcome.retired == 3);
		require_no_record(fixture, 0);
		require_no_record(fixture, 2);
		require_record(fixture, 1, guest_base + c.offset, c.bytes);
	}
}

/* A load records nothing: ordered, pair, vector and structure loads, and
 * loads that write back. */
void a_load_records_nothing()
{
	Fixture fixture;
	const std::vector<std::uint32_t> words{
		0xc8df'fc25U,	// ldar x5, [x1]
		0xa942'2027U,	// ldp x7, x8, [x1, #32]
		0xf841'0c29U,	// ldr x9, [x1, #16]!
		0x3dc0'0020U,	// ldr q0, [x1]
		0x4c40'7020U,	// ld1 {v0.16b}, [x1]
		0x4cdf'7020U,	// ld1 {v0.16b}, [x1], #16
		0xf840'1026U,	// ldur x6, [x1, #1]
		0xf8a3'0024U,	// ldadda x3, x4, [x1] (the atomic stores)
	};
	auto cpu = state();
	cpu.registers[1] = guest_base + 0x100;
	const auto outcome = fixture.run(words, cpu);
	require(outcome.event == Event::continued && outcome.retired == words.size());
	for (std::size_t index = 0; index + 1 < words.size(); ++index)
		require_no_record(fixture, index);
	if (v2::decode_memory(words.back()))
		require_record(fixture, words.size() - 1, guest_base + 0x120, 8);
}

/* Four adjacent stores through one base are one probe in an ordinary unit; in
 * a tracked one each has its own record. */
void adjacent_stores_record_one_range_each()
{
	Fixture fixture;
	const std::vector<std::uint32_t> words{
		0xf900'0023U,	// str x3, [x1]
		0xf900'0424U,	// str x4, [x1, #8]
		0xf900'0825U,	// str x5, [x1, #16]
		0xf900'0c26U,	// str x6, [x1, #24]
		0xa901'9c27U,	// stp x7, x7, [x1, #24]
	};
	auto cpu = state();
	cpu.registers[1] = guest_base + 0x200;
	const auto tracked = fixture.run(words, cpu);
	require(tracked.event == Event::continued && tracked.retired == 5);
	for (std::size_t index = 0; index < 4; ++index)
		require_record(fixture, index, guest_base + 0x200 + 8 * index, 8);
	require_record(fixture, 4, guest_base + 0x218, 16);
	/* The unit that is not tracked has the run's shared probe, and so is
	 * shorter than the tracked one. */
	fixture.reset();
	cpu = state();
	cpu.registers[1] = guest_base + 0x200;
	const auto plain = fixture.run(words, cpu, v2::UnitMode::linked);
	require(plain.retired == 5 && plain.words < tracked.words);
	for (std::size_t index = 0; index < 5; ++index)
		require_no_record(fixture, index);
}

/* A store that writes back records the address it stored at, not the base's
 * new value: a base that lives in the frame (x24) and the stack pointer. */
void a_store_that_writes_back_records_the_address_it_stored_at()
{
	Fixture fixture;
	auto cpu = state();
	cpu.registers[24] = guest_base + 0x300;
	cpu.registers[1] = guest_base + 0x400;
	cpu.registers[2] = 0x20;
	const std::vector<std::uint32_t> words{
		0xf800'8f03U,	// str x3, [x24, #8]!
		0xf81f'8424U,	// str x4, [x1], #-8
		0xf81f'8c25U,	// str x5, [x1, #-8]!
		0xa9bf'7bfdU,	// stp x29, x30, [sp, #-16]!
		0xf802'0703U,	// str x3, [x24], #32
		0x3c81'0c20U,	// str q0, [x1, #16]!
	};
	const auto outcome = fixture.run(words, cpu);
	require(outcome.event == Event::continued && outcome.retired == 6);
	require_record(fixture, 0, guest_base + 0x308, 8);
	require(cpu.registers[24] == guest_base + 0x308 + 32);
	require_record(fixture, 1, guest_base + 0x400, 8);
	require_record(fixture, 2, guest_base + 0x3f0, 8);
	require_record(fixture, 3, guest_base + 0x800 - 16, 16);
	require(cpu.sp == guest_base + 0x800 - 16);
	require_record(fixture, 4, guest_base + 0x308, 8);
	require_record(fixture, 5, guest_base + 0x400, 16);
	require(cpu.registers[1] == guest_base + 0x400);
}

/* The biggest unit: 64 stores, the last at the last index. */
void a_unit_of_sixty_four_stores_records_each_at_its_index()
{
	Fixture fixture;
	std::vector<std::uint32_t> words;
	for (std::uint32_t index = 0; index < 64; ++index)
		words.push_back(0xf900'0023U | (index << 10U));	// str x3, [x1, #8 * index]
	auto cpu = state();
	cpu.registers[1] = guest_base + 0x40;
	const auto outcome = fixture.run(words, cpu);
	require(outcome.event == Event::continued && outcome.retired == 64);
	for (std::size_t index = 0; index < 64; ++index)
		require_record(fixture, index, guest_base + 0x40 + 8 * index, 8);
	/* Every one wrote its register. */
	std::uint64_t seen = 0;
	std::memcpy(&seen, fixture.host + 0x40 + 8 * 63, sizeof(seen));
	require(seen == cpu.registers[3]);
}

/* The biggest unit with DC ZVA as its last instruction: the block it zeroes
 * is recorded at the last index, aligned down from the address it names, and
 * the 63 stores before it keep theirs. */
void a_zero_block_as_the_sixty_fourth_instruction_records_its_aligned_block()
{
	Fixture fixture;
	std::vector<std::uint32_t> words;
	for (std::uint32_t index = 0; index < 63; ++index)
		words.push_back(0xf900'0023U | (index << 10U));	// str x3, [x1, #8 * index]
	words.push_back(0xd50b'7422U);				// dc zva, x2
	auto cpu = state();
	cpu.registers[1] = guest_base + 0x40;
	/* In the middle of a block of 64 bytes. */
	cpu.registers[2] = guest_base + page + 0x2a8;
	require(v2::unit_length(words, true) == 64);
	const auto outcome = fixture.run(words, cpu);
	require(outcome.event == Event::continued && outcome.retired == 64);
	for (std::size_t index = 0; index < 63; ++index)
		require_record(fixture, index, guest_base + 0x40 + 8 * index, 8);
	require_record(fixture, 63, guest_base + page + 0x280, 64);
	for (std::size_t offset = 0; offset < 64; ++offset)
		require(fixture.host[page + 0x280 + offset] == 0);
	/* Its neighbours are as they were. */
	require(fixture.host[page + 0x27f] ==
		static_cast<std::uint8_t>((page + 0x27fU) * 7U + 3U));
	require(fixture.host[page + 0x2c0] ==
		static_cast<std::uint8_t>((page + 0x2c0U) * 7U + 3U));
}

/* A store after the exit the unit left by is not made, and records nothing:
 * the unit leaves at a taken branch with the records of what it ran. */
void a_store_that_is_not_made_records_nothing()
{
	Fixture fixture;
	auto cpu = state();
	cpu.registers[1] = guest_base + 0x100;
	const std::vector<std::uint32_t> words{
		0xf900'0023U,	// str x3, [x1]
		0xb400'011fU,	// cbz xzr, +0x20
		0xf900'0825U,	// str x5, [x1, #16]
		0xf900'0c26U,	// str x6, [x1, #24]
	};
	const auto outcome = fixture.run(words, cpu);
	require(outcome.event == Event::continued && outcome.retired == 2);
	require(cpu.pc == unit_pc + 4 + 0x20);
	require_record(fixture, 0, guest_base + 0x100, 8);
	require_no_record(fixture, 1);
	require_no_record(fixture, 2);
	require_no_record(fixture, 3);
	/* The same unit with the branch not taken stores the rest. */
	fixture.reset();
	cpu = state();
	cpu.registers[1] = guest_base + 0x100;
	cpu.registers[9] = 5;
	auto not_taken = words;
	not_taken[1] = 0xb400'0109U;	// cbz x9, +0x20
	const auto all = fixture.run(not_taken, cpu);
	require(all.event == Event::continued && all.retired == 4);
	require_record(fixture, 2, guest_base + 0x110, 8);
	require_record(fixture, 3, guest_base + 0x118, 8);
	require_no_record(fixture, 1);
}

/* A tracked unit is entered by a dispatch that holds the store bit, where an
 * ordinary unit with a store leaves at its entry. */
void a_tracked_unit_ignores_the_store_bit_of_the_budget()
{
	Fixture fixture;
	const std::vector<std::uint32_t> words{0xf900'0023U, 0x9100'0400U};
	for (const auto budget : {v2::dispatch_budget, v2::tracked_dispatch_budget}) {
		fixture.reset();
		auto cpu = state();
		cpu.registers[1] = guest_base + 0x100;
		const auto outcome =
			fixture.run(words, cpu, v2::UnitMode::tracked, budget);
		require(outcome.event == Event::continued && outcome.retired == 2);
		require_record(fixture, 0, guest_base + 0x100, 8);
	}
	/* An ordinary one leaves at its entry for the budget. */
	fixture.reset();
	auto cpu = state();
	cpu.registers[1] = guest_base + 0x100;
	const auto ordinary = fixture.run(words, cpu, v2::UnitMode::linked,
					  v2::tracked_dispatch_budget);
	require(ordinary.retired == 0);
	require_no_record(fixture, 0);
}

/* One fused load- and store-exclusive: a run of each size and order, and with
 * the status in a frame register. */
struct ExclusiveCase {
	const char *what;
	std::vector<std::uint32_t> words;
	unsigned status;
	std::uint64_t bytes;
	/* The register the load fills, the second one of a pair (0 for none),
	 * and what the program adds to the first before it stores. */
	unsigned loaded;
	unsigned second;
	std::uint64_t added;
};

[[nodiscard]] const std::array<ExclusiveCase, 5> &exclusive_cases()
{
	static const std::array cases{
		ExclusiveCase{"ldxr, add, stxr", {0xc85f'7c25U, 0x9100'04a5U, 0xc806'7c25U}, 6, 8, 5, 0, 1},
		ExclusiveCase{"ldxr, stxr of a word", {0x885f'7c25U, 0x9100'04a5U, 0x8806'7c25U}, 6, 4, 5, 0, 1},
		ExclusiveCase{"ldaxr, stlxr", {0xc85f'fc25U, 0x9100'04a5U, 0xc806'fc25U}, 6, 8, 5, 0, 1},
		ExclusiveCase{"ldxr, stxr, the status in the frame",
			      {0xc85f'7c25U, 0x9100'04a5U, 0xc812'7c25U}, 18, 8, 5, 0, 1},
		ExclusiveCase{"ldxp, stxp", {0xc87f'1c25U, 0xc826'1c25U}, 6, 16, 5, 7, 0},
	};
	return cases;
}

/* Everything one run of a pair leaves: the outcome, the guest state, the
 * records of the unit's stores and the two pages. */
struct ExclusiveSeen {
	Outcome outcome;
	CpuState cpu;
	std::array<JitStoreRange, 64> stores;
	std::vector<std::uint8_t> pages;
};

/* The state a run starts in: the registers and vectors distinct, flags and the
 * floating-point control and status set, and a monitor open, which the store
 * of the run ends whatever its status. */
[[nodiscard]] CpuState exclusive_start(const ExclusiveCase &c)
{
	auto cpu = state();
	cpu.registers[1] = guest_base + 0x180;
	cpu.registers[c.status] = 0x77;
	cpu.nzcv = 0x6000'0000U;
	cpu.fpcr = 0x0100'0000U;
	cpu.fpsr = 0x10U;
	for (std::size_t vector = 0; vector < cpu.vectors.size(); ++vector)
		for (std::size_t byte = 0; byte < 16; ++byte)
			cpu.vectors[vector].bytes[byte] =
				static_cast<std::byte>(vector * 16U + byte + 1U);
	cpu.exclusive_size = 8;
	cpu.exclusive_key = 0x1234'5678U;
	cpu.jit_reservation.cleared = true;
	return cpu;
}

/* The pages as a fresh fixture holds them. */
[[nodiscard]] std::vector<std::uint8_t> exclusive_pages(Fixture &fixture)
{
	fixture.reset();
	return {fixture.host, fixture.host + 2 * page};
}

/* What the program leaves of the guest state when its store reports
 * `status`: the loaded values and the sum in their registers, the status, the
 * monitor ended, and the rest of the state as it began. */
[[nodiscard]] CpuState exclusive_model(const ExclusiveCase &c, const CpuState &start,
				       const std::vector<std::uint8_t> &pages,
				       std::uint64_t status)
{
	auto cpu = start;
	std::uint64_t first = 0;
	std::uint64_t second = 0;
	std::memcpy(&first, pages.data() + 0x180, std::min<std::uint64_t>(c.bytes, 8));
	if (c.second != 0) {
		std::memcpy(&second, pages.data() + 0x188, sizeof(second));
		cpu.registers[c.second] = second;
	}
	cpu.registers[c.loaded] = first + c.added;
	cpu.registers[c.status] = status;
	cpu.pc = unit_pc + 4U * c.words.size();
	cpu.exclusive_size = 0;
	cpu.exclusive_key = 0;
	cpu.jit_reservation.cleared = false;
	return cpu;
}

/* The pages when the store was made: its bytes are the first register's low
 * bytes, and the second register's after them. */
[[nodiscard]] std::vector<std::uint8_t>
exclusive_stored_pages(const ExclusiveCase &c, const CpuState &stored,
		       std::vector<std::uint8_t> pages)
{
	std::memcpy(pages.data() + 0x180, &stored.registers[c.loaded],
		    std::min<std::uint64_t>(c.bytes, 8));
	if (c.second != 0)
		std::memcpy(pages.data() + 0x188, &stored.registers[c.second], 8);
	return pages;
}

[[nodiscard]] bool same_guest_state(const CpuState &a, const CpuState &b)
{
	return a.registers == b.registers && a.sp == b.sp && a.pc == b.pc &&
	       a.nzcv == b.nzcv && a.fpcr == b.fpcr && a.fpsr == b.fpsr &&
	       std::memcmp(a.vectors.data(), b.vectors.data(), sizeof(a.vectors)) == 0 &&
	       a.exclusive_address == b.exclusive_address &&
	       a.exclusive_size == b.exclusive_size && a.exclusive_key == b.exclusive_key &&
	       a.jit_reservation.cleared == b.jit_reservation.cleared;
}

[[nodiscard]] bool no_store_recorded(const ExclusiveSeen &seen)
{
	return std::all_of(seen.stores.begin(), seen.stores.end(),
			   [](const JitStoreRange &range) {
				   return range.address == 0 && range.size == 0;
			   });
}

/* The run is exactly a store that lost its reservation: the unit ran to its
 * end and retired every word, the status says the store failed and nothing
 * else differs from a store made but the store itself, no store is recorded
 * and the pages are as they began. Any other run is no loss, and the row
 * judges it. */
[[nodiscard]] bool a_lost_fused_store(const ExclusiveCase &c, const CpuState &start,
				      const std::vector<std::uint8_t> &pages,
				      const ExclusiveSeen &seen)
{
	return seen.outcome.event == Event::continued &&
	       seen.outcome.retired == c.words.size() &&
	       same_guest_state(seen.cpu, exclusive_model(c, start, pages, 1)) &&
	       no_store_recorded(seen) && seen.pages == pages;
}

[[nodiscard]] ExclusiveSeen run_a_fused_exclusive_pass(Fixture &fixture, const ExclusiveCase &c)
{
	ExclusiveSeen seen{{}, exclusive_start(c), {}, {}};
	fixture.reset();
	seen.outcome = fixture.run(c.words, seen.cpu);
	seen.stores = fixture.stores;
	seen.pages.assign(fixture.host, fixture.host + 2 * page);
	return seen;
}

/* A fused load- and store-exclusive records the range of its store. The
 * host's monitor may end between the two, and then the store fails and
 * records nothing; the row runs the pair again for exactly that. */
void a_fused_exclusive_run_records_its_store()
{
	Fixture fixture;
	for (const auto &c : exclusive_cases()) {
		const auto start = exclusive_start(c);
		const auto pages = exclusive_pages(fixture);
		require(v2::decode_exclusive_run(c.words, true).has_value());
		const auto run = run_exclusive(
			[&] { return run_a_fused_exclusive_pass(fixture, c); },
			[&](const ExclusiveSeen &seen) {
				return a_lost_fused_store(c, start, pages, seen);
			});
		require(!run.lost, c.what);
		const auto &seen = run.result;
		require(seen.outcome.event == Event::continued);
		require(seen.outcome.retired == c.words.size());
		/* The store succeeds. */
		require(seen.cpu.registers[c.status] == 0);
		for (std::size_t index = 0; index + 1 < c.words.size(); ++index)
			require(seen.stores[index].address == 0 && seen.stores[index].size == 0);
		require(seen.stores[c.words.size() - 1].address == fixture.host_of(guest_base + 0x180));
		require(seen.stores[c.words.size() - 1].size == c.bytes);
		const auto stored = exclusive_model(c, start, pages, 0);
		require(same_guest_state(seen.cpu, stored), c.what);
		require(seen.pages == exclusive_stored_pages(c, stored, pages), c.what);
	}
}

/* What the row above runs again is a store that lost its reservation and
 * nothing else: for each pair, the run that stored, and every run that
 * differs from a loss in one observable, are no loss and are run no more; a
 * loss is run again at most exclusive_attempts times. */
void the_fused_run_is_run_again_for_a_lost_store_and_nothing_else()
{
	Fixture fixture;
	for (const auto &c : exclusive_cases()) {
		const auto start = exclusive_start(c);
		const auto pages = exclusive_pages(fixture);
		const auto last = c.words.size() - 1;
		ExclusiveSeen lost{{Event::continued, c.words.size(), c.words.size()},
				   exclusive_model(c, start, pages, 1), {}, pages};
		require(a_lost_fused_store(c, start, pages, lost));
		/* The run that stored: the status 0, the record, the page written. */
		auto stored = lost;
		stored.cpu = exclusive_model(c, start, pages, 0);
		stored.stores[last] = {fixture.host_of(guest_base + 0x180), c.bytes};
		stored.pages = exclusive_stored_pages(c, stored.cpu, pages);
		require(!a_lost_fused_store(c, start, pages, stored));
		/* Each observable of a loss, taken alone to another value. */
		std::vector<ExclusiveSeen> others;
		const auto other = [&](auto change) {
			auto seen = lost;
			change(seen);
			others.push_back(std::move(seen));
		};
		other([](auto &seen) { seen.outcome.event = Event::system_call; });
		other([](auto &seen) { seen.outcome.event = Event::memory_fault; });
		other([](auto &seen) { ++seen.outcome.retired; });
		other([](auto &seen) { --seen.outcome.retired; });
		other([](auto &seen) { seen.outcome.retired = 0; });
		for (unsigned index = 0; index < 31; ++index)
			other([&](auto &seen) { seen.cpu.registers[index] ^= 1U; });
		other([&](auto &seen) { seen.cpu.registers[c.status] = 0; });
		other([&](auto &seen) { seen.cpu.registers[c.status] = 2; });
		other([&](auto &seen) { seen.cpu.registers[c.status] = 0x77; });
		other([&](auto &seen) { seen.cpu.registers[c.loaded] = start.registers[c.loaded]; });
		other([](auto &seen) { ++seen.cpu.sp; });
		other([](auto &seen) { seen.cpu.pc += 4; });
		other([](auto &seen) { seen.cpu.pc = unit_pc; });
		other([](auto &seen) { seen.cpu.nzcv ^= 0x4000'0000U; });
		other([](auto &seen) { seen.cpu.fpcr ^= 1U; });
		other([](auto &seen) { seen.cpu.fpsr ^= 1U; });
		other([](auto &seen) { seen.cpu.vectors[3].bytes[5] ^= std::byte{1}; });
		other([](auto &seen) { seen.cpu.exclusive_address = guest_base; });
		/* The monitor the store ends: left open as it began, or set otherwise. */
		other([&](auto &seen) { seen.cpu.exclusive_size = start.exclusive_size; });
		other([](auto &seen) { seen.cpu.exclusive_size = 1; });
		other([&](auto &seen) { seen.cpu.exclusive_key = start.exclusive_key; });
		other([](auto &seen) { seen.cpu.exclusive_key = 1; });
		other([](auto &seen) { seen.cpu.jit_reservation.cleared = true; });
		for (unsigned vector = 0; vector < 32; ++vector) {
			other([&](auto &seen) { seen.cpu.vectors[vector].bytes[0] ^= std::byte{1}; });
			other([&](auto &seen) { seen.cpu.vectors[vector].bytes[15] ^= std::byte{1}; });
		}
		/* A store recorded, at any index, over any range. */
		for (std::size_t index = 0; index < c.words.size(); ++index)
			other([&](auto &seen) {
				seen.stores[index] = {fixture.host_of(guest_base + 0x180), c.bytes};
			});
		other([](auto &seen) { seen.stores[63] = {1, 1}; });
		/* A record with only an address, or only a size, is a record. */
		for (const auto index : {std::size_t{0}, last, std::size_t{63}}) {
			other([&](auto &seen) { seen.stores[index] = {1, 0}; });
			other([&](auto &seen) { seen.stores[index] = {0, c.bytes}; });
		}
		other([&](auto &seen) { seen.stores[last].size = 1; });
		/* A page written or changed, at the word and elsewhere. */
		other([](auto &seen) { seen.pages[0x180] ^= 1U; });
		other([](auto &seen) { seen.pages[0x187] ^= 1U; });
		other([](auto &seen) { seen.pages[0x18f] ^= 1U; });
		other([](auto &seen) { seen.pages[0] ^= 1U; });
		other([](auto &seen) { seen.pages[page + 5] ^= 1U; });
		other([](auto &seen) { seen.pages.back() ^= 1U; });
		for (const auto &seen : others) {
			require(!a_lost_fused_store(c, start, pages, seen), c.what);
			/* It is the last run: not run again, and no loss. */
			unsigned runs = 0;
			const auto once = run_exclusive(
				[&] { return ++runs == 1 ? seen : stored; },
				[&](const ExclusiveSeen &run) {
					return a_lost_fused_store(c, start, pages, run);
				});
			require(runs == 1 && once.attempts == 1 && !once.lost, c.what);
		}
		const auto is_lost = [&](const ExclusiveSeen &run) {
			return a_lost_fused_store(c, start, pages, run);
		};
		/* A loss is run again, and the run that stored ends it. */
		unsigned runs = 0;
		const auto retried = run_exclusive(
			[&] { return ++runs < 3 ? lost : stored; }, is_lost);
		require(runs == 3 && retried.attempts == 3 && !retried.lost, c.what);
		/* A store lost in every run is run exclusive_attempts times and is
		 * still a loss. */
		runs = 0;
		const auto never = run_exclusive([&] { ++runs; return lost; }, is_lost);
		require(runs == exclusive_attempts && never.attempts == exclusive_attempts &&
				never.lost, c.what);
	}
}

/* A run whose status is the zero register cannot tell a store made from one
 * that failed, and is the deferred words' in a tracked unit. */
void a_run_with_no_status_is_not_fused_when_tracked()
{
	const std::vector<std::uint32_t> words{0xc85f'7c25U, 0x9100'04a5U,
					       0xc81f'7c25U};	// stxr wzr, x5, [x1]
	require(v2::decode_exclusive_run(words).has_value());
	require(!v2::decode_exclusive_run(words, true).has_value());
	require(v2::unit_length(words) == 3);
	require(v2::unit_length(words, true) < 3);
}

/* A store-exclusive that fails wrote nothing: the range is recorded when the
 * status is zero and only then, with another thread storing to the word. */
void a_failed_store_exclusive_records_nothing()
{
	Fixture fixture;
	const std::vector<std::uint32_t> words{0xc85f'7c25U, 0x9100'04a5U,
					       0xc806'7c25U};
	std::atomic<bool> stop{false};
	auto *word = reinterpret_cast<std::atomic<std::uint64_t> *>(fixture.host + 0x180);
	std::thread other{[&] {
		std::uint64_t value = 1;
		while (!stop.load(std::memory_order_relaxed)) {
			word->store(value++, std::memory_order_relaxed);
			for (int spin = 0; spin < 20; ++spin)
				asm volatile("" ::: "memory");
		}
	}};
	std::size_t made = 0;
	std::size_t failed = 0;
	const auto deadline =
		std::chrono::steady_clock::now() + std::chrono::seconds(20);
	while ((made < 20 || failed < 20) &&
	       std::chrono::steady_clock::now() < deadline) {
		/* Each pass places the unit again: the arena holds a few thousand of
		 * them, and a loss can take longer than that to be seen. */
		fixture.arena.reset();
		fixture.stores.fill({});
		auto cpu = state();
		cpu.registers[1] = guest_base + 0x180;
		cpu.registers[6] = 0x77;
		const auto outcome = fixture.run(words, cpu);
		require(outcome.event == Event::continued && outcome.retired == 3);
		require(cpu.registers[6] == 0 || cpu.registers[6] == 1);
		if (cpu.registers[6] == 0) {
			++made;
			require_record(fixture, 2, guest_base + 0x180, 8);
		} else {
			++failed;
			require_no_record(fixture, 2);
		}
	}
	stop.store(true);
	other.join();
	require(made != 0 && failed != 0);
}

} // namespace

int main()
{
	require(jit_available() == 1);
	a_tracked_unit_records_the_range_of_each_store();
	a_load_records_nothing();
	adjacent_stores_record_one_range_each();
	a_store_that_writes_back_records_the_address_it_stored_at();
	a_unit_of_sixty_four_stores_records_each_at_its_index();
	a_zero_block_as_the_sixty_fourth_instruction_records_its_aligned_block();
	a_store_that_is_not_made_records_nothing();
	a_tracked_unit_ignores_the_store_bit_of_the_budget();
	a_fused_exclusive_run_records_its_store();
	the_fused_run_is_run_again_for_a_lost_store_and_nothing_else();
	a_run_with_no_status_is_not_fused_when_tracked();
	a_failed_store_exclusive_records_nothing();
	return 0;
}
