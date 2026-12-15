// SPDX-License-Identifier: GPL-2.0-or-later
#define UML_X86_64_SSE_LOOP_JIT 1
#include "cpu/execution_types.hpp"
#include "cpu/x86_64/jit/fex_engine.hpp"
#include "cpu/x86_64/segments.hpp"
#include "platform/apple/host_features.hpp"
#include "x86_64_cpuid_cases.hpp"
#include "x86_64_flat_memory.hpp"

#include <cstdio>

int main()
{
	namespace x86 = uml::cpu::x86_64;
	namespace probe = uml::test::x86_64_cpuid;
	const auto &host = uml::platform::apple::probed_host_capabilities();
	if (!x86::jit::fex_engine_available(host)) {
		std::puts("SKIP the x86-64 JIT cannot run on this host");
		return 0;
	}

	uml::test::x86_64_flat_memory::FlatMemory memory;
	// CPUID ends the dispatch before the next instruction executes.
	memory.load(0, {0x0f, 0xa2, 0x90});
	x86::jit::FexEngine engine{host};
	engine.apply_changes(1, x86::ExecutionMode::long64,
		{.mapping_sequence = 1, .code_sequence = 1}, false);

	unsigned checked = 0;
	unsigned failures = 0;
	probe::for_each_query([&](std::uint32_t leaf, std::uint32_t subleaf) {
		const auto want = probe::expected(leaf, subleaf);
		for (const auto flags : probe::input_flags) {
			x86::CpuState state{};
			state.segment_selectors = {0, 0x33, 0x2b, 0, 0, 0};
			(void)x86::enter_segments(state);
			state.gpr(x86::Register::rsp) = 0x3ff0;
			probe::seed(state, leaf, subleaf, flags);
			uml::cpu::InterruptToken interrupt{};
			const auto result = engine.run(state, memory, {
				.generation = 1,
				.instruction_budget = 1000,
				.execution_context = nullptr,
				.interrupt = &interrupt,
				.orders_stores = false,
			});
			++checked;
			if (!result.serialized || result.execution.retired_instructions != 1 ||
			    state.rip != 2 || want != x86::cpuid(leaf, subleaf) ||
			    !probe::matches(state, want, flags)) {
				std::printf("FAIL CPUID leaf %08x subleaf %08x with flags %llx\n",
					leaf, subleaf, static_cast<unsigned long long>(flags));
				++failures;
			}
		}
	});
	std::printf("CPUID guest checks: %u, failures: %u\n", checked, failures);
	return failures == 0 ? 0 : 1;
}
