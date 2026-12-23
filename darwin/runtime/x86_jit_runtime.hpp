// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/* The x86-64 product's seam to the x86-64 JIT. Only the unit behind this
 * header includes the engine; the rest of the runtime holds it through an
 * opaque owner. Only the x86-64 product builds it (DARWIN_UML_X86_64_JIT): on
 * macOS, and on an iOS device where a debugger prepares the executable memory
 * (preparation below). */

#if DARWIN_UML_X86_64_JIT

#include "cpu/execution_types.hpp"
#include "cpu/jit_memory_status.hpp"
#include "cpu/x86_64/cpu_state.hpp"
#include "memory/static_guest_memory.hpp"
#include "platform/host_capabilities.hpp"
#include "runtime/x86_runtime_support.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

namespace uml::cpu::x86_64::jit {
class FexEngine;
} // namespace uml::cpu::x86_64::jit

namespace uml::runtime {

struct X86JitEngineDeleter final {
	void operator()(::uml::cpu::x86_64::jit::FexEngine *engine) const noexcept;
};

/* One vCPU thread's engine, made on the first dispatch that selects it. */
using X86JitEngine = std::unique_ptr<::uml::cpu::x86_64::jit::FexEngine,
	X86JitEngineDeleter>;

/* Whether this process can run the engine now. The host's features are a
 * fact of the host and are read once; the executable memory is asked at every
 * call, because on an iOS device it exists only once a debugger has prepared
 * it (x86_jit_prepare_memory), so the answer changes from no to yes when it
 * does. The runtime asks it before it selects the engine and falls back to
 * the gadget engine while it is no. */
[[nodiscard]] bool x86_jit_available() noexcept;
/* The same for a host with the features `host` states, which is not
 * latched. */
[[nodiscard]] bool x86_jit_available_on(
	const ::uml::platform::HostCapabilities &host) noexcept;

/* The x86-64 JIT's executable memory on an iOS device, sized from the budget a
 * run will set (cpu/x86_64/jit/jit_cache_geometry.hpp): the same questions the
 * arm64 JIT answers through the engine factory (cpu/engine_factory.hpp), asked
 * of the x86-64 JIT instead where the runtime is the x86-64 product's.
 * prepare blocks for the seconds the debugger takes, so call it from a worker
 * thread, before any engine exists; prepared_for reads and changes nothing;
 * set_cache_budget publishes the budget the engines take their sizes from. A
 * process without the region route, and a host that lacks the features the
 * engine needs, answers unsupported and prepares nothing, so a boot that asks
 * for the JIT runs on the gadget engine. */
[[nodiscard]] ::uml::cpu::JitMemoryStatus x86_jit_prepare_memory_on(
	const ::uml::platform::HostCapabilities &host, std::size_t total_bytes,
	unsigned executors, std::size_t per_executor_bytes) noexcept;
[[nodiscard]] bool x86_jit_memory_prepared_for(std::size_t total_bytes,
	unsigned executors, std::size_t per_executor_bytes) noexcept;
[[nodiscard]] bool x86_jit_memory_prepared_for_on(
	const ::uml::platform::HostCapabilities &host, std::size_t total_bytes,
	unsigned executors, std::size_t per_executor_bytes) noexcept;
[[nodiscard]] bool x86_jit_set_cache_budget(std::size_t total_bytes,
	unsigned executors, std::size_t per_executor_bytes) noexcept;

void x86_jit_set_code_files(std::string_view directory,
	std::span<const std::uint8_t, 32> key) noexcept;

void x86_jit_end_cache_run() noexcept;

/* The engine of a vCPU thread, made the first time the thread's dispatch
 * selects it: what run_x86_jit does before it runs anything, so a boot that
 * finds no engine can fall back to the gadget engine. The engine is admitted
 * to the executable memory first (an iOS device's engines share one region
 * prepared for the budget's executors), and its sizes are the published
 * budget's geometry where there is one. */
enum class X86JitEngineStatus : std::uint8_t {
	ready,
	/* The host lacks the features, or no executable memory is prepared. */
	unavailable,
	/* The prepared executable memory holds no more engines. */
	no_room,
	out_of_memory,
};
[[nodiscard]] X86JitEngineStatus x86_jit_ensure_engine(
	X86JitEngine &engine) noexcept;

/* One dispatch of x86 code. The result is the gadget runtime's, so the
 * caller reports it to Linux the same way. `mm_shared` is the
 * kernel's mark that another agent may observe the address space's memory
 * (DARWIN_UML_DISPATCH_MM_SHARED): the dispatch then keeps x86's total
 * store order. */
[[nodiscard]] X86RunResult run_x86_jit(
	::uml::cpu::x86_64::CpuState &cpu,
	::uml::memory::StaticGuestMemory &memory, X86JitEngine &engine,
	unsigned long generation, std::size_t instruction_budget,
	const ::uml::cpu::InterruptToken &interrupt, bool mm_shared) noexcept;

} // namespace uml::runtime

#endif
