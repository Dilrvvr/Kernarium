// SPDX-License-Identifier: GPL-2.0-or-later
#define UML_X86_64_SSE_LOOP_JIT 1
#include "cpu/x86_64/gadgets/program.hpp"
#include "cpu/x86_64/jit/fex_engine.hpp"
#include "cpu/x86_64/segments.hpp"
#include "cpu/x86_64/timestamp.hpp"
#include "fex_emitted_registers.hpp"
#include "platform/apple/host_features.hpp"
#include "x86_64_flat_memory.hpp"

#include <algorithm>
#include <array>
#include <cinttypes>
#include <cstdio>
#include <map>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace {

namespace x86 = uml::cpu::x86_64;
namespace gadgets = x86::gadgets;

// Replaces the clock object in this test binary. The mrs in each engine
// still reads the real counter, so the interval can be checked from the host.
std::uint64_t simulated_frequency;

[[nodiscard]] std::uint64_t counter()
{
	std::uint64_t value{};
	asm volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(value) :: "memory");
	return value;
}

struct Sample {
	std::uint64_t before{};
	std::uint64_t after{};
	std::uint64_t timestamp{};
	bool retired{};
};

Sample sample(std::uint64_t address, unsigned instruction_size, auto run)
{
	x86::CpuState cpu{};
	cpu.segment_selectors = {0, 0x33, 0x2b, 0, 0, 0};
	(void)x86::enter_segments(cpu);
	cpu.gpr(x86::Register::rsp) = 0x3ff0;
	cpu.rip = address;
	const auto before = counter();
	const auto retired = run(cpu);
	const auto after = counter();
	const auto lo = cpu.gpr(x86::Register::rax);
	const auto hi = cpu.gpr(x86::Register::rdx);
	return {before, after, hi << 32 | lo, retired == 1 &&
		cpu.rip == address + instruction_size && lo == std::uint32_t(lo) &&
		hi == std::uint32_t(hi)};
}

bool check(const char *name, const Sample &first, const Sample &second, unsigned shift)
{
	const auto within = [shift](const Sample &r) {
		return r.retired && r.timestamp - (r.before << shift) <=
			((r.after - r.before) << shift);
	};
	const auto delta = second.timestamp - first.timestamp;
	const auto lower = (second.before - first.after) << shift;
	const auto upper = (second.after - first.before) << shift;
	const bool pass = within(first) && within(second) && delta != 0 &&
		delta >= lower && delta <= upper;
	std::printf("%s %s frequency=%" PRIu64 " shift=%u guest-delta=%" PRIu64
		" expected=[%" PRIu64 ",%" PRIu64 "]\n", pass ? "PASS" : "FAIL", name,
		simulated_frequency, shift, delta, lower, upper);
	return pass;
}

/* The counter reads in the blocks the JIT emits for the guest instruction at
 * one address: MRS from CNTVCT_EL0 and from CNTVCTSS_EL0, and how many of the
 * first have an ISB directly before them. */
struct CounterReads {
	unsigned plain{};
	unsigned ordered{};
	unsigned isb_before_plain{};
};

constexpr std::uint32_t isb_sy = 0xd5033fdfU;
constexpr std::uint32_t mrs_cntvct_el0 = 0xd53be040U;
constexpr std::uint32_t mrs_cntvctss_el0 = 0xd53be0c0U;

void count_counter_reads(const std::uint32_t *words, const std::vector<bool> &reached,
	CounterReads &reads)
{
	for (std::size_t index = 0; index < reached.size(); ++index) {
		if (!reached[index])
			continue;
		if ((words[index] & ~31U) == mrs_cntvct_el0) {
			++reads.plain;
			reads.isb_before_plain += index != 0U && words[index - 1U] == isb_sy;
		} else if ((words[index] & ~31U) == mrs_cntvctss_el0) {
			++reads.ordered;
		}
	}
}

/* A guest loop of reads that follow each other, as RDTSC or RDTSCP, whose
 * code ends at a SYSCALL with R10D at zero when every read was above the one
 * before it, in the pair and across the loop's back edge. The host counter
 * ticks every 42 ns at 24 MHz, so reads that are a few nanoseconds apart find
 * the same tick unless the translator makes each exceed the last. */
std::vector<std::uint8_t> counter_loop(bool first_with_aux, bool second_with_aux,
	std::uint32_t pairs)
{
	std::vector<std::uint8_t> code{0x45, 0x31, 0xc9, 0x41, 0xba, /* xor r9d, r9d; mov r10d, */
		static_cast<std::uint8_t>(pairs), static_cast<std::uint8_t>(pairs >> 8),
		static_cast<std::uint8_t>(pairs >> 16), static_cast<std::uint8_t>(pairs >> 24)};
	const auto top = code.size();
	std::vector<std::size_t> exits;
	const auto read = [&code](bool with_aux) {
		if (with_aux)
			code.insert(code.end(), {0x0f, 0x01, 0xf9}); /* rdtscp */
		else
			code.insert(code.end(), {0x0f, 0x31}); /* rdtsc */
		code.insert(code.end(), {0x48, 0xc1, 0xe2, 0x20, 0x48, 0x09, 0xd0}); /* shl rdx, 32; or rax, rdx */
	};
	const auto exit_unless_above = [&code, &exits](std::uint8_t modrm) {
		code.insert(code.end(), {0x49, 0x39, modrm, 0x73, 0}); /* cmp earlier, rax; jae end */
		exits.push_back(code.size() - 1);
	};
	read(first_with_aux);
	exit_unless_above(0xc1); /* cmp r9, rax: the read before this iteration */
	code.insert(code.end(), {0x49, 0x89, 0xc0}); /* mov r8, rax */
	read(second_with_aux);
	exit_unless_above(0xc0); /* cmp r8, rax: the read before it */
	code.insert(code.end(), {0x49, 0x89, 0xc1, 0x41, 0xff, 0xca, 0x75, 0}); /* mov r9, rax; dec r10d; jnz top */
	code.back() = static_cast<std::uint8_t>(top - code.size());
	for (const auto exit : exits)
		code[exit] = static_cast<std::uint8_t>(code.size() - (exit + 1));
	code.insert(code.end(), {0x0f, 0x05}); /* syscall */
	return code;
}

/* A guest loop whose every iteration reads the counter three times in one
 * block, before any branch, and compares the three reads afterwards and with the
 * last read of the iteration before, in the same way: its code ends at a SYSCALL
 * with R10D at zero when each read was above the one before it. A kind is
 * RDTSC or RDTSCP. */
std::vector<std::uint8_t> block_loop(const std::array<bool, 3> &with_aux, std::uint32_t rounds)
{
	std::vector<std::uint8_t> code{0x45, 0x31, 0xc9, 0x41, 0xba, /* xor r9d, r9d; mov r10d, */
		static_cast<std::uint8_t>(rounds), static_cast<std::uint8_t>(rounds >> 8),
		static_cast<std::uint8_t>(rounds >> 16), static_cast<std::uint8_t>(rounds >> 24)};
	const auto top = code.size();
	std::vector<std::size_t> exits;
	const auto read = [&code](bool aux) {
		if (aux)
			code.insert(code.end(), {0x0f, 0x01, 0xf9}); /* rdtscp */
		else
			code.insert(code.end(), {0x0f, 0x31}); /* rdtsc */
		code.insert(code.end(), {0x48, 0xc1, 0xe2, 0x20, 0x48, 0x09, 0xd0}); /* shl rdx, 32; or rax, rdx */
	};
	const auto exit_unless_above = [&code, &exits](std::initializer_list<std::uint8_t> compare) {
		code.insert(code.end(), compare); /* cmp earlier, later */
		code.insert(code.end(), {0x73, 0}); /* jae end */
		exits.push_back(code.size() - 1);
	};
	read(with_aux[0]);
	code.insert(code.end(), {0x49, 0x89, 0xc0}); /* mov r8, rax */
	read(with_aux[1]);
	code.insert(code.end(), {0x49, 0x89, 0xc3}); /* mov r11, rax */
	read(with_aux[2]);
	exit_unless_above({0x4d, 0x39, 0xd8}); /* cmp r8, r11 */
	exit_unless_above({0x49, 0x39, 0xc3}); /* cmp r11, rax */
	exit_unless_above({0x4d, 0x39, 0xc1}); /* cmp r9, r8: the last read of the iteration before */
	code.insert(code.end(), {0x49, 0x89, 0xc1, 0x41, 0xff, 0xca, 0x75, 0}); /* mov r9, rax; dec r10d; jnz top */
	code.back() = static_cast<std::uint8_t>(top - code.size());
	for (const auto exit : exits)
		code[exit] = static_cast<std::uint8_t>(code.size() - (exit + 1));
	code.insert(code.end(), {0x0f, 0x05}); /* syscall */
	return code;
}

/* The arm64 that a block emits for RDTSC and RDTSCP, run on chosen values.
 * The host counter and the frame's last value are inputs the guest cannot
 * set, so the arithmetic that keeps each read above the one before is checked
 * here, on the instructions the translator emitted; an instruction outside
 * the lowering and the moves around it fails the check. The run starts at the
 * first counter read and ends at the store after the last one. */
struct Slot {
	bool known{};
	unsigned frame{};
	unsigned offset{};
};

struct BlockRun {
	bool decoded{};
	/* Every store of the last value, in order, and how many had been made
	 * when each counter read ran. */
	std::vector<std::uint64_t> stored;
	std::vector<std::size_t> stores_before_read;
	Slot slot;
};

[[nodiscard]] BlockRun run_block(const std::vector<std::uint32_t> &words,
	const std::vector<std::uint64_t> &counters, std::uint64_t last)
{
	BlockRun run;
	std::uint64_t x[32]{};
	std::uint64_t memory = last;
	std::size_t index = 0;
	while (index < words.size() && (words[index] & ~31U) != mrs_cntvct_el0 &&
		(words[index] & ~31U) != mrs_cntvctss_el0)
		++index;
	std::size_t reads = 0;
	for (; index < words.size(); ++index) {
		const std::uint32_t word = words[index];
		const unsigned rd = word & 31U;
		const unsigned rn = (word >> 5) & 31U;
		const unsigned rm = (word >> 16) & 31U;
		const unsigned immr = (word >> 16) & 63U;
		const unsigned imms = (word >> 10) & 63U;
		const std::uint64_t imm12 = (word >> 10) & 0xfffU;
		const std::uint64_t imm = imm12 << (((word >> 22) & 1U) != 0U ? 12 : 0);
		if (word == isb_sy) {
			continue;
		} else if ((word & 0xffe0ffe0U) == 0x2a0003e0U) { // MOV w, w
			x[rd] = static_cast<std::uint32_t>(x[rm]);
		} else if ((word & 0xffe0ffe0U) == 0xaa0003e0U) { // MOV x, x
			x[rd] = x[rm];
		} else if ((word & 0xffe00000U) == 0xd2800000U && rd != 31U) { // MOVZ x
			x[rd] = (word >> 5) & 0xffffU;
		} else if ((word & 0xffc00000U) == 0xb9400000U && rd != 31U) {
			x[rd] = 0; // the word that says whether a read faults
		} else if ((word & 0x7f000000U) == 0x35000000U) { // CBNZ
			if (x[rd] != 0U)
				return {};
		} else if (rd == 31U && (word & 0xffc00000U) != 0xf9000000U) {
			return {};
		} else if ((word & ~31U) == mrs_cntvct_el0 || (word & ~31U) == mrs_cntvctss_el0) {
			if (reads == counters.size())
				return {};
			run.stores_before_read.push_back(run.stored.size());
			x[rd] = counters[reads++];
		} else if ((word & 0xffc00000U) == 0xd3400000U && imms != 63U && imms + 1U == immr &&
			rn != 31U) {
			x[rd] = x[rn] << (63U - imms); // LSL
		} else if ((word & 0xffc0fc00U) == 0x9340fc00U && rn != 31U) {
			x[rd] = static_cast<std::uint64_t>(static_cast<std::int64_t>(x[rn]) >> immr); // ASR
		} else if ((word & 0xffc0fc00U) == 0xd340fc00U && rn != 31U) {
			x[rd] = x[rn] >> immr; // LSR
		} else if ((word & 0xff800000U) == 0xd1000000U && rn != 31U) {
			x[rd] = x[rn] - imm;
		} else if ((word & 0xff800000U) == 0x91000000U && rn != 31U) {
			x[rd] = x[rn] + imm;
		} else if ((word & 0xffe0fc00U) == 0xcb000000U && rn != 31U && rm != 31U) {
			x[rd] = x[rn] - x[rm];
		} else if ((word & 0xffe0fc00U) == 0x8b000000U && rn != 31U && rm != 31U) {
			x[rd] = x[rn] + x[rm];
		} else if ((word & 0xffe0fc00U) == 0x8a200000U && rn != 31U && rm != 31U) {
			x[rd] = x[rn] & ~x[rm]; // BIC
		} else if ((word & 0xffe0fc00U) == 0x8a000000U && rn != 31U && rm != 31U) {
			x[rd] = x[rn] & x[rm]; // AND
		} else if ((word & 0xffc00000U) == 0xf9400000U && rd != 31U) { // LDR x
			if (!run.slot.known) {
				run.slot = {true, rn, static_cast<unsigned>(imm12)};
			} else if (rn != run.slot.frame || imm12 != run.slot.offset) {
				return {};
			}
			x[rd] = memory;
		} else if ((word & 0xffc00000U) == 0xf9000000U && run.slot.known && rd != 31U &&
			rn == run.slot.frame && imm12 == run.slot.offset) { // STR x
			memory = x[rd];
			run.stored.push_back(memory);
			if (reads == counters.size()) {
				run.decoded = true;
				return run;
			}
		} else {
			return {};
		}
	}
	return {};
}

/* The larger of the scaled counter and the last value plus one, for the pairs
 * where their true difference is within 2^63 in either direction. */
std::optional<std::uint64_t> larger(std::uint64_t scaled, __int128 last)
{
	constexpr unsigned __int128 half = static_cast<unsigned __int128>(1) << 63;
	const __int128 step = last + 1 - static_cast<__int128>(scaled);
	if (last < 0 || last > static_cast<__int128>(~std::uint64_t{}) - 1 ||
		step < -static_cast<__int128>(half) || step >= static_cast<__int128>(half))
		return std::nullopt;
	const std::uint64_t next = static_cast<std::uint64_t>(last) + 1;
	return next > scaled ? next : scaled;
}

/* A block of RDTSC and RDTSCP reads that follow each other: each stores a value
 * above the one before it, with that store made before the next counter
 * read. */
bool check_block(const char *name, const std::vector<std::uint32_t> &words, unsigned reads,
	unsigned shift)
{
	constexpr unsigned __int128 half = static_cast<unsigned __int128>(1) << 63;
	const std::uint64_t counters[] = {1, 2, (1ULL << 20) + 3, 0x123456789aULL,
		(1ULL << (62 - shift)) + 7, (1ULL << (63 - shift)) - 5, 1ULL << (63 - shift),
		(1ULL << (63 - shift)) + 1, ~std::uint64_t{} >> shift};
	const __int128 deltas[] = {-static_cast<__int128>(half) - 1, -static_cast<__int128>(half),
		-(static_cast<__int128>(1) << 62), -(static_cast<__int128>(1) << 40),
		-((static_cast<__int128>(1) << 32) + 3), -(static_cast<__int128>(1) << 31) - 1,
		-(static_cast<__int128>(1) << 31), -(static_cast<__int128>(1) << 31) + 1, -1000, -2, -1,
		0, 1, 7, (static_cast<__int128>(1) << 31) - 2, (static_cast<__int128>(1) << 31) - 1,
		static_cast<__int128>(1) << 31, (static_cast<__int128>(1) << 31) + 1,
		(static_cast<__int128>(1) << 32) + 5, static_cast<__int128>(1) << 40,
		static_cast<__int128>(1) << 62, static_cast<__int128>(half) - 2};
	/* How each counter after the first differs from the one before it: the
	 * same tick, the next, a long wait, and a counter that read lower. */
	const std::int64_t steps[][3] = {{0, 0, 0}, {0, 1, 0}, {1, 0, 1}, {1, 1, 1},
		{3, 1000, 1}, {-1, 0, 0}, {1000, -5, 2}, {0, 1LL << 32, 0}, {1LL << 40, -(1LL << 39), 7}};
	unsigned tested{};
	for (const auto counter_value : counters) {
		for (const auto &step : steps) {
			if (reads == 1U && &step != &steps[0])
				break;
			std::vector<std::uint64_t> values{counter_value};
			bool in_range = true;
			for (unsigned read = 1; read < reads && in_range; ++read) {
				const auto next = static_cast<__int128>(values.back()) + step[read - 1];
				in_range = next >= 0 && next <= static_cast<__int128>(~std::uint64_t{} >> shift);
				if (in_range)
					values.push_back(static_cast<std::uint64_t>(next));
			}
			if (!in_range)
				continue;
			for (const auto delta : deltas) {
				const __int128 first_last = static_cast<__int128>(values[0] << shift) + delta;
				std::vector<std::uint64_t> expected;
				__int128 last = first_last;
				bool valid = true;
				for (const auto value : values) {
					const auto next = larger(value << shift, last);
					valid = valid && next.has_value();
					if (!valid)
						break;
					expected.push_back(*next);
					last = *next;
				}
				if (!valid)
					continue;
				const auto result = run_block(words, values, static_cast<std::uint64_t>(first_last));
				++tested;
				bool ordered = result.decoded && result.stored == expected &&
					result.stores_before_read.size() == reads;
				for (std::size_t read = 0; ordered && read < reads; ++read)
					ordered = result.stores_before_read[read] == read;
				if (!ordered) {
					std::printf("FAIL JIT %s lowering %s: counter=%" PRIu64 " last=%" PRIu64
						" stores=%zu of %u first expected=%" PRIu64
						" stored=%" PRIu64 "\n", name,
						result.decoded ? "differs" : "not decoded", values[0],
						static_cast<std::uint64_t>(first_last),
						result.stored.size(), reads, expected.front(),
						result.stored.empty() ? 0 : result.stored.front());
					return false;
				}
			}
		}
	}
	std::printf("PASS JIT %s lowering returns the larger of the counter and the last value "
		"plus one: %u controlled sequences of %u read%s\n", name,
		tested, reads, reads == 1U ? "" : "s");
	return tested != 0;
}

} // namespace

unsigned x86::timestamp_shift() noexcept
{
	return timestamp_shift_for(simulated_frequency);
}

/* The gadget engine keeps the last value in the vCPU's state: a read returns
 * the larger of the scaled counter and that value plus one. Its reads differ
 * and increase within a block, from one dispatch to the next on one state, and
 * from chosen last values, whatever the counter does. */
bool check_gadget_reads(uml::test::x86_64_flat_memory::FlatMemory &memory, unsigned shift)
{
	using Register = x86::Register;
	/* RDTSC; SHL RDX, 32; OR RAX, RDX; MOV R8, RAX; RDTSC; SHL RDX, 32;
	 * OR RAX, RDX; SUB RAX, R8; SYSCALL: RAX is the second read less the first. */
	constexpr unsigned pair_address = 2048;
	const std::vector<std::uint8_t> pair{
		0x0f, 0x31, 0x48, 0xc1, 0xe2, 0x20, 0x48, 0x09, 0xd0, 0x49, 0x89, 0xc0,
		0x0f, 0x31, 0x48, 0xc1, 0xe2, 0x20, 0x48, 0x09, 0xd0, 0x4c, 0x29, 0xc0,
		0x0f, 0x05};
	/* One read, then SYSCALL: RAX is the read. */
	constexpr unsigned read_address = 2112;
	const std::vector<std::uint8_t> read{
		0x0f, 0x31, 0x48, 0xc1, 0xe2, 0x20, 0x48, 0x09, 0xd0, 0x0f, 0x05};
	/* RDTSCP; RDTSC; RDTSCP, each read left in R8, R9 and R10, and RCX in RBX
	 * (SYSCALL overwrites RCX). */
	constexpr unsigned three_address = 2176;
	const std::vector<std::uint8_t> three{
		0x0f, 0x01, 0xf9, 0x48, 0xc1, 0xe2, 0x20, 0x48, 0x09, 0xd0, 0x49, 0x89, 0xc0,
		0x0f, 0x31, 0x48, 0xc1, 0xe2, 0x20, 0x48, 0x09, 0xd0, 0x49, 0x89, 0xc1,
		0x0f, 0x01, 0xf9, 0x48, 0xc1, 0xe2, 0x20, 0x48, 0x09, 0xd0, 0x49, 0x89, 0xc2,
		0x48, 0x89, 0xcb, 0x0f, 0x05};
	const auto place = [&memory](unsigned address, const std::vector<std::uint8_t> &code) {
		for (std::size_t index = 0; index < code.size(); ++index)
			memory.load(address + index, {code[index]});
		return gadgets::build(memory, address, 64);
	};
	const auto pair_built = place(pair_address, pair);
	const auto read_built = place(read_address, read);
	const auto three_built = place(three_address, three);
	if (pair_built.status != gadgets::BuildStatus::built ||
		read_built.status != gadgets::BuildStatus::built ||
		three_built.status != gadgets::BuildStatus::built) {
		std::puts("FAIL gadgets could not build the timestamp programs");
		return false;
	}
	const auto fresh = [] {
		x86::CpuState cpu{};
		cpu.segment_selectors = {0, 0x33, 0x2b, 0, 0, 0};
		(void)x86::enter_segments(cpu);
		cpu.gpr(Register::rsp) = 0x3ff0;
		return cpu;
	};
	const auto run = [&memory](const gadgets::Program &program, x86::CpuState &cpu,
				unsigned address, std::size_t count) {
		cpu.rip = address;
		const auto result = gadgets::execute(program, cpu, memory, count + 8);
		return result.event == uml::cpu::EngineEvent::system_call &&
			result.retired_instructions == count;
	};
	bool pass = true;

	/* Two reads in one block, on a state that has not read and on one that has. */
	constexpr unsigned rounds = 100000;
	unsigned pairs_above = 0;
	auto continuing = fresh();
	for (unsigned round = 0; round < rounds; ++round) {
		auto cpu = fresh();
		auto &state = round % 2 == 0 ? cpu : continuing;
		const bool ran = run(pair_built.program, state, pair_address, 9);
		const auto difference = state.gpr(Register::rax);
		pairs_above += ran && difference >= 1 && difference < (std::uint64_t{1} << 40);
	}
	pass = pass && pairs_above == rounds;
	std::printf("%s gadgets two reads in one block differ and increase: %u of %u pairs\n",
		pairs_above == rounds ? "PASS" : "FAIL", pairs_above, rounds);

	/* One read to a dispatch, on one state: the reads are strictly increasing
	 * from one dispatch to the next. */
	unsigned dispatches_above = 0;
	auto vcpu = fresh();
	std::uint64_t previous{};
	for (unsigned round = 0; round < rounds; ++round) {
		const bool ran = run(read_built.program, vcpu, read_address, 4);
		const auto value = vcpu.gpr(Register::rax);
		dispatches_above += ran && value > previous;
		previous = value;
	}
	pass = pass && dispatches_above == rounds;
	std::printf("%s gadgets one read to a dispatch increases: %u of %u reads\n",
		dispatches_above == rounds ? "PASS" : "FAIL", dispatches_above, rounds);

	/* From chosen last values: far above any counter, a read returns the last
	 * value plus one, RDTSCP and RDTSC alike, and stores it. Near zero a read
	 * returns the counter. */
	bool chosen_pass = true;
	for (const std::uint64_t last : {std::uint64_t{1} << 62, std::uint64_t{1} << 63,
				~std::uint64_t{} - 3U}) {
		auto cpu = fresh();
		cpu.timestamp_last = last;
		cpu.gpr(Register::rbx) = 5;
		const bool ran = run(three_built.program, cpu, three_address, 14);
		const bool ok = ran && cpu.gpr(Register::r8) == last + 1U &&
			cpu.gpr(Register::r9) == last + 2U && cpu.gpr(Register::r10) == last + 3U &&
			cpu.timestamp_last == last + 3U && cpu.gpr(Register::rbx) == 0;
		chosen_pass = chosen_pass && ok;
		std::printf("%s gadgets reads from last value %" PRIx64 " return %" PRIx64
			", %" PRIx64 " and %" PRIx64 ", RCX zero\n", ok ? "PASS" : "FAIL", last,
			cpu.gpr(Register::r8), cpu.gpr(Register::r9), cpu.gpr(Register::r10));
	}
	for (const std::uint64_t last : {std::uint64_t{0}, std::uint64_t{1}, std::uint64_t{1000}}) {
		auto cpu = fresh();
		cpu.timestamp_last = last;
		const auto before = counter();
		const bool ran = run(three_built.program, cpu, three_address, 14);
		const auto after = counter();
		const auto r8 = cpu.gpr(Register::r8);
		const auto r9 = cpu.gpr(Register::r9);
		const auto r10 = cpu.gpr(Register::r10);
		const bool ok = ran && r8 - (before << shift) <= ((after - before) << shift) &&
			r9 > r8 && r10 > r9 && cpu.timestamp_last == r10;
		chosen_pass = chosen_pass && ok;
		std::printf("%s gadgets reads from last value %" PRIu64 " follow the counter and increase\n",
			ok ? "PASS" : "FAIL", last);
	}
	pass = pass && chosen_pass;

	/* A read that raises #GP under PR_SET_TSC leaves the last value alone. */
	auto disabled = fresh();
	disabled.timestamp_faults = true;
	disabled.timestamp_last = 77;
	disabled.rip = read_address;
	const auto faulted = gadgets::execute(read_built.program, disabled, memory, 4);
	const bool fault_pass = faulted.event == uml::cpu::EngineEvent::general_protection &&
		disabled.timestamp_last == 77;
	std::printf("%s gadgets a faulting read leaves the last value alone\n",
		fault_pass ? "PASS" : "FAIL");
	return pass && fault_pass;
}

int main(int argc, char **argv)
{
	if (argc != 2)
		return 1;
	const auto argument = std::string_view{argv[1]};
	unsigned expected_shift{};
	if (argument == "24000000") {
		simulated_frequency = 24'000'000;
		expected_shift = 6;
	} else if (argument == "1000000000") {
		simulated_frequency = 1'000'000'000;
	} else {
		return 1;
	}

	/* Neither is at address 0: the emitted-code scan names a block by its
	 * guest address and takes zero for none. */
	constexpr unsigned rdtsc = 32;
	constexpr unsigned after_rdtsc = 2;
	constexpr unsigned rdtscp = 16;
	constexpr unsigned after_rdtscp = 3;
	uml::test::x86_64_flat_memory::FlatMemory memory;
	memory.load(rdtsc, {0x0f, 0x31, 0xf4}); // RDTSC; HLT
	memory.load(rdtscp, {0x0f, 0x01, 0xf9, 0xf4}); // RDTSCP; HLT
	/* Reads that follow each other in one block, by the instructions they are
	 * made of, and the blocks a branch makes of the reads around it: each
	 * block is one translated unit that starts at `unit`. The code stands
	 * above the gadget rows' programs, which take the addresses from 2048. */
	struct Unit {
		const char *name;
		unsigned address;
		unsigned reads;
	};
	struct Code {
		unsigned address;
		std::vector<std::uint8_t> bytes;
	};
	const std::vector<Unit> units{
		{"three RDTSC", 2560, 3},
		{"RDTSC RDTSCP RDTSC", 2624, 3},
		{"RDTSCP RDTSCP", 2688, 2},
		{"RDTSC between moves", 2752, 3},
		/* test ebx, ebx; jz skip; rdtsc; skip: rdtsc; syscall: the fall-through
		 * block holds two reads, the branch target one. */
		{"RDTSC RDTSC behind a branch", 2820, 2},
		{"RDTSC at a branch target", 2822, 1},
		/* rdtsc; test ebx, ebx; jz next; next: rdtsc; syscall */
		{"RDTSC before a branch", 2880, 1},
		{"RDTSC after a branch", 2886, 1},
	};
	const std::vector<Code> codes{
		{2560, {0x0f, 0x31, 0x0f, 0x31, 0x0f, 0x31, 0x0f, 0x05}},
		{2624, {0x0f, 0x31, 0x0f, 0x01, 0xf9, 0x0f, 0x31, 0x0f, 0x05}},
		{2688, {0x0f, 0x01, 0xf9, 0x0f, 0x01, 0xf9, 0x0f, 0x05}},
		/* rdtsc; mov r8, rax; rdtsc; mov r9, rax; rdtsc; syscall */
		{2752, {0x0f, 0x31, 0x49, 0x89, 0xc0, 0x0f, 0x31, 0x49, 0x89, 0xc1, 0x0f, 0x31, 0x0f, 0x05}},
		{2816, {0x85, 0xdb, 0x74, 0x02, 0x0f, 0x31, 0x0f, 0x31, 0x0f, 0x05}},
		{2880, {0x0f, 0x31, 0x85, 0xdb, 0x74, 0x00, 0x0f, 0x31, 0x0f, 0x05}},
	};
	for (const auto &code : codes)
		for (std::size_t index = 0; index < code.bytes.size(); ++index)
			memory.load(code.address + index, {code.bytes[index]});
	const auto gadget_tsc = gadgets::build(memory, rdtsc, 1);
	const auto gadget_tscp = gadgets::build(memory, rdtscp, 1);
	if (gadget_tsc.status != gadgets::BuildStatus::built ||
		gadget_tscp.status != gadgets::BuildStatus::built) {
		std::puts("FAIL gadgets could not build RDTSC/RDTSCP");
		return 1;
	}
	const auto run_gadgets = [&](const gadgets::Program &program, x86::CpuState &cpu) {
		return gadgets::execute(program, cpu, memory, 1).retired_instructions;
	};
	const auto gadget_first = sample(rdtsc, after_rdtsc, [&](auto &cpu) {
		return run_gadgets(gadget_tsc.program, cpu);
	});
	const auto gadget_second = sample(rdtscp, after_rdtscp, [&](auto &cpu) {
		return run_gadgets(gadget_tscp.program, cpu);
	});
	const auto gadget_pass = check("gadgets", gadget_first, gadget_second, expected_shift);
	const auto gadget_reads_pass = check_gadget_reads(memory, expected_shift);

	const auto &host = uml::platform::apple::probed_host_capabilities();
	x86::jit::FexEngine engine{host};
	/* The engine installs FEXCore's executable-memory hooks with its first
	 * address space; wrap them, and run from a second space, whose code
	 * buffer they see. */
	engine.apply_changes(1, x86::ExecutionMode::long64,
		{.mapping_sequence = 1, .code_sequence = 1}, false);
	uml::testing::fex::EmittedRegisterScan::install();
	constexpr unsigned long generation = 2;
	engine.apply_changes(generation, x86::ExecutionMode::long64,
		{.mapping_sequence = 1, .code_sequence = 1}, false);
	uml::testing::fex::EmittedRegisterScan emitted;
	CounterReads rdtsc_reads;
	CounterReads rdtscp_reads;
	std::vector<std::uint32_t> rdtsc_words;
	std::vector<std::uint32_t> rdtscp_words;
	std::map<std::uint64_t, std::vector<std::uint32_t>> block_words;
	emitted.observe([&](std::uint64_t rip, const std::uint32_t *words,
				const std::vector<bool> &reached) {
		if (rip == rdtsc) {
			count_counter_reads(words, reached, rdtsc_reads);
			rdtsc_words.assign(words, words + reached.size());
		} else if (rip == rdtscp) {
			count_counter_reads(words, reached, rdtscp_reads);
			rdtscp_words.assign(words, words + reached.size());
		} else if (rip >= 2560U && rip < 4096U) {
			block_words[rip].assign(words, words + reached.size());
		}
	});
	const auto run_jit = [&](x86::CpuState &cpu) {
		return engine.run(cpu, memory, {.generation = generation, .instruction_budget = 1,
			.orders_stores = false, .single_instruction = true})
			.execution.retired_instructions;
	};
	const auto jit_first = sample(rdtsc, after_rdtsc, run_jit);
	const auto jit_second = sample(rdtscp, after_rdtscp, run_jit);
	const auto jit_pass = check("JIT", jit_first, jit_second, expected_shift);
	const auto handover_pass = check("gadgets to JIT", gadget_second, jit_first, expected_shift);

	/* Run the reads that follow each other, each from a thread with a
	 * ready frame, so that their translations are placed before the scan. */
	const auto run_to_syscall = [&](unsigned address, std::uint64_t ebx) {
		x86::CpuState cpu{};
		cpu.segment_selectors = {0, 0x33, 0x2b, 0, 0, 0};
		(void)x86::enter_segments(cpu);
		cpu.gpr(x86::Register::rsp) = 0x3ff0;
		cpu.gpr(x86::Register::rbx) = ebx;
		cpu.rip = address;
		const auto result = engine.run(cpu, memory, {.generation = generation,
			.instruction_budget = 16, .orders_stores = false}).execution;
		return result.reason == uml::cpu::ExitReason::system_call;
	};
	bool translated_pass = true;
	for (const auto &code : codes)
		for (const std::uint64_t ebx : {0ULL, 1ULL})
			translated_pass = run_to_syscall(code.address, ebx) && translated_pass;
	emitted.scan();
	/* RDTSC reads the counter without waiting for earlier instructions. RDTSCP
	 * waits, through the counter's self-synchronizing form or an ISB before
	 * the plain read, and the block of either holds exactly one read. */
	const bool rdtsc_unordered = rdtsc_reads.plain == 1U && rdtsc_reads.ordered == 0U &&
		rdtsc_reads.isb_before_plain == 0U;
	const bool rdtscp_ordered = rdtscp_reads.plain + rdtscp_reads.ordered == 1U &&
		rdtscp_reads.plain == rdtscp_reads.isb_before_plain;
	const bool emitted_pass = rdtsc_unordered && rdtscp_ordered && emitted.passed();
	std::printf("%s JIT counter reads rdtsc plain=%u ordered=%u isb=%u rdtscp plain=%u "
		"ordered=%u isb=%u emitted-registers %s\n",
		emitted_pass ? "PASS" : "FAIL", rdtsc_reads.plain, rdtsc_reads.ordered,
		rdtsc_reads.isb_before_plain, rdtscp_reads.plain, rdtscp_reads.ordered,
		rdtscp_reads.isb_before_plain, emitted.summary().c_str());
	/* Each block of reads: every read above the one before it, and its store
	 * made before the next counter read. */
	bool lowering_pass = translated_pass && check_block("rdtsc", rdtsc_words, 1, expected_shift) &&
		check_block("rdtscp", rdtscp_words, 1, expected_shift);
	for (const auto &unit : units) {
		const bool have = block_words.contains(unit.address);
		if (!have)
			std::printf("FAIL JIT %s: no translated block at %u\n", unit.name, unit.address);
		lowering_pass = have &&
			check_block(unit.name, block_words[unit.address], unit.reads, expected_shift) &&
			lowering_pass;
	}

	/* The JIT's reads on one thread increase, wherever the counter ticks. */
	constexpr std::uint32_t loop_pairs = 20000;
	/* Each loop at its own address, so that none meets a translation of another. */
	unsigned loop_address = 4096;
	bool increasing_pass = true;
	const auto run_loop = [&](const std::vector<std::uint8_t> &code, std::uint32_t rounds,
				std::size_t instructions_per_round) {
		for (std::size_t index = 0; index < code.size(); ++index)
			memory.load(loop_address + index, {code[index]});
		x86::CpuState cpu{};
		cpu.segment_selectors = {0, 0x33, 0x2b, 0, 0, 0};
		(void)x86::enter_segments(cpu);
		cpu.gpr(x86::Register::rsp) = 0x3ff0;
		cpu.rip = loop_address;
		/* A dispatch ends after at most 64 Ki instructions; the loop resumes. */
		uml::cpu::ExecutionResult result{};
		for (unsigned dispatch = 0; dispatch < 64; ++dispatch) {
			result = engine.run(cpu, memory, {.generation = generation,
				.instruction_budget = std::size_t{rounds} * instructions_per_round + 16,
				.orders_stores = false}).execution;
			if (result.reason != uml::cpu::ExitReason::instruction_budget)
				break;
		}
		loop_address += 128;
		return std::pair{result.reason == uml::cpu::ExitReason::system_call,
			cpu.gpr(x86::Register::r10)};
	};
	for (const auto [first_with_aux, second_with_aux] :
		{std::pair{false, false}, std::pair{true, true}, std::pair{false, true}}) {
		const auto [ended, left] = run_loop(counter_loop(first_with_aux, second_with_aux, loop_pairs),
			loop_pairs, 16);
		const bool pass = ended && left == 0;
		std::printf("%s JIT reads %s then %s increase: %" PRIu64 " of %u pairs\n",
			pass ? "PASS" : "FAIL", first_with_aux ? "rdtscp" : "rdtsc",
			second_with_aux ? "rdtscp" : "rdtsc", loop_pairs - left, loop_pairs);
		increasing_pass = increasing_pass && pass;
	}
	/* Three reads in one block, each above the one before it and the first
	 * above the last read of the iteration before. */
	for (const auto &kinds : {std::array{false, false, false}, std::array{true, true, true},
		std::array{false, true, false}, std::array{true, false, true}}) {
		const auto [ended, left] = run_loop(block_loop(kinds, loop_pairs), loop_pairs, 24);
		const bool pass = ended && left == 0;
		std::printf("%s JIT three reads in one block %s%s%s increase: %" PRIu64 " of %u rounds\n",
			pass ? "PASS" : "FAIL", kinds[0] ? "rdtscp " : "rdtsc ", kinds[1] ? "rdtscp " : "rdtsc ",
			kinds[2] ? "rdtscp" : "rdtsc", loop_pairs - left, loop_pairs);
		increasing_pass = increasing_pass && pass;
	}
	/* A frame that has not read before starts from zero. Two reads one after
	 * the other in one block must not return the same value, which the host
	 * counter would give for reads in one tick. The size of the difference
	 * depends on the host's timing, so the lowering's arithmetic is checked
	 * on chosen values above. */
	const std::vector<std::uint8_t> back_to_back{
		0x0f, 0x31, 0x48, 0xc1, 0xe2, 0x20, 0x48, 0x09, 0xd0, 0x49, 0x89, 0xc0, /* rdtsc; shl rdx, 32; or rax, rdx; mov r8, rax */
		0x0f, 0x31, 0x48, 0xc1, 0xe2, 0x20, 0x48, 0x09, 0xd0, 0x4c, 0x29, 0xc0, /* rdtsc; shl rdx, 32; or rax, rdx; sub rax, r8 */
		0x0f, 0x05}; /* syscall */
	constexpr unsigned back_to_back_address = 1024;
	for (std::size_t index = 0; index < back_to_back.size(); ++index)
		memory.load(back_to_back_address + index, {back_to_back[index]});
	constexpr unsigned fresh_frames = 12;
	bool fresh_ran = true;
	std::uint64_t least_difference = ~std::uint64_t{};
	for (unsigned frame = 0; frame < fresh_frames; ++frame) {
		const unsigned long fresh_generation = generation + 1 + frame;
		engine.apply_changes(fresh_generation, x86::ExecutionMode::long64,
			{.mapping_sequence = 1, .code_sequence = 1}, false);
		x86::CpuState cpu{};
		cpu.segment_selectors = {0, 0x33, 0x2b, 0, 0, 0};
		(void)x86::enter_segments(cpu);
		cpu.gpr(x86::Register::rsp) = 0x3ff0;
		cpu.rip = back_to_back_address;
		const auto result = engine.run(cpu, memory, {.generation = fresh_generation,
			.instruction_budget = 16, .orders_stores = false}).execution;
		fresh_ran = fresh_ran && result.reason == uml::cpu::ExitReason::system_call;
		least_difference = std::min(least_difference, cpu.gpr(x86::Register::rax));
	}
	const bool fresh_pass = fresh_ran && least_difference != 0;
	std::printf("%s JIT back-to-back reads of fresh frames: least difference %" PRIu64
		" of %u, none equal\n", fresh_pass ? "PASS" : "FAIL", least_difference,
		fresh_frames);
	return gadget_pass && gadget_reads_pass && jit_pass && handover_pass && emitted_pass && lowering_pass &&
		increasing_pass && fresh_pass ? 0 : 1;
}
