// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/aot_selection.hpp"
#include "cpu/jit_memory_status.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace uml::runtime {

/* Host-side policy only. Linux selects no execution engine through the fixed
 * C bridge; public handles and internal tests select it through Context.
 * These values are reported unchanged as uml_emulator_execution_model, so a
 * retired selection keeps its number rather than renumbering the others. */
enum class ExecutionEngine : std::uint8_t {
	automatic = 0,
	gadgets = 1,
	jit = 2,
};

/* The maintained kernel clamps ncpus= to CONFIG_NR_CPUS=64. Keep the host's
 * cache-budget divisor on that same effective range.
 */
inline constexpr unsigned maximum_guest_cpu_count = 64;

[[nodiscard]] bool execution_engine_available(
	ExecutionEngine engine) noexcept;

/* Whether a build has a JIT engine for its guest at all. The arm64-userspace
 * product's is the arm64 JIT; the x86-64 userspace-only product runs no arm64
 * userspace, so its JIT is the x86-64 one, which only its build with
 * DARWIN_UML_X86_64_JIT carries. Preparing the arm64 JIT's executable memory
 * for a build without one would report a JIT the run then refuses. */
[[nodiscard]] constexpr bool guest_jit_engine_built(
	bool x86_64_userspace_only, bool x86_64_jit) noexcept
{
	return !x86_64_userspace_only || x86_64_jit;
}

/* Publishes the whole-process budget for translated-code caches and the
 * private per-executor cap. The first valid configuration owns process-wide
 * geometry; identical repeats succeed and incompatible later runs fail.
 * Composition roots reach the CPU layer only through here. The x86-64 product
 * with the FEXCore JIT publishes it to that JIT
 * (cpu/x86_64/jit/jit_cache_geometry.hpp), every other product to the arm64
 * JIT.
 */
[[nodiscard]] bool set_translation_cache_budget(std::size_t total_bytes,
	unsigned executors, std::size_t per_executor_bytes) noexcept;

/* Whether this build carries the ahead-of-time component at all
 * (cpu/engine_factory.hpp). */
[[nodiscard]] bool aot_in_build() noexcept;

/* Whether the cache budget a JIT run would set funds the tables of
 * ahead-of-time code too (cpu/engine_factory.hpp). */
[[nodiscard]] bool translation_cache_funds_aot(std::size_t total_bytes,
	unsigned executors, std::size_t per_executor_bytes) noexcept;

/* A launch's word on ahead-of-time code (--aot=) and the release the launch
 * boots (null for a guest that is not an Android release), before the run's
 * first executor: false when it cannot be kept (cpu/engine_factory.hpp). */
using AotSelection = ::uml::cpu::AotSelection;
using AotRelease = ::uml::cpu::AotRelease;
[[nodiscard]] bool select_aot(AotSelection selection,
	const AotRelease *release, std::string_view forced_off = {}) noexcept;
/* The end of a session of the process: its guest was released after a clean
 * power-off, so the next run's select_aot chooses afresh. */
void end_aot_session() noexcept;
/* The session's choice as it stands, and putting it back: a start that took
 * the choice and failed before its guest ran leaves it as it was. */
[[nodiscard]] int aot_choice() noexcept;
void restore_aot_choice(int choice) noexcept;

[[nodiscard]] bool acquire_translation_cache_run_session() noexcept;
void release_translation_cache_run_session() noexcept;

/* States the footprint a launch gives as the process's memory limit, for a
 * host that sets none (platform/host_environment.hpp); zero withdraws it. The
 * limit the budgets derive from, and the one a virtual Jetsam watches. Before
 * set_gadget_cache_budget.
 */
void set_process_memory_limit(std::size_t bytes) noexcept;

/* The gadget-cache budget a run of `guest_memory_bytes` of guest memory and
 * `executors` vCPUs takes when `bytes` is what a launch states (zero for none):
 * `bytes` when nonzero, otherwise a quarter of the guest's memory, at least 128
 * MiB, at most an eighth of the memory the host lets the process reach and,
 * where the host sets a limit, at most the cap of that many vCPUs
 * (runtime/guest_memory_budget.hpp, which also holds the rest of the memory the
 * guest side of the process uses). It publishes nothing, so a composition root
 * can add the budget to that memory before the run sets it.
 */
[[nodiscard]] std::size_t gadget_cache_budget_for(
	std::size_t guest_memory_bytes, std::size_t bytes,
	unsigned executors) noexcept;

/* Sets the process's byte budget for what the gadget engines' caches keep per
 * address space (cpu/gadget_cache_budget.hpp) and returns it: the figure
 * gadget_cache_budget_for gives. Before the run's first executor; a JIT run
 * sets it too, since an x86-64 address space starts on the gadget engine.
 */
std::size_t set_gadget_cache_budget(std::size_t guest_memory_bytes,
	std::size_t bytes, unsigned executors) noexcept;

/* The x86-64 JIT's translations kept across app starts, for a JIT run whose
 * cache budget funds its translated store (cpu/x86_64/jit/README.md): a
 * folder of this process's own and the key that tags what it holds, both
 * before the run's first executor. Elsewhere nothing happens. */
void set_translated_code_files(std::string_view directory,
	std::span<const std::uint8_t, 32> key) noexcept;

/* JIT on an iOS device, where a debugger the user attached prepares the
 * executable memory once per process (cpu/jit_memory/executable_memory.hpp).
 * The JIT's cache takes the gadget cache's budget there (jit_cache_budget_for),
 * so the memory a guest side holds, and with it the host GPU's budget, does
 * not change with the engine. The x86-64 runtime's JIT takes the step of one
 * table beyond it (guest_memory_budget.hpp, x86_jit_cache_steps), which its
 * launch set counts (x86_launch_memory_set) and whose preparation, geometry
 * and admission are the x86-64 JIT's own (cpu/x86_64/jit/).
 */
using JitMemoryStatus = ::uml::cpu::JitMemoryStatus;

/* The whole-process budget a JIT run of `guest_memory_bytes` and `executors`
 * vCPUs sets: the figure set_gadget_cache_budget would set, and in the x86-64
 * runtime with the FEXCore JIT that figure plus the table's step. */
[[nodiscard]] std::size_t jit_cache_budget_for(
	std::size_t guest_memory_bytes, unsigned executors) noexcept;

/* Prepares the executable memory for that budget and publishes it, so a run
 * with the same guest memory and vCPUs, and the engine "jit", finds it ready.
 * `per_executor_bytes` is the private cap of one executor's cache, the
 * emulator's default unless the launch lowers it. Blocks for the seconds the
 * debugger takes: call it from a worker thread, before the run, and never
 * from a vCPU. */
[[nodiscard]] JitMemoryStatus prepare_jit_memory(
	std::size_t guest_memory_bytes, unsigned executors,
	std::size_t per_executor_bytes) noexcept;

#if DARWIN_UML_X86_64_USERSPACE_ONLY && DARWIN_UML_X86_64_JIT
/* A gadget run can budget a debugger request before it finishes. Use the
 * same explicit cache budget to size and prepare the x86 region, even when
 * the host's current planning limit changes in between. */
[[nodiscard]] std::size_t x86_jit_preparation_region_bytes(
	std::size_t budget, unsigned executors,
	std::size_t per_executor_bytes) noexcept;
[[nodiscard]] JitMemoryStatus x86_jit_prepare_memory(
	std::size_t budget, unsigned executors,
	std::size_t per_executor_bytes) noexcept;
#endif

/* Whether prepare_jit_memory with the same arguments would answer ready
 * without asking a debugger: the executable memory the process prepared holds
 * what that budget needs, and the budget is the one published or none is. It
 * reads and changes nothing, so any thread may ask it at any time. */
[[nodiscard]] bool jit_memory_prepared_for(std::size_t guest_memory_bytes,
	unsigned executors, std::size_t per_executor_bytes) noexcept;

/* Whether a debugger is attached to the process, and tells it to detach, for a
 * process that will not use JIT. */
[[nodiscard]] bool jit_debugger_attached() noexcept;
void release_jit_debugger() noexcept;

/* The executable memory a debugger prepared and the process keeps wired, in
 * bytes, zero before any. A run that does not use it still carries it, so the
 * run's memory plan counts it. */
[[nodiscard]] std::size_t prepared_jit_region_bytes() noexcept;

/* Parses a byte count with an optional K/M/G suffix. Zero if unparsable. */
[[nodiscard]] std::size_t parse_translation_cache_quantity(
	const char *text) noexcept;

/* The maintained Darwin kernel selects the online host processor count when
 * ncpus= is absent, capped by CONFIG_NR_CPUS. The emulator uses the same value
 * before constructing per-vCPU translation caches.
 */
[[nodiscard]] unsigned default_guest_cpu_count() noexcept;

} // namespace uml::runtime
