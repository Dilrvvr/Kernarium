/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "cpu/arm64/cpu_state.hpp"
#include "cpu/execution_types.hpp"
#include "cpu/host_capabilities.hpp"
#include "memory/guest_address_space.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string_view>

namespace uml::memory {
class StaticGuestMemory;
}

namespace uml::cpu {

using GuestAddressSpace = ::uml::memory::GuestAddressSpace;

enum class EngineKind {
	gadgets,
	jit,
};

using BoundaryHook = bool (*)(arm64::CpuState &, void *) noexcept;

struct ExecutionRequest final {
	arm64::CpuState &cpu;
	GuestAddressSpace &memory;
	/* The runtime supplies this typed view whenever memory is backed by the
	 * static MMU. Translated engines require it for their fast path. Keeping
	 * the view explicit removes RTTI from every guest entry. */
	::uml::memory::StaticGuestMemory *translated_memory{};
	unsigned long generation{};
	std::size_t instruction_budget{};
	InterruptToken interrupt{};
	BoundaryHook boundary{};
	void *boundary_context{};
	/* Retire at most one instruction and report single_step when it
	 * completes without another exit, as PSTATE.SS does. */
	bool single_step{};
};

/* The backend an arm64 JIT executor translates A64 with: the second backend
 * (cpu/arm64/jit/v2), which is the default, or the one the JIT had first,
 * which also runs every word the second does not lower. Internal: no launch
 * option or public API names it. */
enum class JitBackend : std::uint8_t {
	legacy,
	v2,
};

/* The backend a word names: `v2` selects the second one, and every other word
 * is the legacy backend. An absent variable is not a word: see below. */
[[nodiscard]] constexpr JitBackend parse_jit_backend(
	std::string_view word) noexcept
{
	return word == "v2" ? JitBackend::v2 : JitBackend::legacy;
}

/* DARWIN_UML_A64_JIT_BACKEND=legacy|v2, read where a configuration is made.
 * Unset is v2. The variable is a diagnostics switch for running the old
 * backend, not a setting. */
[[nodiscard]] inline JitBackend jit_backend_from_environment() noexcept
{
	const char *value = std::getenv("DARWIN_UML_A64_JIT_BACKEND");
	return value == nullptr ? JitBackend::v2 : parse_jit_backend(value);
}

struct EngineConfiguration final {
	HostCapabilities host_capabilities{::uml::cpu::host_capabilities()};
	/* Read by the arm64 JIT only. */
	JitBackend jit_backend{jit_backend_from_environment()};
};

class CpuEngine {
public:
	virtual ~CpuEngine() = default;
	[[nodiscard]] virtual EngineKind kind() const noexcept = 0;
	/* Guest exits, including an internal host-resource failure, are returned as
	 * ExecutionResult. This boundary is noexcept because it is called from the
	 * fixed-arity C kernel bridge; concrete engines must not unwind through it.
	 * Before returning, an engine must also commit any guest state held in host
	 * architectural registers and release its engine-private execution state.
	 * Callers must never need an engine-specific cleanup operation after run().
	 */
	[[nodiscard]] virtual ExecutionResult run(ExecutionRequest &) noexcept = 0;
	/* Runs an AArch32 EL0 task: request.cpu holds its state as
	 * arm64/aarch32/guest_key.hpp and CpuState describe, with the PC in
	 * key form. The runtime enters here instead of run() for a task whose
	 * PSTATE.nRW says AArch32, so an A64 entry pays nothing for it. An
	 * engine without AArch32, which today is only a test engine, takes it
	 * as the illegal-instruction exit without touching the state. */
	[[nodiscard]] virtual ExecutionResult run_aarch32(
		ExecutionRequest &) noexcept
	{
		return {.reason = ExitReason::illegal_instruction};
	}
};

} // namespace uml::cpu
