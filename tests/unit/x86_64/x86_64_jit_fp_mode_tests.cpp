// SPDX-License-Identifier: GPL-2.0-or-later
/* The check after an instruction that may change the floating-point mode.
 * The translation of a space knows the mode it was made for (DAZ, FTZ, the
 * unmasked SIMD and x87 exceptions, RFLAGS.AC), and LDMXCSR or POPF ends the
 * dispatch exactly when the mode it leaves is another one: after the
 * instruction retired, at the next one. Loading the mode the space already
 * has must not end it, and loading any other must, for every mode, including
 * those whose bits are no single run (DAZ with an unmasked invalid operation,
 * say) and so cannot be the immediate of the instruction that compares them.
 * A check that exits when it need not wastes a dispatch; one that does not
 * when it must goes on running code made for another mode. */
#include "cpu/execution_types.hpp"
#include "cpu/x86_64/cpu_state.hpp"
#include "cpu/x86_64/jit/fex_engine.hpp"
#include "platform/apple/host_features.hpp"
#include "jit_flat_memory.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {

namespace x86 = uml::cpu::x86_64;

constexpr std::uint64_t code_base = 0x400000;
constexpr std::uint64_t operand = 0x500000;
// The programs, each at its own address in the one executable page.
constexpr std::uint64_t ldmxcsr_at = code_base;
constexpr std::uint64_t popf_clearing_at = code_base + 0x100;
constexpr std::uint64_t popf_keeping_at = code_base + 0x200;

constexpr std::uint32_t denormals_are_zero = 1U << 6;
constexpr std::uint32_t flush_to_zero = 1U << 15;
// The mask bits of MXCSR: invalid operation, denormal, divide by zero,
// overflow, underflow, precision.
constexpr std::uint32_t invalid_operation_masked = 1U << 7;
constexpr std::uint32_t denormal_masked = 1U << 8;
constexpr std::uint32_t zero_divide_masked = 1U << 9;
constexpr std::uint32_t overflow_masked = 1U << 10;
constexpr std::uint32_t underflow_masked = 1U << 11;
constexpr std::uint32_t precision_masked = 1U << 12;
constexpr std::uint16_t x87_invalid_operation_masked = 1U << 0;
constexpr std::uint64_t alignment_check = 1ULL << 18;

/* The parts of a mode that MXCSR holds: DAZ, FTZ, and which checks the
 * unmasked exceptions ask for (none; the invalid operation, one a value
 * shows; the precision, one only a computation shows). */
constexpr unsigned part_count = 12;
constexpr unsigned checks_of(unsigned part) { return part >> 2; }

/* An MXCSR of `part`. `other_bits` unmasks other exceptions of the same
 * kind (divide by zero and overflow, which a value shows; denormal and
 * underflow, which a computation shows): the same mode by other means. */
constexpr std::uint32_t mxcsr_of(unsigned part, bool other_bits = false)
{
	std::uint32_t mxcsr = 0x1f80;
	if ((part & 1U) != 0)
		mxcsr |= denormals_are_zero;
	if ((part & 2U) != 0)
		mxcsr |= flush_to_zero;
	if (checks_of(part) == 1)
		mxcsr &= ~(other_bits ? zero_divide_masked | overflow_masked :
			invalid_operation_masked);
	if (checks_of(part) == 2)
		mxcsr &= ~(other_bits ? denormal_masked | underflow_masked :
			precision_masked);
	return mxcsr;
}

struct Machine final {
	uml::testing::FlatMemory memory;
	std::byte *data{};
	x86::jit::FexEngine engine;

	explicit Machine(const uml::platform::HostCapabilities &host)
		: engine{host}
	{
		std::byte *const code = memory.add_region(code_base, 4096, true);
		data = memory.add_region(operand, 4096, false);
		// LDMXCSR [0x500000] (the operand), MOV EAX, 1, SYSCALL.
		const std::uint8_t load[] = {0x0f, 0xae, 0x14, 0x25, 0x00, 0x00,
			0x50, 0x00, 0xb8, 0x01, 0x00, 0x00, 0x00, 0x0f, 0x05};
		// PUSH 2, POPFQ: RFLAGS with AC clear, MOV EAX, 1, SYSCALL.
		const std::uint8_t clear[] = {0x6a, 0x02, 0x9d, 0xb8, 0x01, 0x00,
			0x00, 0x00, 0x0f, 0x05};
		// PUSH 0x40202, POPFQ: RFLAGS with AC set, MOV EAX, 1, SYSCALL.
		const std::uint8_t keep[] = {0x68, 0x02, 0x02, 0x04, 0x00, 0x9d,
			0xb8, 0x01, 0x00, 0x00, 0x00, 0x0f, 0x05};
		std::memcpy(code + (ldmxcsr_at - code_base), load, sizeof load);
		std::memcpy(code + (popf_clearing_at - code_base), clear, sizeof clear);
		std::memcpy(code + (popf_keeping_at - code_base), keep, sizeof keep);
		engine.apply_changes(1, x86::ExecutionMode::long64,
			{.mapping_sequence = 1, .code_sequence = 1}, false);
	}

	/* `state` runs once, with room on a stack. */
	uml::cpu::ExecutionResult run(x86::CpuState &state)
	{
		state.gpr(x86::Register::rsp) = operand + 0x800;
		uml::cpu::InterruptToken interrupt{};
		return engine.run(state, memory, {
			.generation = 1,
			.instruction_budget = 1000,
			.execution_context = nullptr,
			.interrupt = &interrupt,
			.orders_stores = false,
		}).execution;
	}
};

/* A state in the mode of `part`, x87 with an unmasked exception or not, and
 * RFLAGS.AC or not. */
x86::CpuState state_in(unsigned part, bool x87, bool alignment,
	std::uint64_t rip)
{
	x86::CpuState state{};
	state.rip = rip;
	state.rflags = 0x202 | (alignment ? alignment_check : 0);
	state.mxcsr = mxcsr_of(part);
	state.x87_control = x87 ? static_cast<std::uint16_t>(
		0x037f & ~x87_invalid_operation_masked) : 0x037f;
	return state;
}

/* What one kind of case found: how many ran, and how many went wrong. */
struct Tally final {
	const char *what;
	unsigned cases{};
	unsigned needless{}; // a dispatch ended that need not have
	unsigned missed{};   // a dispatch went on that must have ended
	unsigned elsewhere{}; // ended, but not as the instruction's exit does

	[[nodiscard]] unsigned failures() const
	{
		return needless + missed + elsewhere;
	}
};

unsigned printed = 0;

void report(const Tally &tally, const char *kind, std::uint32_t mxcsr,
	const x86::CpuState &state, const uml::cpu::ExecutionResult &result)
{
	if (printed++ >= 12)
		return;
	std::printf("FAIL %s: %s, space MXCSR %#x (x87 %d, AC %d): reason %d, "
		    "retired %llu, rip %#llx\n",
		tally.what, kind, mxcsr, state.x87_control != 0x037f,
		(state.rflags & alignment_check) != 0,
		static_cast<int>(result.reason),
		static_cast<unsigned long long>(result.retired_instructions),
		static_cast<unsigned long long>(state.rip));
}

/* The program ran to its SYSCALL: `retired` instructions. */
void expect_no_exit(Tally &tally, std::uint32_t mxcsr, x86::CpuState &state,
	const uml::cpu::ExecutionResult &result, std::uint64_t retired)
{
	++tally.cases;
	if (result.reason == uml::cpu::ExitReason::system_call &&
	    result.retired_instructions == retired &&
	    state.gpr(x86::Register::rax) == 1)
		return;
	++tally.needless;
	report(tally, "ended the dispatch", mxcsr, state, result);
}

/* The dispatch ended after `retired` instructions, at `next`. */
bool expect_exit(Tally &tally, std::uint32_t mxcsr, x86::CpuState &state,
	const uml::cpu::ExecutionResult &result, std::uint64_t retired,
	std::uint64_t next)
{
	++tally.cases;
	if (result.reason == uml::cpu::ExitReason::system_call) {
		++tally.missed;
		report(tally, "went on in the old mode", mxcsr, state, result);
		return false;
	}
	if (result.reason == uml::cpu::ExitReason::instruction_budget &&
	    result.retired_instructions == retired && state.rip == next)
		return true;
	++tally.elsewhere;
	report(tally, "ended elsewhere", mxcsr, state, result);
	return false;
}

} // namespace

int main()
{
	const auto &host = uml::platform::apple::probed_host_capabilities();
	if (!x86::jit::fex_engine_available(host)) {
		std::puts("SKIP the x86-64 JIT cannot run on this host");
		return 0;
	}
	Machine machine{host};
	Tally same{"LDMXCSR of the space's mode"};
	Tally other{"LDMXCSR of another mode"};
	Tally alias{"LDMXCSR of the space's mode by other exceptions"};
	Tally popf_clears{"POPF clearing AC"};
	Tally popf_keeps{"POPF keeping AC"};

	// LDMXCSR in the space of every mode (a part of MXCSR, x87 and AC; the
	// one of no check at all among them) loads each of the 12 parts.
	for (unsigned space_part = 0; space_part != part_count; ++space_part) {
		for (unsigned xa = 0; xa != 4; ++xa) {
			const bool x87 = (xa & 1U) != 0;
			const bool alignment = (xa & 2U) != 0;
			const std::uint32_t own = mxcsr_of(space_part);
			for (unsigned loaded = 0; loaded != part_count; ++loaded) {
				const std::uint32_t mxcsr = mxcsr_of(loaded);
				std::memcpy(machine.data, &mxcsr, sizeof mxcsr);
				auto state = state_in(space_part, x87, alignment, ldmxcsr_at);
				const auto result = machine.run(state);
				if (loaded == space_part) {
					expect_no_exit(same, own, state, result, 3);
					continue;
				}
				// The instruction retired, its value in the state.
				if (expect_exit(other, own, state, result, 1,
					    ldmxcsr_at + 8) &&
				    state.mxcsr != mxcsr) {
					++other.elsewhere;
					report(other, "left its MXCSR out", own, state, result);
				}
			}
			// The same mode through other exceptions ends nothing.
			if (checks_of(space_part) == 0)
				continue;
			const std::uint32_t mxcsr = mxcsr_of(space_part, true);
			std::memcpy(machine.data, &mxcsr, sizeof mxcsr);
			auto state = state_in(space_part, x87, alignment, ldmxcsr_at);
			const auto result = machine.run(state);
			expect_no_exit(alias, own, state, result, 3);
		}
	}

	// POPF in the space of DAZ with AC clears AC, or keeps it.
	{
		auto state = state_in(1, false, true, popf_clearing_at);
		const auto result = machine.run(state);
		if (expect_exit(popf_clears, mxcsr_of(1), state, result, 2,
			    popf_clearing_at + 3) &&
		    (state.rflags & alignment_check) != 0) {
			++popf_clears.elsewhere;
			report(popf_clears, "left AC set", mxcsr_of(1), state, result);
		}
	}
	{
		auto state = state_in(1, false, true, popf_keeping_at);
		const auto result = machine.run(state);
		expect_no_exit(popf_keeps, mxcsr_of(1), state, result, 4);
	}

	unsigned cases = 0;
	unsigned failures = 0;
	for (const Tally *tally : {&same, &other, &alias, &popf_clears, &popf_keeps}) {
		std::printf("%s: %u cases, %u ended needlessly, %u went on, %u ended "
			    "elsewhere\n",
			tally->what, tally->cases, tally->needless, tally->missed,
			tally->elsewhere);
		cases += tally->cases;
		failures += tally->failures();
	}
	std::printf("floating-point mode guest checks: %u, failures: %u\n", cases,
		failures);
	return failures == 0 && cases != 0 ? 0 : 1;
}
