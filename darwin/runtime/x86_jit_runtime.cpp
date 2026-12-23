// SPDX-License-Identifier: GPL-2.0-or-later
#include "runtime/x86_jit_runtime.hpp"

#if DARWIN_UML_X86_64_JIT

#include "runtime/execution_engine.hpp"
#include "cpu/jit_memory/executable_memory.hpp"
#include "cpu/x86_64/jit/fex_engine.hpp"
#include "cpu/x86_64/jit/jit_cache_geometry.hpp"
#include "cpu/x86_64/jit/jit_memory_preparation.hpp"
#include "cpu/x86_64/jit/translated_code_files_config.hpp"
#include "platform/apple/host_features.hpp"
#include "platform/x86_jit_figures.hpp"
#include "runtime/x86_jit_sync.hpp"
#include "runtime/x86_runtime_support.hpp"
#include "uml_darwin_static_mmu.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <memory>
#include <new>
#include <span>

namespace uml::runtime {
namespace {

namespace x86_64 = ::uml::cpu::x86_64;
using ::uml::memory::StaticGuestMemory;

} // namespace

void X86JitEngineDeleter::operator()(
	x86_64::jit::FexEngine *engine) const noexcept
{
	delete engine;
	/* The place the engine held in the region's capacity. */
	x86_64::jit::release_jit_executor();
}

namespace {

/* Whether the memory the engines need can be had: on a self-prepared region
 * the run that sets its budget makes it, so it is available before that. */
[[nodiscard]] bool memory_can_be_had() noexcept
{
	return ::uml::cpu::jit_memory::self_prepared_route() ||
		x86_64::jit::jit_memory_ready();
}

} // namespace

bool x86_jit_available() noexcept
{
	/* Only what the host is stays decided: the executable memory (and, on
	 * an iOS device, the budget its engines' sizes come from) appears when
	 * a debugger prepares it, so a question asked before that must not be
	 * the answer for the rest of the process. */
	static const bool host_supported = x86_64::jit::fex_engine_host_supported(
		::uml::platform::apple::probed_host_capabilities());
	return host_supported && memory_can_be_had();
}

bool x86_jit_available_on(
	const ::uml::platform::HostCapabilities &host) noexcept
{
	return x86_64::jit::fex_engine_host_supported(host) &&
		memory_can_be_had();
}

#if DARWIN_UML_X86_64_USERSPACE_ONLY
std::size_t x86_jit_preparation_region_bytes(std::size_t budget,
	unsigned executors, std::size_t per_executor_bytes) noexcept
{
	return x86_64::jit::jit_memory_region_bytes(
		budget, executors, per_executor_bytes);
}
#endif

::uml::cpu::JitMemoryStatus x86_jit_prepare_memory(std::size_t total_bytes,
	unsigned executors, std::size_t per_executor_bytes) noexcept
{
	return x86_jit_prepare_memory_on(
		::uml::platform::apple::probed_host_capabilities(), total_bytes,
		executors, per_executor_bytes);
}

::uml::cpu::JitMemoryStatus x86_jit_prepare_memory_on(
	const ::uml::platform::HostCapabilities &host, std::size_t total_bytes,
	unsigned executors, std::size_t per_executor_bytes) noexcept
{
	/* Before a region is blessed: a host the engine cannot run on has no use
	 * for one, and a preparation that answered ready for it would be a JIT
	 * the run then refuses. */
	if (!x86_64::jit::fex_engine_host_supported(host))
		return ::uml::cpu::JitMemoryStatus::unsupported;
	return x86_64::jit::prepare_jit_memory(
		total_bytes, executors, per_executor_bytes);
}

bool x86_jit_memory_prepared_for(std::size_t total_bytes, unsigned executors,
	std::size_t per_executor_bytes) noexcept
{
	return x86_jit_memory_prepared_for_on(
		::uml::platform::apple::probed_host_capabilities(), total_bytes,
		executors, per_executor_bytes);
}

bool x86_jit_memory_prepared_for_on(
	const ::uml::platform::HostCapabilities &host, std::size_t total_bytes,
	unsigned executors, std::size_t per_executor_bytes) noexcept
{
	return x86_64::jit::fex_engine_host_supported(host) &&
		x86_64::jit::jit_memory_prepared_for(
			total_bytes, executors, per_executor_bytes);
}

bool x86_jit_set_cache_budget(std::size_t total_bytes, unsigned executors,
	std::size_t per_executor_bytes) noexcept
{
	/* No debugger prepares a self-prepared region, so the run that sets the
	 * budget does; a second run with the same budget finds it. */
	const bool set = ::uml::cpu::jit_memory::self_prepared_route() ?
		x86_64::jit::prepare_jit_memory(total_bytes, executors,
			per_executor_bytes) == ::uml::cpu::JitMemoryStatus::ready :
		x86_64::jit::set_jit_cache_budget(
			total_bytes, executors, per_executor_bytes);
	if (!set) {
		std::fprintf(stderr,
			"Darwin x86 JIT: no executable memory for a %zu MiB cache "
			"over %u vCPUs\n",
			total_bytes >> 20U, executors);
		return false;
	}
	/* The figures a run starts with, the same line on every system that
	 * takes a plan. A window that does not keeps FEXCore's own sizes. */
	::uml::platform::X86JitPlan plan{};
	if (const auto committed =
		    x86_64::jit::process_jit_cache_registry().committed()) {
		std::fprintf(stderr, "Darwin x86 JIT: %s\n",
			x86_64::jit::describe_jit_cache(*committed).data());
		const auto &geometry = committed->geometry;
		plan = {committed->executors,
			static_cast<std::uint32_t>(geometry.spaces_per_executor),
			static_cast<std::uint32_t>(geometry.code_buffer_bytes >> 10U),
			static_cast<std::uint32_t>(committed->store_bytes >> 10U),
			static_cast<std::uint32_t>(geometry.executable_bytes() >> 20U)};
	}
	/* For the session record: what the run makes and loses, at these sizes. */
	::uml::platform::beginX86JitRun(plan);
	return true;
}

void x86_jit_set_code_files(std::string_view directory,
	std::span<const std::uint8_t, 32> key) noexcept
{
	std::unique_ptr<x86_64::jit::TranslatedFilesConfig> files;
	try {
		files = std::make_unique<x86_64::jit::TranslatedFilesConfig>();
		files->directory = directory;
	} catch (...) {
		return;
	}
	std::ranges::copy(key, files->key.begin());
	x86_64::jit::process_jit_cache_registry().set_code_files(std::move(files));
}

void x86_jit_end_cache_run() noexcept
{
	::uml::platform::endX86JitRun();
	x86_64::jit::process_jit_cache_registry().end_run();
}

X86JitEngineStatus x86_jit_ensure_engine(X86JitEngine &engine) noexcept
{
	if (engine)
		return X86JitEngineStatus::ready;
	if (!x86_jit_available())
		return X86JitEngineStatus::unavailable;
	/* An iOS device's engines share one region that was prepared for the
	 * budget's executors, so a vCPU beyond them has no room. */
	if (!x86_64::jit::acquire_jit_executor())
		return X86JitEngineStatus::no_room;
	/* The prepared region fixes geometry. A build that keeps a MAP_JIT
	 * window (the unit trees') publishes none and runs FEXCore's sizing,
	 * even when the launch funds the separate translated store. */
	x86_64::jit::FexEngineOptions options;
	if (const auto geometry = x86_64::jit::published_jit_cache_geometry())
		options = x86_64::jit::engine_options_for(*geometry);
	options.generation_live = &x86_generation_live;
	options.translated_store = x86_64::jit::process_jit_cache_registry().store();
	engine.reset(new (std::nothrow) x86_64::jit::FexEngine(
		::uml::platform::apple::probed_host_capabilities(), options));
	if (!engine) {
		x86_64::jit::release_jit_executor();
		return X86JitEngineStatus::out_of_memory;
	}
	return X86JitEngineStatus::ready;
}

X86RunResult run_x86_jit(x86_64::CpuState &cpu, StaticGuestMemory &memory,
	X86JitEngine &engine, unsigned long generation,
	std::size_t instruction_budget,
	const ::uml::cpu::InterruptToken &interrupt, bool mm_shared) noexcept
{
	X86RunResult run{};
	auto &result = run.execution;
	result.reason = ::uml::cpu::ExitReason::fatal;
	switch (x86_jit_ensure_engine(engine)) {
	case X86JitEngineStatus::ready:
		break;
	case X86JitEngineStatus::unavailable:
		std::fputs("Darwin x86 runtime: this host cannot run the "
			"x86-64 JIT\n", stderr);
		return run;
	case X86JitEngineStatus::no_room:
		std::fputs("Darwin x86 runtime: the executable memory the "
			"x86-64 JIT was prepared with holds no more engines\n",
			stderr);
		return run;
	case X86JitEngineStatus::out_of_memory:
		return run;
	}
	X86StaticExecutionScope execution{generation, cpu.rip};
	if (!execution.entered())
		return run;
	const auto sequences = execution.sequences();
	if (sequences.execution_interrupt != 0 || interrupt.state_pending()) {
		result.reason = ::uml::cpu::ExitReason::interrupt;
		return run;
	}
	memory.prepare(generation, sequences.mapping_changes);
	if (cpu.rip == DARWIN_UML_SIGRETURN_TRAMPOLINE) {
		x86_signal_return(cpu, result);
		return run;
	}
	/* The kernel's mark alone decides: a space another agent may observe
	 * keeps x86's store order. */
	const bool ordered = mm_shared;
	std::size_t retired = 0;
	for (auto sequences_now = sequences;;) {
		/* A held frame's JIT stores, including aliases, publish before
		 * the writer retires the store. Kernel copies notify before
		 * returning to guest execution. A dispatch entered after an
		 * ordered write consumes its invalidation here. A store miss
		 * also proves the destination bytes and stamp in this dispatch.
		 *
		 * The interval from the last check to entry is still unlocked,
		 * as it is between decoding and entering an ordinary FEX block.
		 * A write racing that dispatch without guest synchronization may
		 * leave this entry old. Its publication is seen at hand-over. */
		sync_x86_jit_engine(*engine, execution, generation, cpu.execution_mode,
			sequences_now, ordered);
		const auto start = cpu.rip;
		const auto executed = engine->run(cpu, memory, {
			.generation = generation,
			.instruction_budget = instruction_budget - retired,
			.execution_context = execution.context(),
			.interrupt = &interrupt,
			.orders_stores = ordered,
		});
		retired += executed.execution.retired_instructions;
		result = executed.execution;
		result.retired_instructions = retired;
		run.error_code = executed.error_code;
		if (x86_mm_shared_logging()) [[unlikely]]
			note_x86_jit_ordering(generation, mm_shared,
				executed.stores_ordered, start);
		/* CPUID or IRET: the code after it is what other vCPUs stored
		 * before it, so the changes they published are handed over
		 * before it runs, as at any entry. */
		if (!executed.serialized || retired >= instruction_budget)
			break;
		sequences_now = execution.sequences();
		if (sequences_now.execution_interrupt != 0 ||
			interrupt.state_pending())
			break;
		memory.prepare(generation, sequences_now.mapping_changes);
	}
	/* A handler without SA_RESTORER returns to the trampoline, which no
	 * guest page backs on the x86-64 slice, so the engine stops there with
	 * a fetch fault. Reaching it means rt_sigreturn, as at entry. */
	if (result.reason == ::uml::cpu::ExitReason::memory_fault &&
		result.fault.access == ::uml::memory::MemoryAccess::execute &&
		cpu.rip == DARWIN_UML_SIGRETURN_TRAMPOLINE) {
		x86_signal_return(cpu, result);
		result.fault = {};
		return run;
	}
	/* As in the gadget runtime: a long-mode access to a non-canonical
	 * address raises #GP or #SS, not #PF. */
	if (result.reason == ::uml::cpu::ExitReason::memory_fault &&
		cpu.execution_mode == x86_64::ExecutionMode::long64 &&
		!x86_canonical(result.fault.address)) {
		result.reason = ::uml::cpu::ExitReason::breakpoint;
		result.syndrome = result.fault.access ==
			::uml::memory::MemoryAccess::execute ?
			x86_general_protection : x86_noncanonical_vector(memory, cpu);
		result.fault = {};
		run.error_code = 0;
	}
	return run;
}

} // namespace uml::runtime

#endif
