// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The exclusives no run fuses, CLREX, CASP and UDF in the v2 backend. A load
 * or store-exclusive that is not a run's end (a word that is no middle
 * between them, a pair of another shape, a store with no load) is a unit of
 * its own or a unit's last word: the unit leaves through the terminal exit and
 * the dispatcher runs the word once the unit's publication has ended. Deterministic rows compare registers, memory, exits and fault reports with
 * the gadget engine. The retry rows allow architectural reservation loss
 * and pin the committed result.
 */
#include "arm64_exclusive_retry.hpp"
#include "arm64_jit_gadget_reference.hpp"

#include "jit_exclusive_run_support.hpp"

#include "cpu/arm64/jit/jit_reservation_life.hpp"
#include "cpu/arm64/jit/v2/v2_compiler.hpp"
#include "runtime/guest_entry.hpp"

#include <array>
#include <atomic>
#include <thread>
#include <vector>

using namespace uml::emulator::tests;

namespace {

using namespace v2_rows;
using namespace a64;
namespace v2 = uml::cpu::arm64::jit::v2;

constexpr std::uint64_t slot_offset = 0x100;
constexpr std::uint64_t slot = data_base + slot_offset;
constexpr std::uint64_t other_offset = 0x180;
constexpr std::uint64_t other = data_base + other_offset;

[[nodiscard]] std::uint64_t mask_of(unsigned bytes)
{
	return bytes >= 8U ? ~std::uint64_t{} : (std::uint64_t{1} << (8U * bytes)) - 1U;
}

/* The bytes at `offset` of the data pages, as the guest reads them. */
[[nodiscard]] std::uint64_t data_word(const Result &result, std::uint64_t offset,
				      unsigned bytes = 8)
{
	std::uint64_t value = 0;
	for (unsigned index = 0; index < bytes; ++index)
		value |= static_cast<std::uint64_t>(
				 std::to_integer<unsigned>(result.data[offset + index]))
			 << (8U * index);
	return value;
}

[[nodiscard]] arm64::CpuState start(std::uint64_t pc = code_base)
{
	auto cpu = initial_state();
	cpu.pc = pc;
	cpu.registers[1] = slot;
	cpu.registers[7] = other;
	return cpu;
}

/* The words every word of the monitor is checked on: nothing is armed. */
void require_no_monitor(const Result &result)
{
	require(result.cpu.exclusive_size == 0U);
	require(result.cpu.exclusive_key == 0U);
}

/* The words at the slot and after it, as the program finds them. */
struct Cells final {
	std::uint64_t low;
	std::uint64_t high;
};

enum class ReferenceRun { exact, retry, fixed_outcome };

void prepare_cells(Machine &machine, Cells memory)
{
	machine.put_data64(slot_offset, memory.low);
	machine.put_data64(slot_offset + 8U, memory.high);
	machine.put_data64(other_offset, 0x0bad'cafe'0000'0001ULL);
}

[[nodiscard]] Result unfused_reference(const std::vector<std::uint32_t> &words,
	arm64::CpuState cpu, Cells cells, std::size_t pages, bool writable,
	std::size_t before_store, bool lose_reservation = false)
{
	Machine reference{next_generation++, words, pages, writable};
	prepare_cells(reference, cells);
	auto engine = uml::cpu::make_cpu_engine(uml::cpu::EngineKind::gadgets);
	StaticGuestMemory memory;
	/* Enter STXR at a request boundary with its software monitor live. */
	for (std::size_t i = 0; i < before_store; ++i) {
		const auto step = run_gadget_reference(*engine, memory, reference, cpu, true);
		require(step.reason == uml::cpu::ExitReason::single_step &&
			step.retired_instructions == 1);
	}
	if (lose_reservation)
		cpu.clear_exclusive_monitor();
	if (before_store != 0)
		asm volatile("clrex" ::: "memory");
	auto result = gadget_result(*engine, memory, reference, cpu);
	result.executed += before_store;
	return result;
}

void require_retry_completion(const Result &out, std::size_t words)
{
	require(out.event == Event::system_call);
	require(out.executed >= words && (out.executed - 1) % (words - 1) == 0);
	require(out.cpu.pc == code_base + words * sizeof(std::uint32_t));
	require(out.cpu.registers[5] == 0);
}

[[nodiscard]] Both run_with(const std::vector<std::uint32_t> &words,
			    const arm64::CpuState &cpu, Cells memory,
			    std::size_t pages = data_pages, bool writable = true,
			    ReferenceRun policy = ReferenceRun::exact,
			    std::size_t before_store = 0)
{
	Machine machine{next_generation++, words, pages, writable};
	prepare_cells(machine, memory);
	auto executor = make_executor();
	auto state = cpu;
	Both result{.reference = {}, .v2 = run(executor, machine, state)};
	if (policy == ReferenceRun::fixed_outcome)
		return result;
	result.reference = unfused_reference(words, cpu, memory, pages, writable,
					     before_store);
	if (policy == ReferenceRun::retry) {
		require_retry_completion(result.reference, words.size());
		require_retry_completion(result.v2, words.size());
	}
	require_same(result.reference, result.v2, policy == ReferenceRun::exact);
	return result;
}

/* A retry loop with a word between the load and the store that is no
 * middle (a load), so that no run fuses it: the dispatcher runs the
 * load-exclusive and the store-exclusive. `load` and `store` are the words,
 * `between` the words of the window. */
[[nodiscard]] std::vector<std::uint32_t> loop(
	std::uint32_t load, const std::vector<std::uint32_t> &between,
	std::uint32_t store)
{
	std::vector<std::uint32_t> words{load, load_x(9, 7)};
	words.insert(words.end(), between.begin(), between.end());
	words.push_back(store);
	words.push_back(compare_branch(false, true, 5, -static_cast<int>(words.size())));
	words.push_back(system_call);
	return words;
}

/* The program must have entered a v2 unit. */
void require_all_v2(const Result &result)
{
	require(result.v2_counts.dispatches != 0);
}

/* The load-exclusive and the store-exclusive of every size and ordering, in
 * a loop that no run fuses: the guest increments the word and the helper
 * completes the pair, for the zero-extending narrow loads too. */
void every_scalar_exclusive_completes_a_pair_the_run_does_not_fuse()
{
	for (unsigned size = 0; size < 4; ++size) {
		for (const bool acquire : {false, true}) {
			for (const bool release : {false, true}) {
				const auto words = loop(
					load_exclusive(size, acquire, 3, 1),
					{add_sub_immediate(true, false, false, 3, 3, 1)},
					store_exclusive(size, release, 5, 3, 1));
				const auto old = 0x1122'3344'5566'77ffULL;
				const auto result = run_with(words, start(), {old, 0},
					data_pages, true, ReferenceRun::retry);
				const auto &v2 = result.v2;
				require(v2.event == Event::system_call);
				const unsigned bytes = 1U << size;
				require(data_word(v2, slot_offset, bytes) ==
					(((old & mask_of(bytes)) + 1U) & mask_of(bytes)));
				/* The bytes after the access are the program's. */
				if (bytes < 8U)
					require(data_word(v2, slot_offset + bytes, 8U - bytes) ==
						(old >> (8U * bytes)));
				require(v2.cpu.registers[5] == 0);
				require(v2.cpu.registers[9] == data_word(v2, other_offset));
				require_no_monitor(v2);
				require_all_v2(v2);
				require(v2.v2_counts.terminals >= 2);
			}
		}
	}
}

/* LDXP and STXP, LDAXP and STLXP: the two registers are two words of the
 * pair, at both widths. */
void every_pair_exclusive_completes_a_pair_the_run_does_not_fuse()
{
	for (const bool wide : {false, true}) {
		for (const bool acquire : {false, true}) {
			for (const bool release : {false, true}) {
				const auto words = loop(
					load_pair_exclusive(wide, acquire, 3, 4, 1),
					{add_sub_immediate(true, false, false, 3, 3, 1),
					 add_sub_immediate(true, false, false, 4, 4, 2)},
					store_pair_exclusive(wide, release, 5, 3, 4, 1));
				const std::uint64_t low = 0x1122'3344'5566'7788ULL;
				const std::uint64_t high = 0x99aa'bbcc'ddee'ff00ULL;
				const auto result = run_with(words, start(), {low, high},
					data_pages, true, ReferenceRun::retry);
				const auto &v2 = result.v2;
				require(v2.event == Event::system_call);
				if (wide) {
					require(data_word(v2, slot_offset) == low + 1U);
					require(data_word(v2, slot_offset + 8U) == high + 2U);
				} else {
					require(data_word(v2, slot_offset, 4) == ((low + 1U) & 0xffff'ffffU));
					require(data_word(v2, slot_offset + 4U, 4) ==
						(((low >> 32) + 2U) & 0xffff'ffffU));
				}
				require(v2.cpu.registers[5] == 0);
				require_no_monitor(v2);
				require_all_v2(v2);
			}
		}
	}
}

/* A store-exclusive with no load-exclusive before it fails and writes
 * nothing, whatever the size: the status is 1, the memory is the program's. */
void a_store_exclusive_with_no_reservation_fails()
{
	for (unsigned size = 0; size < 4; ++size) {
		const std::vector<std::uint32_t> words{
			store_exclusive(size, false, 5, 3, 1), system_call};
		auto cpu = start();
		cpu.registers[3] = 0x7777'7777'7777'7777ULL;
		const auto old = 0x0102'0304'0506'0708ULL;
		const auto result = run_with(words, cpu, {old, 0});
		require(result.v2.event == Event::system_call);
		require(result.v2.cpu.registers[5] == 1);
		require(data_word(result.v2, slot_offset) == old);
		require_no_monitor(result.v2);
		require_all_v2(result.v2);
		require(result.v2.executed == 2);
	}
	/* The pair. */
	const std::vector<std::uint32_t> words{
		store_pair_exclusive(true, false, 5, 3, 4, 1), system_call};
	const auto result = run_with(words, start(), {1, 2});
	require(result.v2.cpu.registers[5] == 1);
	require(data_word(result.v2, slot_offset) == 1 &&
		data_word(result.v2, slot_offset + 8U) == 2);
}

/* Whether `seen` is the pass of a store that lost its reservation, as the
 * gadget reference `lost` is when the monitor is cleared before the store:
 * every observable is the reference's, the status 1 and the memory as it
 * began among them, and so is every field of the monitor. A run that
 * differs in any is no loss. */
[[nodiscard]] bool a_lost_store_pass(const Result &lost, const Result &seen)
{
	const auto &a = lost.cpu;
	const auto &b = seen.cpu;
	return first_difference(lost, seen) == nullptr &&
	       a.exclusive_address == b.exclusive_address && a.exclusive_key == b.exclusive_key &&
	       a.exclusive_value == b.exclusive_value && a.exclusive_value2 == b.exclusive_value2 &&
	       a.exclusive_version == b.exclusive_version && a.exclusive_size == b.exclusive_size;
}

/* Reuse the v2 cache across passes. Cases that allow reservation loss
 * compare against the corresponding independent gadget run. The cold pass
 * that lost its store (the reservation bound cuts a long pair) is judged as it
 * ended. A warm pass loses its store only where the program's pair is one the
 * dispatcher fuses into the host's exclusives, which a preemption between
 * them ends (`warm_can_lose_reservation`): that pass, when it is
 * a_lost_store_pass, is run again, at most exclusive_attempts times, so that
 * the pass the row judges is the one whose store was made. A pair the
 * dispatcher runs itself is a compare-and-swap that nothing but another
 * vCPU's store fails, so a warm pass of it that lost its store is a defect. */
[[nodiscard]] std::vector<Both> warm_runs(const std::vector<std::uint32_t> &words,
					  const arm64::CpuState &cpu, Cells memory,
					  std::size_t passes, std::size_t before_store = 0,
					  bool cold_can_lose_reservation = false,
					  bool warm_can_lose_reservation = false)
{
	std::vector<Both> results(passes);
	Machine machine{next_generation++, words, data_pages};
	auto executor = make_executor();
	for (std::size_t pass = 0; pass < passes; ++pass) {
		const auto once = [&] {
			prepare_cells(machine, memory);
			auto state = cpu;
			return run(executor, machine, state);
		};
		if (warm_can_lose_reservation && pass != 0) {
			const auto lost = unfused_reference(
				words, cpu, memory, data_pages, true, before_store, true);
			results[pass].reference = unfused_reference(
				words, cpu, memory, data_pages, true, before_store, false);
			/* A loss and a store that was made must be told apart. */
			require(first_difference(lost, results[pass].reference) != nullptr);
			const auto attempt = run_exclusive(once, [&](const Result &seen) {
				return a_lost_store_pass(lost, seen);
			});
			require(!attempt.lost, "the store was lost in every attempt");
			results[pass].v2 = attempt.result;
			require_same(results[pass].reference, results[pass].v2);
			continue;
		}
		results[pass].v2 = once();
		const bool cold_loss = cold_can_lose_reservation && pass == 0 &&
			results[pass].v2.cpu.registers[5] == 1;
		results[pass].reference = unfused_reference(
			words, cpu, memory, data_pages, true, before_store, cold_loss);
		require_same(results[pass].reference, results[pass].v2);
	}
	return results;
}

/* What CLREX leaves of the monitor on either backend: nothing armed and
 * every field reset. */
void require_clear_monitor(const Result &result)
{
	require_no_monitor(result);
	require(result.cpu.exclusive_address == ~std::uint64_t{0});
	require(result.cpu.exclusive_value == 0 && result.cpu.exclusive_value2 == 0 &&
		result.cpu.exclusive_version == 0);
}

/* CLREX ends the reservation, with any immediate: the monitor a
 * load-exclusive filled is empty after it, in every field, and the
 * store-exclusive after it fails and writes nothing. */
void a_clrex_ends_the_reservation_and_clears_the_monitor()
{
	for (unsigned immediate = 0; immediate < 16; ++immediate) {
		const auto clrex = 0xd503'305fU | (immediate << 8);
		/* The load-exclusive, the CLREX and the end: the monitor is the
		 * CLREX's, as no store-exclusive empties it. */
		{
			const std::vector<std::uint32_t> words{
				load_exclusive(3, false, 3, 1), clrex, system_call};
			const auto result = run_with(words, start(), {0x40, 0});
			require(result.v2.event == Event::system_call);
			require(result.v2.executed == 3);
			require(result.v2.cpu.registers[3] == 0x40);
			require_clear_monitor(result.v2);
			require_all_v2(result.v2);
			/* The load-exclusive, the CLREX and the system call. */
			require(result.v2.v2_counts.units == 3);
		}
		/* The same after a pair, whose second word the monitor holds too. */
		{
			const std::vector<std::uint32_t> pair{
				load_pair_exclusive(true, false, 3, 4, 1), clrex, system_call};
			const auto result = run_with(pair, start(), {0x40, 0x41});
			require(result.v2.event == Event::system_call);
			require(result.v2.cpu.registers[4] == 0x41);
			require_clear_monitor(result.v2);
		}
		/* The store-exclusive after it, on a warm cache. */
		const std::vector<std::uint32_t> words{
			load_exclusive(3, false, 3, 1), clrex,
			add_sub_immediate(true, false, false, 3, 3, 1),
			store_exclusive(3, false, 5, 3, 1), system_call};
		for (const auto &pair : warm_runs(words, start(), {0x40, 0}, 3)) {
			require(pair.v2.event == Event::system_call);
			require(pair.v2.cpu.registers[3] == 0x41);
			require(pair.v2.cpu.registers[5] == 1);
			require(data_word(pair.v2, slot_offset) == 0x40);
			require_clear_monitor(pair.v2);
			require_all_v2(pair.v2);
		}
	}
	/* A reservation taken after a completed pair carries the version its
	 * granule has by then, which CLREX resets with the rest: the pair
	 * completes on the warm passes, and the second load-exclusive finds
	 * the granule's version above zero. */
	{
		const std::vector<std::uint32_t> words{
			load_exclusive(3, false, 3, 1), load_x(9, 7),
			add_sub_immediate(true, false, false, 3, 3, 1),
			store_exclusive(3, false, 5, 3, 1),
			load_exclusive(3, false, 4, 1), 0xd503'3f5fU, system_call};
		/* A load between the pair's words is no middle word of a fused run:
		 * the dispatcher runs the pair itself, and a warm pass that loses its
		 * store is the engine's defect, not a preemption. */
		const auto pairs = warm_runs(words, start(), {0x40, 0}, 3, 3, true);
		require(pairs[2].v2.cpu.registers[5] == 0);
		require_clear_monitor(pairs[2].v2);
	}
	/* A clearing by the reservation bound stands until the guest's next
	 * exclusive or CLREX answers it, and a store-exclusive that finds it
	 * standing marks its site as long: the CLREX answers it, so the
	 * store-exclusive after it marks nothing. */
	constexpr std::uint64_t cleared_site = code_base + 0x40;
	for (const bool with_clrex : {false, true}) {
		const std::vector<std::uint32_t> words{
			with_clrex ? 0xd503'3f5fU
				   : add_sub_immediate(true, false, false, 8, 8, 1),
			store_exclusive(3, false, 5, 3, 1), system_call};
		auto cpu = start();
		cpu.jit_reservation.cleared = true;
		cpu.jit_reservation.cleared_site = cleared_site;
		const auto result = run_with(words, cpu, {1, 2});
		require(result.v2.event == Event::system_call);
		require(result.v2.cpu.registers[5] == 1);
		for (const auto *side : {&result.v2})
			require(arm64::reservation_site_is_long(side->cpu.jit_reservation,
								cleared_site) == !with_clrex,
				"the clearing was not answered as the guest's CLREX does");
	}
	/* The same program without the CLREX completes its pair once the cache
	 * is warm, so the failure above is the CLREX's. */
	const std::vector<std::uint32_t> kept{
		load_exclusive(3, false, 3, 1),
		add_sub_immediate(true, false, false, 3, 3, 1),
		store_exclusive(3, false, 5, 3, 1), system_call};
	const auto pairs = warm_runs(kept, start(), {0x40, 0}, 3, 2, true, true);
	require(pairs[2].v2.cpu.registers[5] == 0);
	require(data_word(pairs[2].v2, slot_offset) == 0x41);
}

/* What a warm pass is run again for is a store that lost its reservation
 * and nothing else: for the fused pair of the clrex row's last case, the pass
 * that stored, and every pass that differs from a loss in one observable,
 * are no loss and are run no more; a loss is run again at most
 * exclusive_attempts times. */
void a_warm_pass_is_run_again_for_a_lost_store_and_nothing_else()
{
	const std::vector<std::uint32_t> kept{
		load_exclusive(3, false, 3, 1),
		add_sub_immediate(true, false, false, 3, 3, 1),
		store_exclusive(3, false, 5, 3, 1), system_call};
	const auto lost = unfused_reference(kept, start(), {0x40, 0},
					    data_pages, true, 2, true);
	const auto stored = unfused_reference(kept, start(), {0x40, 0},
					      data_pages, true, 2, false);
	require(lost.cpu.registers[5] == 1 && stored.cpu.registers[5] == 0);
	require(data_word(lost, slot_offset) == 0x40 && data_word(stored, slot_offset) == 0x41);
	require(a_lost_store_pass(lost, lost));
	require(!a_lost_store_pass(lost, stored));
	/* Each observable of a loss, taken alone to another value. */
	std::vector<Result> others;
	const auto other_result = [&](auto change) {
		auto seen = lost;
		change(seen);
		others.push_back(std::move(seen));
	};
	other_result([](Result &seen) { seen.event = Event::continued; });
	other_result([](Result &seen) { seen.event = Event::memory_fault; });
	other_result([](Result &seen) { ++seen.executed; });
	other_result([](Result &seen) { --seen.executed; });
	for (unsigned index = 0; index < 31; ++index)
		other_result([&](Result &seen) { seen.cpu.registers[index] ^= 1U; });
	other_result([](Result &seen) { seen.cpu.registers[5] = 0; });
	other_result([](Result &seen) { seen.cpu.registers[5] = 2; });
	other_result([](Result &seen) { ++seen.cpu.sp; });
	other_result([](Result &seen) { seen.cpu.pc += 4; });
	other_result([](Result &seen) { seen.cpu.nzcv ^= 0x4000'0000U; });
	other_result([](Result &seen) { seen.cpu.fpcr ^= 1U; });
	other_result([](Result &seen) { seen.cpu.fpsr ^= 1U; });
	other_result([](Result &seen) { seen.cpu.vectors[3].bytes[5] ^= std::byte{1}; });
	other_result([](Result &seen) { seen.data[slot_offset] ^= std::byte{1}; });
	other_result([](Result &seen) { seen.data[slot_offset + 7U] ^= std::byte{1}; });
	other_result([](Result &seen) { seen.data[other_offset] ^= std::byte{1}; });
	other_result([](Result &seen) { seen.data.front() ^= std::byte{1}; });
	other_result([](Result &seen) { seen.data.back() ^= std::byte{1}; });
	other_result([](Result &seen) { seen.code.front() ^= std::byte{1}; });
	other_result([](Result &seen) { seen.code.back() ^= std::byte{1}; });
	other_result([](Result &seen) { ++seen.syndrome; });
	other_result([](Result &seen) { ++seen.cpu.exclusive_address; });
	other_result([](Result &seen) { ++seen.cpu.exclusive_key; });
	other_result([](Result &seen) { ++seen.cpu.exclusive_value; });
	other_result([](Result &seen) { ++seen.cpu.exclusive_value2; });
	other_result([](Result &seen) { ++seen.cpu.exclusive_version; });
	other_result([](Result &seen) { ++seen.cpu.exclusive_size; });
	const auto is_lost = [&](const Result &seen) { return a_lost_store_pass(lost, seen); };
	for (const auto &seen : others) {
		require(!is_lost(seen));
		/* It is the last run: not run again, and no loss. */
		unsigned runs = 0;
		const auto once = run_exclusive([&] { return ++runs == 1 ? seen : stored; },
						is_lost);
		require(runs == 1 && once.attempts == 1 && !once.lost);
	}
	/* A loss is run again, and the run that stored ends it. */
	unsigned runs = 0;
	const auto retried = run_exclusive([&] { return ++runs < 3 ? lost : stored; }, is_lost);
	require(runs == 3 && retried.attempts == 3 && !retried.lost);
	/* A store lost in every run is run exclusive_attempts times and is
	 * still a loss. */
	runs = 0;
	const auto never = run_exclusive([&] { ++runs; return lost; }, is_lost);
	require(runs == exclusive_attempts && never.attempts == exclusive_attempts &&
		never.lost);
}

/* The words before an exclusive retire, the word and what follows it are the
 * dispatcher's and the next unit's: the retired count and the PC after each
 * word agree with the gadget reference at each placement within a unit. */
void the_words_before_an_exclusive_retire_and_it_ends_its_unit()
{
	const auto add = add_sub_immediate(true, false, false, 8, 8, 1);
	for (unsigned before = 0; before < 4; ++before) {
		std::vector<std::uint32_t> words(before, add);
		words.push_back(load_exclusive(3, false, 3, 1));
		words.push_back(load_x(9, 7));
		words.push_back(add_sub_immediate(true, false, false, 3, 3, 1));
		words.push_back(store_exclusive(3, false, 5, 3, 1));
		words.push_back(add);
		words.push_back(system_call);
		auto cpu = start();
		cpu.registers[8] = 0;
		const auto result = run_with(words, cpu, {5, 0}, data_pages, true,
			ReferenceRun::exact, before + 3);
		require(result.v2.event == Event::system_call);
		require(result.v2.cpu.registers[8] == before + 1U);
		require(data_word(result.v2, slot_offset) == 6);
		require(result.v2.executed == words.size());
		require_all_v2(result.v2);
	}
}

/* The faults of the load-exclusive and the store-exclusive: an unmapped
 * page, a misaligned address, a page the guest may not write. The event, the
 * fault address, its access and alignment flag, the PC and the retired count
 * agree with the gadget reference. Only the words before the fault retire. */
void the_faults_of_an_unfused_exclusive_are_reported_at_the_word()
{
	const auto add = add_sub_immediate(true, false, false, 8, 8, 1);
	{
		/* The load of an unmapped page. */
		auto cpu = start();
		cpu.registers[1] = unmapped;
		cpu.registers[8] = 0;
		const std::vector<std::uint32_t> words{
			add, load_exclusive(3, false, 3, 1), add, system_call};
		const auto result = run_with(words, cpu, {1, 2});
		require(result.v2.event == Event::memory_fault);
		require(result.v2.fault_address == unmapped);
		require(result.v2.fault_access == uml::memory::Access::read);
		require(result.v2.cpu.pc == code_base + 4U);
		require(result.v2.executed == 1);
		require(result.v2.cpu.registers[8] == 1);
		require(result.v2.cpu.registers[3] == initial_state().registers[3]);
		require_all_v2(result.v2);
	}
	{
		/* A load-exclusive not aligned to its size across a sixteen-byte
		 * block: the alignment fault. */
		auto cpu = start();
		cpu.registers[1] = slot + 13U;
		const std::vector<std::uint32_t> words{
			load_exclusive(3, false, 3, 1), system_call};
		const auto result = run_with(words, cpu, {1, 2});
		require(result.v2.event == Event::memory_fault);
		require(result.v2.fault_alignment);
		require(result.v2.cpu.pc == code_base);
		require(result.v2.executed == 0);
	}
	{
		/* A store-exclusive to a page the guest may not write: after a load
		 * of it, which it may. */
		const std::vector<std::uint32_t> words{
			load_exclusive(3, false, 3, 1), load_x(9, 7),
			add_sub_immediate(true, false, false, 3, 3, 1),
			store_exclusive(3, false, 5, 3, 1), system_call};
		const auto result = run_with(words, start(), {0x10, 0}, data_pages, false,
			ReferenceRun::exact, 3);
		require(result.v2.event == Event::memory_fault);
		require(result.v2.fault_address == slot);
		require(result.v2.fault_access == uml::memory::Access::write);
		require(result.v2.cpu.pc == code_base + 12U);
		require(result.v2.executed == 3);
		require(result.v2.cpu.registers[3] == 0x11);
		require(data_word(result.v2, slot_offset) == 0x10);
		require_all_v2(result.v2);
	}
	{
		/* A pair of an unmapped page. */
		auto cpu = start();
		cpu.registers[1] = unmapped;
		const std::vector<std::uint32_t> words{
			load_pair_exclusive(true, false, 3, 4, 1), system_call};
		const auto result = run_with(words, cpu, {1, 2});
		require(result.v2.event == Event::memory_fault);
		require(result.v2.cpu.pc == code_base);
	}
}

/* The re-entry of a guest the production entry makes (an interrupted run
 * resumed, a signal frame returned to) discards the monitor, as the
 * architecture allows (runtime/guest_entry.hpp). This clears it and runs one
 * dispatch at a time to the first store-exclusive, whose status is then in
 * w5: the store-exclusive of the retry loop's first attempt, which must
 * fail, with the memory as it was. */
[[nodiscard]] Result resume_to_the_first_store_exclusive(JitExecutor &executor,
							 const Machine &machine,
							 arm64::CpuState &cpu)
{
	uml::runtime::clear_entry_monitor(cpu);
	constexpr std::uint64_t unset = 0xdead'beefULL;
	cpu.registers[5] = unset;
	for (unsigned dispatch = 0; dispatch < 8; ++dispatch) {
		auto result = run(executor, machine, cpu, 1);
		require(result.event == Event::continued);
		if (result.cpu.registers[5] != unset)
			return result;
	}
	require(false, "no store-exclusive ran after the resumption");
	return {};
}

/* The run ends and begins again between the load and the store, as a signal
 * or another task's slice does: the store-exclusive that follows may not
 * publish what the stale load computed, and the loop retries to a result that
 * holds the new value. Both backends, the memory unchanged and changed by
 * another agent in between. */
void a_run_that_ends_between_the_pair_never_publishes_a_stale_store()
{
	const auto words = loop(load_exclusive(3, false, 3, 1),
				{add_sub_immediate(true, false, false, 3, 3, 1)},
				store_exclusive(3, false, 5, 3, 1));
	for (const bool changed : {false, true}) {
		std::array<Result, 2> finals;
		Machine machine{next_generation++, words};
		machine.put_data64(slot_offset, 0x100);
		auto executor = make_executor();
		auto cpu = start();
		/* One dispatch: the load-exclusive. */
		const auto first = run(executor, machine, cpu, 1);
		require(first.event == Event::continued);
		require(first.cpu.registers[3] == 0x100);
		if (changed)
			machine.put_data64(slot_offset, 0x200);
		const auto attempt = resume_to_the_first_store_exclusive(
			executor, machine, cpu);
		require(attempt.cpu.registers[5] == 1,
			"the first store-exclusive after the re-entry succeeded");
		require(data_word(attempt, slot_offset) == (changed ? 0x200U : 0x100U));
		require_no_monitor(attempt);
		const auto second = run(executor, machine, cpu);
		require(second.event == Event::system_call);
		finals[1] = second;
		const auto &v2 = finals[1];
		/* Whatever the cut, no lost update: the word holds one more than
		 * what the guest last read. */
		require(data_word(v2, slot_offset) == (changed ? 0x201U : 0x101U));
		require(v2.cpu.registers[5] == 0);
		require_no_monitor(v2);
	}
}

/* `str xt, [xn]`. */
[[nodiscard]] constexpr std::uint32_t store_x(unsigned rt, unsigned rn) noexcept
{
	return 0xf900'0000U | (rn << 5U) | rt;
}

/* A signal between the pair: the vCPU stops after the load-exclusive, a
 * handler runs on the same executor and returns by a system call, and the
 * interrupted code resumes with its registers and the monitor the handler
 * left. A handler that wrote the word the pair reads makes the
 * store-exclusive fail and the loop read it again, so the handler's update is
 * not lost; a handler that wrote another word leaves the pair its own. */
void a_signal_between_the_pair_loses_no_update()
{
	constexpr std::size_t handler_word = 32;
	for (const bool writes_the_word : {false, true}) {
		const unsigned base = writes_the_word ? 1U : 7U;
		auto words = loop(load_exclusive(3, false, 3, 1),
				  {add_sub_immediate(true, false, false, 3, 3, 1)},
				  store_exclusive(3, false, 5, 3, 1));
		words.resize(handler_word + 4U);
		words[handler_word] = load_x(10, base);
		words[handler_word + 1U] = add_sub_immediate(true, false, false, 10, 10, 0x10);
		words[handler_word + 2U] = store_x(10, base);
		words[handler_word + 3U] = system_call;
		std::array<Result, 2> finals;
		Machine machine{next_generation++, words};
		machine.put_data64(slot_offset, 0x100);
		machine.put_data64(other_offset, 0x500);
		auto executor = make_executor();
		auto cpu = start();
		/* One dispatch: the load-exclusive. */
		const auto first = run(executor, machine, cpu, 1);
		require(first.event == Event::continued);
		require(first.cpu.registers[3] == 0x100);
		auto frame = cpu;
		cpu.pc = code_base + 4U * handler_word;
		const auto handled = run(executor, machine, cpu);
		require(handled.event == Event::system_call);
		/* The frame holds the registers; returning to it is an entry
		 * of the guest, which discards the monitor. */
		cpu = frame;
		const auto attempt = resume_to_the_first_store_exclusive(
			executor, machine, cpu);
		require(attempt.cpu.registers[5] == 1,
			"the first store-exclusive after the signal succeeded");
		require(data_word(attempt, slot_offset) ==
			(writes_the_word ? 0x110U : 0x100U));
		require(data_word(attempt, other_offset) ==
			(writes_the_word ? 0x500U : 0x510U));
		require_no_monitor(attempt);
		const auto resumed = run(executor, machine, cpu);
		require(resumed.event == Event::system_call);
		finals[1] = resumed;
		for (const auto &result : {finals[1]}) {
			require(result.cpu.registers[5] == 0);
			require(data_word(result, slot_offset) == (writes_the_word ? 0x111U : 0x101U));
			require(data_word(result, other_offset) == (writes_the_word ? 0x500U : 0x510U));
			require_no_monitor(result);
		}
	}
}

/* CASP: the pair compared and swapped, both halves, in the registers the
 * guest maps to the host's and to the frame (x22 and x23 among them: x23 is
 * the host's stack pointer of the guest), at both widths and every
 * ordering. A mismatch writes nothing and returns what the memory held. */
[[nodiscard]] std::uint32_t casp(bool wide, bool acquire, bool release,
				 unsigned compare, unsigned replacement,
				 unsigned base)
{
	return (wide ? 0x4820'7c00U : 0x0820'7c00U) | (acquire ? 0x0040'0000U : 0U) |
	       (release ? 0x0000'8000U : 0U) | (compare << 16) | (base << 5) | replacement;
}

/* The words between a load-exclusive and its store-exclusive may include a
 * store to another word: the unit that holds the store and ends in the
 * store-exclusive runs as its tracked unit up to the store-exclusive while
 * the reservation is held. The pair completes at its first attempt,
 * with no site learned as long and no word
 * run singly, cold and warm. */
void a_store_before_the_store_exclusive_keeps_the_first_attempt()
{
	const auto add = add_sub_immediate(true, false, false, 8, 8, 1);
	const std::vector<std::uint32_t> words{
		load_exclusive(3, false, 3, 1), add, add, add, add,
		store_x(10, 7), add_sub_immediate(true, false, false, 3, 3, 1),
		store_exclusive(3, false, 5, 3, 1), system_call};
	auto cpu = start();
	cpu.registers[8] = 0;
	cpu.registers[10] = 0x1234;
	const auto pairs = warm_runs(words, cpu, {0x40, 0}, 3, 7);
	for (const auto &pair : pairs) {
		for (const auto *side : {&pair.v2}) {
			require(side->event == Event::system_call);
			require(side->cpu.registers[5] == 0);
			require(side->cpu.registers[8] == 4);
			require(data_word(*side, slot_offset) == 0x41);
			require(data_word(*side, other_offset) == 0x1234);
			require(!arm64::reservation_site_is_long(side->cpu.jit_reservation,
								 code_base));
			require_no_monitor(*side);
		}
		const auto &counts = pair.v2.v2_counts;
		require(counts.tracked_units >= 1, "the unit ran as no tracked unit");
	}
	/* The store-exclusive of the warm passes is the word of a unit of its
	 * own; only the first pass compiles. */
	require(pairs[1].v2.v2_counts.units == 0 && pairs[2].v2.v2_counts.units == 0);
}

/* The same under a reservation another word holds: the unit that holds a
 * store to a third word and ends in CASP runs as its tracked unit, and
 * the CASP completes. */
void a_store_before_a_casp_under_a_reservation_runs_tracked()
{
	const auto add = add_sub_immediate(true, false, false, 8, 8, 1);
	const std::vector<std::uint32_t> words{
		load_exclusive(3, false, 11, 6), add, add,
		store_x(10, 7), casp(true, false, false, 2, 4, 1), system_call};
	auto cpu = start();
	cpu.registers[6] = data_base + 0x1c0;
	cpu.registers[8] = 0;
	cpu.registers[10] = 0x1234;
	cpu.registers[2] = 0x1111;
	cpu.registers[3] = 0x2222;
	cpu.registers[4] = 0xaaaa;
	cpu.registers[5] = 0xbbbb;
	const auto pairs = warm_runs(words, cpu, {0x1111, 0x2222}, 3);
	for (const auto &pair : pairs) {
		for (const auto *side : {&pair.v2}) {
			require(side->event == Event::system_call);
			require(side->cpu.registers[2] == 0x1111 &&
				side->cpu.registers[3] == 0x2222);
			require(data_word(*side, slot_offset) == 0xaaaa &&
				data_word(*side, slot_offset + 8U) == 0xbbbb);
			require(data_word(*side, other_offset) == 0x1234);
		}
		const auto &counts = pair.v2.v2_counts;
		require(counts.tracked_units >= 1, "the unit ran as no tracked unit");
	}
}

/* Two vCPUs, one executor each, increment one word through a loop no run
 * fuses: every update lands, whichever way the store-exclusives of the two
 * interleave. */
void two_vcpus_contending_for_a_word_lose_no_update()
{
	constexpr std::uint64_t increments = 1500;
	const std::vector<std::uint32_t> words{
		load_exclusive(3, false, 3, 1),
		load_x(9, 7),
		add_sub_immediate(true, false, false, 3, 3, 1),
		store_exclusive(3, false, 5, 3, 1),
		compare_branch(false, true, 5, -4),
		add_sub_immediate(true, true, true, 10, 10, 1), // subs x10, x10, #1
		branch_condition(ne, -6),
		system_call};
	Machine machine{next_generation++, words};
	machine.put_data64(slot_offset, 0);
	std::atomic<int> ready{0};
	std::array<Result, 2> results;
	const auto worker = [&](unsigned which) {
		auto executor = make_executor();
		auto cpu = start();
		cpu.registers[10] = increments;
		ready.fetch_add(1);
		while (ready.load() < 2)
			std::this_thread::yield();
		results[which] = run(executor, machine, cpu, 5'000'000);
	};
	alarm(120);
	std::thread other_vcpu{worker, 1U};
	worker(0U);
	other_vcpu.join();
	alarm(0);
	for (const auto &result : results) {
		require(result.event == Event::system_call);
		require(result.cpu.registers[10] == 0);
	}
	Result memory;
	memory.data = machine.data();
	require(data_word(memory, slot_offset) == 2 * increments);
	{
		require(results[0].v2_counts.terminals >= increments);
	}
}

void casp_swaps_both_halves_in_every_register_mapping()
{
	struct Shape final {
		unsigned compare;
		unsigned replacement;
		unsigned base;
	};
	for (const auto shape :
	     {Shape{2, 4, 1}, Shape{22, 4, 0}, Shape{4, 22, 0}, Shape{22, 24, 1},
	      Shape{18, 20, 1}, Shape{24, 26, 0}, Shape{28, 2, 1}}) {
		for (const bool wide : {false, true}) {
			for (const bool acquire : {false, true}) {
				for (const bool release : {false, true}) {
					for (const bool match : {false, true}) {
						const std::uint64_t low = wide ? 0x1111'2222'3333'4444ULL
									       : 0x5555'6666ULL;
						const std::uint64_t high = wide ? 0x5555'6666'7777'8888ULL
									       : 0x7777'8888ULL;
						auto cpu = start();
						cpu.registers[0] = slot;
						cpu.registers[shape.compare] = match ? low : low + 1U;
						cpu.registers[shape.compare + 1U] = high;
						cpu.registers[shape.replacement] = 0xaaaa'bbbb'cccc'ddddULL;
						cpu.registers[shape.replacement + 1U] = 0x1234'5678'9abc'def0ULL;
						const auto mask = wide ? ~0ULL : 0xffff'ffffULL;
						const auto words = std::vector<std::uint32_t>{
							casp(wide, acquire, release, shape.compare,
							     shape.replacement, shape.base),
							system_call};
						/* The base register holds the slot. */
						cpu.registers[shape.base] = slot;
						const auto result = run_with(
							words, cpu,
							wide ? Cells{low, high}
							     : Cells{(high << 32) | low, 0});
						const auto &v2 = result.v2;
						require(v2.event == Event::system_call);
						/* The registers of the pair hold what the memory held. */
						require(v2.cpu.registers[shape.compare] == low);
						require(v2.cpu.registers[shape.compare + 1U] == high);
						if (match) {
							const auto new_low = (0xaaaa'bbbb'cccc'ddddULL) & mask;
							const auto new_high = (0x1234'5678'9abc'def0ULL) & mask;
							if (wide) {
								require(data_word(v2, slot_offset) == new_low);
								require(data_word(v2, slot_offset + 8U) == new_high);
							} else {
								require(data_word(v2, slot_offset, 4) == new_low);
								require(data_word(v2, slot_offset + 4U, 4) == new_high);
							}
						} else if (wide) {
							require(data_word(v2, slot_offset) == low);
							require(data_word(v2, slot_offset + 8U) == high);
						} else {
							require(data_word(v2, slot_offset, 4) == low);
							require(data_word(v2, slot_offset + 4U, 4) == high);
						}
						require_all_v2(v2);
						require(v2.v2_counts.terminals == 1);
					}
				}
			}
		}
	}
}

/* Run v2 one word per dispatch, from the same initial memory as run_with. */
[[nodiscard]] std::array<Result, 2> single_stepped(
	const std::vector<std::uint32_t> &words, const arm64::CpuState &initial,
	Cells memory)
{
	std::array<Result, 2> finals;
	Machine machine{next_generation++, words};
	machine.put_data64(slot_offset, memory.low);
	machine.put_data64(slot_offset + 8U, memory.high);
	auto executor = make_executor();
	executor.set_single_step(true);
	auto cpu = initial;
	StaticGuestMemory guest;
	require(executor.begin_execution(machine.generation(), cpu.pc));
	Result result;
	for (std::size_t dispatch = 0; dispatch < 200; ++dispatch) {
		std::size_t executed = 0;
		result.event = executor.run_block(cpu, guest, machine.generation(),
						  executed);
		result.executed += executed;
		if (result.event != Event::continued)
			break;
	}
	executor.end_execution();
	result.cpu = cpu;
	result.data = machine.data();
	finals[1] = std::move(result);
	return finals;
}

/* CASP is FEAT_LSE: a guest that is not told of it gets the illegal
 * instruction at the word, with nothing retired for it, no register
 * written and no memory touched, in both plain and single-step dispatch. The baseline pair exclusives stay. */
void casp_is_illegal_where_the_guest_has_no_lse()
{
	auto profile = capability_profiles().front();
	profile.supported.reset(static_cast<std::size_t>(uml::cpu::ArmFeature::lse));
	const uml::cpu::HostCapabilitiesScope scope{profile};
	const auto add = add_sub_immediate(true, false, false, 8, 8, 1);
	for (const bool wide : {false, true}) {
		for (const bool acquire : {false, true}) {
			for (const bool release : {false, true}) {
				const std::uint64_t low = wide ? 0x1111'2222'3333'4444ULL
							       : 0x5555'6666ULL;
				const std::uint64_t high = wide ? 0x5555'6666'7777'8888ULL
								: 0x7777'8888ULL;
				const Cells memory = wide ? Cells{low, high}
							  : Cells{(high << 32) | low, 0};
				auto cpu = start();
				cpu.registers[2] = low;
				cpu.registers[3] = high;
				cpu.registers[4] = 0xaaaa'bbbb'cccc'ddddULL;
				cpu.registers[5] = 0x1234'5678'9abc'def0ULL;
				const auto word = casp(wide, acquire, release, 2, 4, 1);
				/* Check v2 against the advertised feature policy. The gadget
				 * engine may emulate LSE under the injected host profile. */
				require(!v2::lowers(word));
				const std::vector<std::uint32_t> words{add, word, add, system_call};
				const auto routes = [&] {
					const auto pair = run_with(words, cpu, memory,
						data_pages, true, ReferenceRun::fixed_outcome);
					const auto stepped = single_stepped(words, cpu, memory);
					return std::array<Result, 2>{pair.v2, stepped[1]};
				}();
				for (const auto &result : routes) {
					require(result.event == Event::illegal_instruction);
					require(result.cpu.pc == code_base + 4U);
					require(result.executed == 1U);
					require(result.cpu.registers[8] == cpu.registers[8] + 1U);
					for (unsigned index = 2; index < 6; ++index)
						require(result.cpu.registers[index] == cpu.registers[index]);
					require(data_word(result, slot_offset) == memory.low);
					require(data_word(result, slot_offset + 8U) == memory.high);
					require_no_monitor(result);
				}
			}
		}
	}
	/* LDXP and STXP are baseline: the pair loop completes. */
	for (const bool wide : {false, true}) {
		const auto words = loop(
			load_pair_exclusive(wide, false, 3, 4, 1),
			{add_sub_immediate(true, false, false, 3, 3, 1),
			 add_sub_immediate(true, false, false, 4, 4, 2)},
			store_pair_exclusive(wide, false, 5, 3, 4, 1));
		const auto result = run_with(words, start(), {0x10, 0x20},
			data_pages, true, ReferenceRun::retry);
		require(result.v2.event == Event::system_call);
		require(result.v2.cpu.registers[5] == 0);
		require(data_word(result.v2, slot_offset, wide ? 8U : 4U) == 0x11U);
	}
}

[[nodiscard]] Result run_retrying(const std::vector<std::uint32_t> &words,
	arm64::CpuState cpu, Cells memory, 	const JitExecutorDiagnosticsOptions &options = {},
	std::size_t blocks = 512, bool stepped = false)
{
	Machine machine{next_generation++, words};
	machine.put_data64(slot_offset, memory.low);
	machine.put_data64(slot_offset + 8U, memory.high);
	auto executor = make_executor(0, options);
	executor.set_single_step(stepped);
	return run(executor, machine, cpu, blocks);
}

/* Either backend may need another attempt at the exclusive store. */
[[nodiscard]] Both both_retrying(const std::vector<std::uint32_t> &words,
				 const arm64::CpuState &cpu, Cells memory,
				 const JitExecutorDiagnosticsOptions &options,
				 std::size_t blocks = 512)
{
	Both pair{
		run_retrying(words, cpu, memory, {}, blocks),
		run_retrying(words, cpu, memory, options, blocks),
	};
	require_same(pair.reference, pair.v2, false);
	return pair;
}

/* CASP compares both halves: a mismatch in either alone swaps nothing, and
 * the registers of the compare pair take what the memory held, each half of
 * it, at both widths. */
void casp_with_one_half_different_swaps_nothing()
{
	for (const bool wide : {false, true}) {
		for (const bool low_differs : {false, true}) {
			const std::uint64_t low = wide ? 0x1111'2222'3333'4444ULL : 0x5555'6666ULL;
			const std::uint64_t high = wide ? 0x5555'6666'7777'8888ULL : 0x7777'8888ULL;
			const Cells memory = wide ? Cells{low, high} : Cells{(high << 32) | low, 0};
			auto cpu = start();
			cpu.registers[2] = low_differs ? low + 1U : low;
			cpu.registers[3] = low_differs ? high : high + 1U;
			cpu.registers[4] = 0xaaaa'bbbb'cccc'ddddULL;
			cpu.registers[5] = 0x1234'5678'9abc'def0ULL;
			const auto result = run_with(
				{casp(wide, false, false, 2, 4, 1), system_call}, cpu, memory);
			const auto &v2 = result.v2;
			require(v2.event == Event::system_call);
			require(v2.cpu.registers[2] == low);
			require(v2.cpu.registers[3] == high);
			require(v2.cpu.registers[4] == cpu.registers[4]);
			require(v2.cpu.registers[5] == cpu.registers[5]);
			require(data_word(v2, slot_offset, wide ? 8U : 4U) == low);
			require(data_word(v2, slot_offset + (wide ? 8U : 4U), wide ? 8U : 4U) == high);
			require_all_v2(v2);
		}
	}
}

/* CASP of memory it cannot use: an unmapped address, one not aligned across
 * a sixteen-byte block, a page the guest may not write (even where the
 * compare would fail: the access is a write). The fault is at the word, the
 * word before it retired, and the registers and the memory are the program's;
 * both backends report the same fault. */
void casp_of_unusable_memory_faults_at_the_word()
{
	const auto add = add_sub_immediate(true, false, false, 8, 8, 1);
	enum class Kind { unmapped, misaligned, read_only };
	for (const auto kind : {Kind::unmapped, Kind::misaligned, Kind::read_only}) {
		for (const bool wide : {false, true}) {
			for (const bool match : {false, true}) {
				const std::uint64_t low = wide ? 0x1111'2222'3333'4444ULL : 0x5555'6666ULL;
				const std::uint64_t high = wide ? 0x5555'6666'7777'8888ULL : 0x7777'8888ULL;
				const Cells memory = wide ? Cells{low, high} : Cells{(high << 32) | low, 0};
				auto cpu = start();
				cpu.registers[1] = kind == Kind::unmapped    ? unmapped
						   : kind == Kind::misaligned ? slot + 12U
									      : slot;
				cpu.registers[2] = match ? low : low + 1U;
				cpu.registers[3] = high;
				cpu.registers[4] = 0xaaaa'bbbb'cccc'ddddULL;
				cpu.registers[5] = 0x1234'5678'9abc'def0ULL;
				const auto result = run_with(
					{add, casp(wide, false, false, 2, 4, 1), system_call}, cpu, memory,
					data_pages, kind != Kind::read_only);
				const auto &v2 = result.v2;
				require(v2.event == Event::memory_fault);
				require(v2.cpu.pc == code_base + 4U);
				require(v2.executed == 1U);
				require(v2.cpu.registers[8] == cpu.registers[8] + 1U);
				for (unsigned index = 2; index < 6; ++index)
					require(v2.cpu.registers[index] == cpu.registers[index]);
				require(data_word(v2, slot_offset) == memory.low);
				require(data_word(v2, slot_offset + 8U) == memory.high);
				require(v2.fault_alignment == (kind == Kind::misaligned));
				if (kind != Kind::misaligned)
					require(v2.fault_access == uml::memory::Access::write);
				require(v2.fault_address == cpu.registers[1]);
				require_no_monitor(v2);
				require_all_v2(v2);
			}
		}
	}
}

/* The capped programs can fail anywhere in the first straight-line
 * attempt. A single vCPU owns the mapped slot and the successful store
 * publishes the data before the retry branch is reached. */
[[nodiscard]] Result relower_prefix(const std::vector<std::uint32_t> &words,
	arm64::CpuState cpu, Cells cells, std::size_t retired, bool pair)
{
	const auto store = pair ? 4U : 3U;
	require(retired <= store + 1U);
	Machine machine{next_generation++, words};
	machine.put_data64(slot_offset, cells.low);
	machine.put_data64(slot_offset + 8U, cells.high);
	if (retired >= 1)
		cpu.registers[8] += 1;
	if (retired >= 2) {
		cpu.registers[3] = cells.low;
		if (pair)
			cpu.registers[4] = cells.high;
	}
	if (retired >= 3) {
		if (pair)
			++cpu.registers[3];
		else
			cpu.registers[6] = cells.low + 1;
	}
	if (pair && retired >= 4)
		cpu.registers[4] += 2;
	if (retired > store) {
		cpu.registers[5] = 0;
		machine.put_data64(slot_offset, cells.low + 1);
		if (pair)
			machine.put_data64(slot_offset + 8U, cells.high + 2);
	}
	cpu.pc += 4U * retired;
	return {.event = Event::fatal, .executed = retired, .cpu = cpu,
		.data = machine.data(), .code = machine.code()};
}

/* The units of a fused run lowered again from a prefix of their words, down
 * to one word: the run is split, its pair is the unfused pair of the helper
 * (a terminal exit), and the program completes its pair once per pass, at
 * every builder capacity tested. The rows exercise both fused and split runs. */
void a_relower_that_splits_a_fused_run_completes_its_pair()
{
	const std::vector<std::uint32_t> scalar{
		add_sub_immediate(true, false, false, 8, 8, 1),
		load_exclusive(3, false, 3, 1),
		add_sub_immediate(true, false, false, 6, 3, 1),
		store_exclusive(3, false, 5, 6, 1),
		compare_branch(false, true, 5, -3),
		system_call};
	const std::vector<std::uint32_t> pair{
		add_sub_immediate(true, false, false, 8, 8, 1),
		load_pair_exclusive(true, false, 3, 4, 1),
		add_sub_immediate(true, false, false, 3, 3, 1),
		add_sub_immediate(true, false, false, 4, 4, 2),
		store_pair_exclusive(true, false, 5, 3, 4, 1),
		compare_branch(false, true, 5, -4),
		system_call};
	for (const auto *words : {&scalar, &pair}) {
		bool split_seen = false;
		bool fused_seen = false;
		for (const std::size_t limit :
		     {1U, 2U, 3U, 4U, 5U, 6U, 8U, 10U, 12U, 16U, 20U, 24U, 32U, 48U, 64U, 96U, 128U, 256U}) {
			auto cpu = start();
			cpu.registers[8] = 0;
			struct Recovery {
				std::uint64_t pc;
				v2::UnitMode mode;
			};
			std::optional<Recovery> recovery;
			const JitExecutorDiagnosticsOptions options{
				.v2_builder_words = limit,
				.after_v2_recovery_placement = [](void *context, void *,
								 std::uint64_t pc, bool tracked) {
					*static_cast<std::optional<Recovery> *>(context) = Recovery{
						pc, tracked ? v2::UnitMode::tracked : v2::UnitMode::unlinked};
				},
				.after_v2_recovery_placement_context = &recovery,
			};
			constexpr Cells cells{0x30, 0x40};
			const auto v2 = run_retrying(*words, cpu, cells, options);
			if (v2.event == Event::fatal) {
				require(v2.cpu.pc >= code_base &&
					(v2.cpu.pc - code_base) % 4U == 0);
				const auto index = (v2.cpu.pc - code_base) / 4U;
				require(index < words->size() && v2.executed == index,
					"the fatal dispatch charged instructions outside its prefix");
				require(recovery && recovery->pc == v2.cpu.pc,
					"no one-word recovery was attempted at the fatal PC");
				v2::UnitBuilder one;
				one.limit(limit, v2::UnitBuilder::maximum_sites);
				one.reset(v2.cpu.pc, 1, cpu.tbi_enabled, recovery->mode);
				v2::lower_unit(one, std::span{*words}.subspan(index, 1));
				require(one.exhausted(), "a valid one-word v2 unit was lost");

				require_same(relower_prefix(*words, cpu, cells, index, words == &pair),
					     v2);
				continue;
			}
			require_same(run_retrying(*words, cpu, cells),
				     v2, false);
			require(v2.event == Event::system_call);
			require(v2.cpu.registers[5] == 0);
			require(v2.cpu.registers[8] == 1);
			require(data_word(v2, slot_offset) == 0x31);
			if (words == &pair)
				require(data_word(v2, slot_offset + 8U) == 0x42);
			require_no_monitor(v2);
			const bool relowered = v2.v2_counts.prefix_relowers >= 1;
			split_seen = split_seen || (relowered && v2.v2_counts.terminals >= 1);
			fused_seen = fused_seen || (!relowered && v2.v2_counts.terminals == 0);
		}
		require(split_seen, "no size of the builder split the fused run");
		require(fused_seen, "no size of the builder kept the run fused");
	}
}

/* The cache recycled while units are linked: the links, the targets of the
 * indirect branches and the records of the stubs are dropped with the
 * units, and the units placed after it run the exclusives as the program
 * says, for a fused run and for a pair no run fuses, in a chain of sections
 * that each reach the next by a branch or by an indirect branch. */
void a_recycle_with_live_links_keeps_the_exclusives_correct()
{
	constexpr std::size_t sections = 24;
	const auto branch_next = std::uint32_t{0x1400'0001U};
	const auto address_of_next = std::uint32_t{0x1000'0049U}; /* adr x9, .+8 */
	const auto branch_x9 = std::uint32_t{0xd61f'0120U};       /* br x9 */
	for (const bool fused : {true, false}) {
		for (const bool indirect : {false, true}) {
			std::vector<std::uint32_t> words;
			for (std::size_t section = 0; section < sections; ++section) {
				words.push_back(load_exclusive(3, false, 3, 1));
				if (!fused)
					words.push_back(load_x(9, 7));
				words.push_back(add_sub_immediate(true, false, false, 6, 3, 1));
				words.push_back(store_exclusive(3, false, 5, 6, 1));
				words.push_back(compare_branch(false, true, 5, fused ? -3 : -4));
				if (indirect)
					words.insert(words.end(), {address_of_next, branch_x9});
				else
					words.push_back(branch_next);
			}
			words.push_back(system_call);
			const auto result = both_retrying(words, start(), {0x30, 0},
							  {.v2_unit_capacity = 5});
			const auto &v2 = result.v2;
			require(v2.event == Event::system_call);
			require(v2.cpu.registers[5] == 0);
			require(data_word(v2, slot_offset) == 0x30 + sections);
			require(v2.v2_counts.unit_pool_resets >= 1,
				"the table of units was never recycled");
			require(v2.v2_counts.links >= 1 || v2.v2_counts.indirect_trains >= 1,
				"no unit was linked before the recycle");
			require_no_monitor(v2);
		}
	}
}

/* UDF is the guest's illegal instruction at the word, with nothing retired
 * for it; the words before it retired. */
void udf_is_an_illegal_instruction_at_the_word()
{
	const auto add = add_sub_immediate(true, false, false, 8, 8, 1);
	for (const std::uint32_t udf : {0x0000'0000U, 0x0000'ffffU, 0x0000'1234U}) {
		for (unsigned before = 0; before < 3; ++before) {
			std::vector<std::uint32_t> words(before, add);
			words.push_back(udf);
			words.push_back(add);
			words.push_back(system_call);
			const auto result = run_with(words, start(), {1, 2});
			require(result.v2.event == Event::illegal_instruction);
			require(result.v2.cpu.pc == code_base + 4U * before);
			require(result.v2.executed == before);
			require(result.v2.cpu.registers[8] == initial_state().registers[8] + before);
		}
	}
}

/* A load-exclusive that follows other words begins the next unit, where the
 * run it begins is fused: the stop in front of it keeps the run native, and
 * the unit before it is what the words before it are. */
void a_load_exclusive_after_other_words_still_fuses_its_run()
{
	const std::vector<std::uint32_t> words{
		add_sub_immediate(true, false, false, 8, 8, 1),
		add_sub_immediate(true, false, false, 8, 8, 1),
		load_exclusive(3, false, 3, 1),
		add_sub_immediate(true, false, false, 6, 3, 1),
		store_exclusive(3, false, 5, 6, 1),
		compare_branch(false, true, 5, -3),
		system_call};
	Machine machine{next_generation++, words};
	machine.put_data64(slot_offset, 0x30);
	auto executor = make_executor();
	auto cpu = start();
	const auto result = run(executor, machine, cpu);
	require(result.event == Event::system_call);
	require(data_word(result, slot_offset) == 0x31);
	require(result.v2_counts.terminals == 0);
	require(executor.cache_validation_diagnostics().v2_exclusive_run_entries >= 1);
	require_all_v2(result);
}

/* Single-step: each dispatch retires one word, through every word of the loop
 * (including the dispatcher's exclusives), with exact state and retirement. */
void single_stepping_a_loop_with_exclusives_completes_it()
{
	const auto words = loop(load_exclusive(3, false, 3, 1),
				{add_sub_immediate(true, false, false, 3, 3, 1)},
				store_exclusive(3, false, 5, 3, 1));
	std::array<Result, 2> finals;
	Machine machine{next_generation++, words};
	machine.put_data64(slot_offset, 0x60);
	auto executor = make_executor();
	executor.set_single_step(true);
	auto cpu = start();
	StaticGuestMemory memory;
	require(executor.begin_execution(machine.generation(), cpu.pc));
	Result result;
	for (std::size_t dispatch = 0; dispatch < 200; ++dispatch) {
		std::size_t executed = 0;
		result.event = executor.run_block(cpu, memory, machine.generation(),
						  executed);
		result.executed += executed;
		/* One word of the program at a time. */
		require(executed == 1U);
		if (result.event != Event::continued)
			break;
	}
	executor.end_execution();
	result.cpu = cpu;
	result.data = machine.data();
	finals[1] = std::move(result);
	for (const auto &result : {finals[1]}) {
		require(result.event == Event::system_call);
		require(data_word(result, slot_offset) == 0x61);
		require(result.cpu.registers[5] == 0);
		require_no_monitor(result);
	}
	require(finals[1].executed == words.size());
	require(finals[1].cpu.registers[3] == 0x61U);
}

} // namespace

int main(int argc, char **argv)
{
	if (argc > 1)
		only_row = argv[1];
	const uml::testing::RuntimeTestRoute runtime_route;
	require(arm64::set_jit_cache_budget(256U * 1024U * 1024U, 2));
	require(jit_available() == 1);
	std::signal(SIGABRT, &report_row);
	ROW(every_scalar_exclusive_completes_a_pair_the_run_does_not_fuse);
	ROW(every_pair_exclusive_completes_a_pair_the_run_does_not_fuse);
	ROW(a_store_exclusive_with_no_reservation_fails);
	ROW(a_clrex_ends_the_reservation_and_clears_the_monitor);
	ROW(a_warm_pass_is_run_again_for_a_lost_store_and_nothing_else);
	ROW(the_words_before_an_exclusive_retire_and_it_ends_its_unit);
	ROW(the_faults_of_an_unfused_exclusive_are_reported_at_the_word);
	ROW(a_run_that_ends_between_the_pair_never_publishes_a_stale_store);
	ROW(a_signal_between_the_pair_loses_no_update);
	ROW(two_vcpus_contending_for_a_word_lose_no_update);
	ROW(casp_swaps_both_halves_in_every_register_mapping);
	ROW(casp_is_illegal_where_the_guest_has_no_lse);
	ROW(casp_with_one_half_different_swaps_nothing);
	ROW(casp_of_unusable_memory_faults_at_the_word);
	ROW(a_relower_that_splits_a_fused_run_completes_its_pair);
	ROW(a_recycle_with_live_links_keeps_the_exclusives_correct);
	ROW(udf_is_an_illegal_instruction_at_the_word);
	ROW(a_load_exclusive_after_other_words_still_fuses_its_run);
	ROW(single_stepping_a_loop_with_exclusives_completes_it);
	ROW(a_store_before_the_store_exclusive_keeps_the_first_attempt);
	ROW(a_store_before_a_casp_under_a_reservation_runs_tracked);
	if (rows_run == 0) {
		std::fprintf(stderr, "no row matches \"%s\"\n", only_row);
		return 1;
	}
	return 0;
}
