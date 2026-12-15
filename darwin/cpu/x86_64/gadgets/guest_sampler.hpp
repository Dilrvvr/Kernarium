// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/x86_64/cpu_state.hpp"
#include "memory/guest_address_space.hpp"

#include <cstdint>

/*
 * Statistical profile of the guest code the x86-64 gadget engine runs, taken
 * from the host. This header is what the executor uses; the sampler itself
 * is in guest_sampler.cpp, and guest_sampler_core.hpp has its data types.
 *
 * A host thread periodically suspends each vCPU carrier and reads its
 * registers. While the carrier is inside a native run (between
 * Executor::enter_engine and leave_engine) the run's NativeExecutionContext
 * names the guest block the gadgets are in, whichever helper they have called
 * (follow_block_link stores the block's bounds at every link). The sample is
 * that block, the address space (generation) and the guest's thread pointer
 * (FS base). A carrier outside a run is counted by host symbol.
 *
 * The guest's own paths are unknown to the host. What identifies a block's
 * file is the content of its code pages (code_page_digest.hpp), which the
 * executor records when it translates a block: the page's digest, its
 * protection and the run of pages of the same protection around it (the host
 * sees runs of pages, not the guest kernel's mappings), and, by digest, the
 * byte ranges of the page that translated code covers. A sample names the
 * digest its block's page held when the sample was taken, or is counted as
 * ambiguous. tests/perf's
 * symbolize_x86_guest_samples.py joins those to the files of an image tree.
 *
 * Set DARWIN_UML_X86_GUEST_SAMPLES to PATH or PATH:HZ (default 1000 passes
 * per second) to have the profile rewritten there periodically, when the
 * last executor is retired, and at exit. Off, an executor holds a null slot
 * and each entry and exit tests it. The tables are bounded: what no longer
 * fits is counted as dropped. The sampler does not survive a fork: its thread
 * stays in the parent.
 */
namespace uml::cpu::x86_64::gadgets {
struct NativeExecutionContext;
}

namespace uml::cpu::x86_64::gadgets::diagnostics {

/* What a thread publishes while it runs native code. It lives as long as the
 * run does, so the sampler may read through it while the thread is
 * suspended. */
struct SampledRun final {
	const NativeExecutionContext *context{};
	const CpuState *cpu{};
	std::uint64_t generation{};
};

/* One translation the executor made. */
struct TranslatedCode final {
	std::uint64_t generation{};
	std::uint64_t address{};
	std::uint64_t length{};
};

struct GuestSamplingSlot;

/* An executor's slot: null when sampling is disabled, which is the only cost
 * it then has. */
[[nodiscard]] GuestSamplingSlot *guest_sampling_register() noexcept;
void guest_sampling_unregister(GuestSamplingSlot &slot) noexcept;
/* Bracket native code on the calling thread. Runs nest: leaving publishes
 * the run that was current at entry, which the caller keeps for as long as
 * the bracket lasts. */
void guest_sampling_enter(GuestSamplingSlot &slot, const SampledRun &run) noexcept;
void guest_sampling_leave(GuestSamplingSlot &slot, const SampledRun *outer) noexcept;
void guest_sampling_translated(const TranslatedCode &code,
	::uml::memory::GuestAddressSpace &memory,
	void *execution_context) noexcept;

} // namespace uml::cpu::x86_64::gadgets::diagnostics
