// SPDX-License-Identifier: GPL-2.0-or-later
#define UML_X86_64_SSE_LOOP_JIT 1
#include "cpu/x86_64/gadgets/program.hpp"
#include "cpu/x86_64/jit/fex_engine.hpp"
#include "cpu/x86_64/segments.hpp"
#include "cpu/x86_64/timestamp.hpp"
#include "fex_emitted_registers.hpp"
#include "platform/apple/host_features.hpp"
#include "x86_64_flat_memory.hpp"

#include <cinttypes>
#include <cstdio>
#include <string_view>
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

} // namespace

unsigned x86::timestamp_shift() noexcept
{
	return timestamp_shift_for(simulated_frequency);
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
	emitted.observe([&](std::uint64_t rip, const std::uint32_t *words,
				const std::vector<bool> &reached) {
		if (rip == rdtsc)
			count_counter_reads(words, reached, rdtsc_reads);
		else if (rip == rdtscp)
			count_counter_reads(words, reached, rdtscp_reads);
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

	/* RDTSC reads the counter without waiting for earlier instructions. RDTSCP
	 * waits, through the counter's self-synchronizing form or an ISB before
	 * the plain read, and the block of either holds exactly one read. */
	emitted.scan();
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
	return gadget_pass && jit_pass && handover_pass && emitted_pass ? 0 : 1;
}
