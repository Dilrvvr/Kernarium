// SPDX-License-Identifier: GPL-2.0-or-later
/* The x86-64 runtime's seam to the x86-64 JIT (darwin/runtime/x86_jit_runtime.cpp)
 * and the runtime context's dispatch to it (darwin/runtime/context.cpp), on the
 * owner's region route, which a host test reaches without a debugger.
 * Both are built into this test with the x86-64 product's macros, so what a
 * boot asks of them is what runs here: whether the JIT is available, the
 * budget it takes, the preparation of its executable memory, the engines
 * admitted to it and the end of an engine. The process prepares its one region
 * in the middle of main, never before: every row below is in the order that
 * region allows. */
#include "cpu/execution_types.hpp"
#include "cpu/jit_memory/executable_memory.hpp"
#include "cpu/jit_memory/executable_memory_testing.hpp"
#include "cpu/x86_64/cpu_state.hpp"
#include "cpu/x86_64/jit/fex_engine.hpp"
#include "cpu/x86_64/jit/jit_cache_geometry.hpp"
#include "cpu/x86_64/jit/jit_memory_preparation.hpp"
#include "platform/apple/host_features.hpp"
#include "runtime/execution_engine.hpp"
#include "runtime/guest_memory_budget.hpp"
#include "runtime/x86_jit_runtime.hpp"

#include "jit_flat_memory.hpp"
#include "jit_region_wiring.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

/* The arm64 engines are no part of the x86-64 product. The engine factory the
 * context links names the arm64 JIT's answers, and these stand for an arm64
 * JIT that this host could run and that says yes to everything: a context
 * that asked the arm64 factory about the x86-64 JIT would be told that it is
 * available before any memory is prepared, that a budget is accepted whatever
 * it is, and that a preparation is ready without any region. */
namespace uml::cpu::arm64 {
namespace detail {
bool native_jit_engine_available() noexcept
{
	return true;
}
} // namespace detail

bool set_jit_cache_budget(std::size_t, unsigned, std::size_t) noexcept
{
	return true;
}

JitMemoryStatus prepare_jit_memory(std::size_t, unsigned, std::size_t) noexcept
{
	return JitMemoryStatus::ready;
}

bool jit_memory_prepared_for(std::size_t, unsigned, std::size_t) noexcept
{
	return true;
}
} // namespace uml::cpu::arm64

namespace {

namespace x86_64 = uml::cpu::x86_64;
namespace jit = uml::cpu::x86_64::jit;
namespace owner = uml::cpu::jit_memory;
namespace runtime = uml::runtime;
namespace budget = uml::runtime::guest_memory;
using uml::cpu::JitMemoryStatus;
using runtime::X86JitEngineStatus;

constexpr std::size_t mib = 1024U * 1024U;

int failures;

void expect(bool condition, const std::string &what)
{
	if (condition)
		return;
	std::printf("FAIL %s\n", what.c_str());
	++failures;
}

/* The launch the preparation below is for: one vCPU, whose budget is the
 * runtime's (jit_cache_budget_for), and so the one engine the region admits. */
constexpr std::size_t guest_bytes = 1024 * mib;
constexpr unsigned budget_executors = 1;
constexpr std::size_t per_executor = jit::default_cache_budget_per_executor;

/* Nothing is prepared: the JIT is not available, the runtime says so through
 * every question it asks, and the vCPU that asks for an engine gets none and
 * so falls back to the gadget engine. */
void nothing_prepared_the_runtime_falls_back()
{
	expect(!owner::available() && !jit::jit_memory_ready(),
		"this process already has a region");
	expect(!runtime::x86_jit_available(),
		"the JIT is available with no executable memory");
	/* The context's answer is the x86-64 JIT's: the arm64 JIT's, which this
	 * process could run, has no say in the x86-64 product. */
	expect(!runtime::execution_engine_available(runtime::ExecutionEngine::jit),
		"the context offers the JIT with no executable memory");
	expect(!runtime::jit_memory_prepared_for(
				guest_bytes, budget_executors, per_executor),
		"the context says the memory is prepared before it is");
	runtime::X86JitEngine engine;
	expect(runtime::x86_jit_ensure_engine(engine) ==
			X86JitEngineStatus::unavailable && !engine,
		"a vCPU got an engine with nothing prepared");
	/* The place an engine holds was not taken: preparing for one executor
	 * later still admits one (a row below). */
}

/* A host without LSE and LSE2 cannot run the engine, whatever memory it has. */
void a_host_without_the_features_prepares_nothing()
{
	const uml::platform::HostCapabilities none{};
	const std::size_t budget_bytes =
		runtime::jit_cache_budget_for(guest_bytes, budget_executors);
	expect(!owner::available(), "this process already has a region");
	expect(runtime::x86_jit_prepare_memory_on(none, budget_bytes,
				budget_executors, per_executor) ==
			JitMemoryStatus::unsupported,
		"a host without the features prepared the executable memory");
	expect(!owner::available() && !jit::jit_memory_ready() &&
			!runtime::x86_jit_memory_prepared_for_on(none, budget_bytes,
				budget_executors, per_executor) &&
			!runtime::x86_jit_available_on(none),
		"a host without the features left a region or a budget behind");
	expect(!jit::published_jit_cache_geometry().has_value(),
		"a host without the features published a budget");
}

/* What the context asks the budget function: the x86-64 product's JIT takes
 * the table's step beyond the gadget cache under a limit, and none without
 * one. */
void the_budget_is_the_x86_products()
{
	constexpr std::size_t limit = 6144 * mib;
	constexpr unsigned executors = 6;
	runtime::set_process_memory_limit(0);
	expect(runtime::jit_cache_budget_for(guest_bytes, executors) ==
			budget::jit_cache_budget(guest_bytes, 0, executors, true),
		"with no limit the budget is not the formula's");
	runtime::set_process_memory_limit(limit);
	const auto x86 = runtime::jit_cache_budget_for(guest_bytes, executors);
	const auto other = budget::jit_cache_budget(
		guest_bytes, limit, executors, false);
	runtime::set_process_memory_limit(0);
	expect(x86 == budget::jit_cache_budget(
				guest_bytes, limit, executors, true) &&
			budget::x86_jit_cache_extra(limit) != 0 &&
			x86 == other + budget::x86_jit_cache_extra(limit),
		"the budget under a limit does not carry the x86-64 JIT's step");
}

/* A host with the features, asked through the context: ready, then ready,
 * available and prepared together everywhere the runtime asks. The budget is
 * published with the preparation, and only the context's pair is prepared. */
void the_context_prepares_the_x86_jit_memory()
{
	const auto &host = uml::platform::apple::probed_host_capabilities();
	expect(jit::fex_engine_host_supported(host),
		"the host of the test cannot run the engine");
	const std::size_t budget_bytes =
		runtime::jit_cache_budget_for(guest_bytes, budget_executors);
	const auto geometry =
		jit::derive_jit_cache_geometry(budget_bytes, budget_executors);
	expect(geometry.valid(), "the test's budget has no geometry");
	expect(!jit::published_jit_cache_geometry().has_value(),
		"a budget was published before the preparation");
	expect(runtime::prepare_jit_memory(
				guest_bytes, budget_executors, per_executor) ==
			JitMemoryStatus::ready,
		"the context did not prepare the executable memory");
	expect(runtime::x86_jit_available() &&
			runtime::x86_jit_available_on(host) &&
			runtime::execution_engine_available(
				runtime::ExecutionEngine::jit),
		"a prepared host is not available");
	expect(runtime::jit_memory_prepared_for(
				guest_bytes, budget_executors, per_executor) &&
			runtime::x86_jit_memory_prepared_for(budget_bytes,
				budget_executors, per_executor) &&
			runtime::x86_jit_memory_prepared_for_on(host, budget_bytes,
				budget_executors, per_executor),
		"a prepared host is not prepared for its pair");
	expect(jit::published_jit_cache_geometry() == geometry &&
			owner::prepared_region_bytes() == geometry.executable_bytes(),
		"the context did not prepare the x86-64 JIT's region for the budget");
	/* The budget the context publishes is the x86-64 JIT's own: the same
	 * pair is accepted, another pair is not. */
	expect(runtime::set_translation_cache_budget(
				budget_bytes, budget_executors, per_executor),
		"the budget the region was prepared for was refused");
	expect(!runtime::set_translation_cache_budget(
				budget_bytes + 64 * mib, budget_executors, per_executor),
		"a budget other than the region's was accepted");
	expect(!runtime::jit_memory_prepared_for(
				guest_bytes + 512 * mib, 4, per_executor),
		"the context says another launch is prepared");
}

/* A program of one block: `add eax, 1; syscall`. */
struct Program final {
	static constexpr std::uint64_t code_base = 0x400000;
	uml::testing::FlatMemory memory;

	Program()
	{
		std::byte *const code = memory.add_region(code_base, 4096, true);
		const std::uint8_t body[] = {0x83, 0xc0, 0x01, 0x0f, 0x05};
		std::memcpy(code, body, sizeof body);
	}
};

/* Runs it in generation 1 and returns EAX when the system call ends it. */
std::uint64_t run_program(jit::FexEngine &engine, Program &program,
	bool &finished)
{
	engine.apply_changes(1, x86_64::ExecutionMode::long64,
		{.mapping_sequence = 1, .code_sequence = 1}, false);
	uml::cpu::InterruptToken interrupt{};
	x86_64::CpuState cpu{};
	cpu.rip = Program::code_base;
	cpu.rflags = 0x202;
	const auto result = engine.run(cpu, program.memory, {
		.generation = 1,
		.instruction_budget = 1000,
		.execution_context = nullptr,
		.interrupt = &interrupt,
		.orders_stores = false,
	});
	finished = result.execution.reason == uml::cpu::ExitReason::system_call;
	return cpu.gpr(x86_64::Register::rax);
}

/* The engines a region admits are the executors it was prepared for: the
 * vCPU beyond them is refused and falls back, an engine that ends gives its
 * place back, and the engine takes the sizes of the published budget. */
void engines_are_admitted_up_to_the_prepared_executors()
{
	const auto published = jit::published_jit_cache_geometry();
	expect(published.has_value() && published->executors == budget_executors,
		"the test's budget admits other than one engine");
	if (!published)
		return;
	const auto geometry = *published;
	runtime::X86JitEngine first;
	runtime::X86JitEngine second;
	runtime::X86JitEngine third;
	expect(runtime::x86_jit_ensure_engine(first) == X86JitEngineStatus::ready &&
			first,
		"the first engine was not made");
	if (!first)
		return;
	expect(first->maximum_tracked_pages() ==
			jit::maximum_tracked_pages_for(geometry.code_buffer_bytes),
		"the engine did not take the sizes of the published budget");
	/* A vCPU that has its engine asks nothing more of the region. */
	expect(runtime::x86_jit_ensure_engine(first) == X86JitEngineStatus::ready,
		"a vCPU with an engine was refused");
	expect(runtime::x86_jit_ensure_engine(second) ==
				X86JitEngineStatus::no_room &&
			!second,
		"a vCPU beyond the prepared executors got an engine");
	expect(runtime::x86_jit_ensure_engine(second) ==
				X86JitEngineStatus::no_room && !second,
		"a refused vCPU was admitted at its next dispatch");
	/* The end of the first engine, through the deleter, is the place the
	 * next one takes. */
	first.reset();
	expect(runtime::x86_jit_ensure_engine(third) == X86JitEngineStatus::ready &&
			third,
		"an engine that ended did not give its place back");
	third.reset();
	expect(runtime::x86_jit_ensure_engine(second) == X86JitEngineStatus::ready &&
			second,
		"a refused vCPU was never admitted once a place was free");
	second.reset();
}

/* The end of an engine that ran code, through the deleter the vCPU's state
 * holds it by: the pages it wrote through the alias are given back, and
 * nothing of the engine is read once it is freed (which Guard Malloc turns
 * into a stop). */
void an_engine_ends_through_the_seams_deleter()
{
	runtime::X86JitEngine engine;
	expect(runtime::x86_jit_ensure_engine(engine) == X86JitEngineStatus::ready,
		"the engine was not made");
	if (!engine)
		return;
	Program program;
	bool finished = false;
	expect(run_program(*engine, program, finished) == 1 && finished,
		"the engine did not run the program");
	const auto retired_before = owner::testing::retirement_attempts();
	engine.reset();
	expect(!engine, "the engine was not deleted");
	expect(uml::testing::retirement_follows_the_wire(retired_before,
			owner::testing::retirement_attempts()),
		"the written pages were not given back as the engine ended");
	/* Its place is free again. */
	runtime::X86JitEngine next;
	expect(runtime::x86_jit_ensure_engine(next) == X86JitEngineStatus::ready,
		"the place of an engine that ended was not given back");
}

} // namespace

int main()
{
	nothing_prepared_the_runtime_falls_back();
	a_host_without_the_features_prepares_nothing();
	the_budget_is_the_x86_products();
	the_context_prepares_the_x86_jit_memory();
	engines_are_admitted_up_to_the_prepared_executors();
	an_engine_ends_through_the_seams_deleter();
	if (failures != 0) {
		std::printf("%d failures\n", failures);
		return 1;
	}
	std::puts("x86-64 JIT seam: ok");
	return 0;
}
