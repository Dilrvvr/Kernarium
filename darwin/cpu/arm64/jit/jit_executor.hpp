// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/arm64/cpu_state.hpp"
#include "cpu/arm64/fp_environment.hpp"
#include "cpu/engine.hpp"
#include "memory/tlb.hpp"
#include "memory/static_guest_memory.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>

#ifndef UML_JIT_RUNTIME_DIAGNOSTICS
#define UML_JIT_RUNTIME_DIAGNOSTICS 0
#endif

namespace uml::cpu::arm64 {

class JitExecutorPool;

using JitExecutorOptions = ::uml::cpu::EngineConfiguration;

#if UML_JIT_RUNTIME_DIAGNOSTICS
struct JitExecutorDiagnosticsOptions final {
	bool reuse_validated_stale_blocks{true};
	/* Zero selects the ordinary production arena size. */
	std::size_t code_arena_size{};
	enum class UnavailableArena { none, code, single_instruction };
	UnavailableArena unavailable_arena{};
	/* Empty selects the production geometry. A supplied value, including
	 * zero, caps the corresponding stable table for focused exhaustion tests.
	 */
	std::optional<std::size_t> direct_link_capacity;
	std::optional<std::size_t> indirect_link_capacity;
	/* Lowers the warm entries into unlinked AArch32 blocks at which the
	 * cache is recycled (jit_executor_internal.hpp). */
	std::optional<std::uint64_t> a32_unlinked_hit_limit;
	/* Caps the saved-word arena, in words, the same way. */
	std::optional<std::size_t> saved_word_capacity;
	/* Caps the v2 backend's tables of units and of links the same way. */
	std::optional<std::size_t> v2_unit_capacity;
	/* Make the first patch-table insertion refuse its unit. */
	bool v2_refuse_first_insert{};
	enum class V2CompileFailure { none, lowering, metadata };
	V2CompileFailure v2_compile_failure{};
	/* The records the table of cold stubs holds, at most. */
	std::optional<std::size_t> v2_site_capacity;
	/* The words and the records of stubs the builder that the compiles lower
	 * a unit into holds, at most: a unit that does not fit is lowered again
	 * from a prefix of its words. */
	std::optional<std::size_t> v2_builder_words;
	std::optional<std::size_t> v2_builder_sites;
	std::optional<std::size_t> v2_edge_capacity;
	/* False runs the v2 backend's units unlinked: the dispatcher makes no
	 * link and trains no entry of the table of indirect targets, so every
	 * unit is entered by a dispatch (a count of the entries into a kind of
	 * unit is then a count of its executions). */
	bool v2_links{true};
	/* Called by the v2 backend just before it reads the history of code
	 * changes to bring a link context up to date: after the dispatch's own
	 * read for the shared link context, which another vCPU's publication may
	 * follow. A test makes that publication here. */
	void (*before_v2_history_read)(void *){};
	void *before_v2_history_read_context{};
	/* Called by the v2 backend inside a dispatch, at each refill of the TLB
	 * by a unit that is running: a test reads what the dispatch holds (the
	 * store publication) while a unit's access is in flight. */
	void (*on_v2_refill)(void *){};
	void *on_v2_refill_context{};
	/* Before one-word recovery takes its fresh publication. */
	void (*before_v2_recovery)(void *){};
	void *before_v2_recovery_context{};
	/* After a recovery placement attempt, before validation or entry.
	 * Reports the execution context, guest PC and selected tracking mode. */
	void (*after_v2_recovery_placement)(void *, void *execution_context,
					    std::uint64_t pc, bool tracked){};
	void *after_v2_recovery_placement_context{};
};

struct JitCacheValidationDiagnostics final {
	std::uint64_t translations{};
	std::uint64_t validation_attempts{};
	std::uint64_t validation_hits{};
	std::uint64_t validation_mismatches{};
	std::uint64_t validation_faults{};
	std::uint64_t validation_sequence_races{};
	std::uint64_t cache_replacements{};
	std::uint64_t saved_word_shortfalls{};
	std::uint64_t arena_resets{};
	std::uint64_t link_table_resets{};
	std::uint64_t direct_link_refusals{};
	std::uint64_t indirect_link_refusals{};
	std::uint64_t target_link_refusals{};
	std::uint64_t direct_link_table_high_water{};
	std::uint64_t direct_link_table_capacity{};
	/* How a change to guest code took the active records out of use: by
	 * deactivating the ones its ranges touch (a pass, which walks the
	 * records it names and retires some) or all of them (a wipe, of a
	 * context that had been in use). */
	std::uint64_t link_ranged_passes{};
	std::uint64_t link_wipes{};
	std::uint64_t link_records_walked{};
	std::uint64_t link_records_retired{};
	/* Blocks whose bytes had changed that a pass had left active: always
	 * zero unless a change reached the history without its range. */
	std::uint64_t link_ranged_misses{};
	/* Dispatches that ran translated code: a block, whose chain belongs to
	 * its dispatch, or the one instruction that a single step, enabled
	 * floating-point traps, a live IT state or a translation that could not
	 * be made whole runs alone. Rewritten (AOT) code is not counted.
	 * reserved_dispatches is those of them that found a reservation held by
	 * any vCPU when they were ready to run: a sample taken before the store
	 * publication, which says nothing about how their stores were
	 * published. */
	std::uint64_t dispatches{};
	std::uint64_t reserved_dispatches{};
	/* A64 units compiled, the guest
	 * instructions and the code words they hold, and the units entered (a
	 * cache hit enters one too). */
	std::uint64_t v2_units{};
	std::uint64_t v2_guest_instructions{};
	std::uint64_t v2_words{};
	std::uint64_t v2_dispatches{};
	/* The flags the last unit entered ran with (UML_V2_FLAG_VECTORS and
	 * UML_V2_FLAG_NATIVE_FP): what the dispatch set up. */
	std::uint64_t v2_dispatch_flags{};
	/* The instructions that the cold path ran as a unit of their own
	 * (single_units), each also a unit entered (v2_dispatches). */
	std::uint64_t v2_single_units{};
	std::uint64_t v2_deferred_under_publication{};
	std::uint64_t v2_decoder_misses{};
	std::uint64_t v2_builder_failures{};
	std::uint64_t v2_lowering_failures{};
	std::uint64_t v2_placement_failures{};
	std::uint64_t v2_metadata_failures{};
	std::uint64_t v2_tracked_dispatches{};
	/* What the units' memory accesses did: the units entered that hold a
	 * load or store, the TLB misses that took the refill, and the accesses
	 * that left through the terminal semantic exit (a fault, a
	 * page crossing, a misaligned SP). The accesses that hit are not
	 * counted. */
	std::uint64_t v2_memory_units{};
	std::uint64_t v2_refills{};
	/* The refills that a run's own stub took (one probe for several accesses),
	 * not those of the accesses of a straddle, each behind a probe of its own. */
	std::uint64_t v2_run_refills{};
	std::uint64_t v2_terminals{};
	std::uint64_t v2_mops_resumed{};
	/* The units compiled that are a fused exclusive run, and the entries
	 * into them (a cache hit included); a run that went as a tracked
	 * variant or as a single instruction is not an entry. */
	std::uint64_t v2_exclusive_runs{};
	std::uint64_t v2_exclusive_run_entries{};
	/* The units compiled that hold a conditional branch that does not end
	 * them (a superblock), the entries into them, and the guest
	 * instructions retired by the entries of every unit and by those. */
	std::uint64_t v2_superblock_units{};
	std::uint64_t v2_superblock_entries{};
	std::uint64_t v2_retired{};
	std::uint64_t v2_superblock_retired{};
	/* The links between v2 units: sites patched to branch, and the links
	 * refused (the target needs more than the source sets up, is of another
	 * mode, is out of reach of a branch, or the word could not be written).
	 * link_site_exits is the dispatches that came from an unlinked site,
	 * which the first traversal of a site is, and indirect_misses those from
	 * an indirect branch's miss. A cache recycles because the table of links
	 * (edge_pool_resets) or of units (unit_pool_resets) was full. A change to
	 * guest code retires the units it touches with a ranged pass
	 * (ranged_passes, units_retired) or, when it cannot be described, takes
	 * all of the address space's links back (link_wipes); a cached block of a
	 * retired unit is dropped when it is next looked up (retired_lookups).
	 * indirect_clears is the entries a retirement cleared. The edges and
	 * units the tables held, at most, are the high waters. */
	std::uint64_t v2_links_made{};
	std::uint64_t v2_link_refusals{};
	std::uint64_t v2_link_site_exits{};
	std::uint64_t v2_indirect_misses{};
	std::uint64_t v2_indirect_trains{};
	std::uint64_t v2_edge_pool_resets{};
	std::uint64_t v2_unit_pool_resets{};
	std::uint64_t v2_unit_insert_refusals{};
	/* The cache recycled because the table of the stubs' records was full. */
	std::uint64_t v2_site_table_resets{};
	/* The units the builder could not hold, which were lowered again from a
	 * prefix of their words (each halving counts), and the units that were
	 * placed after the one recycle of the cache that a compile makes when a
	 * table or the arena is full. A unit that is still not placed after the
	 * recycle is a refusal. */
	std::uint64_t v2_prefix_relowers{};
	std::uint64_t v2_placed_after_recycle{};
	std::uint64_t v2_ranged_passes{};
	std::uint64_t v2_units_retired{};
	std::uint64_t v2_link_wipes{};
	std::uint64_t v2_retired_lookups{};
	std::uint64_t v2_indirect_clears{};
	std::uint64_t v2_edge_high_water{};
	std::uint64_t v2_unit_high_water{};
	std::uint64_t v2_edge_capacity{};
	std::uint64_t v2_unit_capacity{};
	/* The bytes of the executor's compile arena: its backend's charge
	 * (jit_cache_geometry.hpp). */
	std::uint64_t compile_arena_capacity{};
};

struct JitIndirectLinkDiagnostics final {
	std::uint64_t misses{};
	std::uint64_t trains{};
	std::uint64_t unsafe_target_refusals{};
	std::uint64_t scope_rejections{};
	std::uint64_t deactivated_sites{};
	std::uint64_t capacity_refusals{};
	std::uint64_t table_high_water{};
	std::uint64_t table_capacity{};
};
#endif

class JitExecutor final {
public:
	JitExecutor();
	explicit JitExecutor(JitExecutorOptions options);
#if UML_JIT_RUNTIME_DIAGNOSTICS
	JitExecutor(JitExecutorOptions options,
		    JitExecutorDiagnosticsOptions diagnostics);
#endif
	~JitExecutor();

	JitExecutor(const JitExecutor &) = delete;
	JitExecutor &operator=(const JitExecutor &) = delete;

	[[nodiscard]] bool begin_execution(unsigned long generation,
					   std::uint64_t guest_pc);
	void end_execution() noexcept;
	[[nodiscard]] ::uml::cpu::EngineEvent run_block(
		CpuState &cpu, ::uml::memory::StaticGuestMemory &memory,
		unsigned long generation, std::size_t &executed);
	/* run_block with the ahead-of-time step (cpu/arm64/aot) in front, for an
	 * executor whose aot_selected() is true; the engine picks the one or the
	 * other, once per entry. Defined only in a build with the component. */
	[[nodiscard]] ::uml::cpu::EngineEvent run_aot_block(
		CpuState &cpu, ::uml::memory::StaticGuestMemory &memory,
		unsigned long generation, std::size_t &executed);
	/* Whether the ahead-of-time component was on when this executor was made
	 * (DARWIN_UML_AOT): fixed for its life, false in a build without the
	 * component. */
	[[nodiscard]] bool aot_selected() const noexcept;
	/* As run_block, for the AArch32 translation (A32 or T32) that the key in
	 * cpu.pc names (aarch32/guest_key.hpp). */
	[[nodiscard]] ::uml::cpu::EngineEvent run_a32_block(
		CpuState &cpu, ::uml::memory::StaticGuestMemory &memory,
		unsigned long generation, std::size_t &executed);
	[[nodiscard]] bool preempted() const noexcept;
	/* Whether the run of `cpu` should end at this return from translated
	 * code, as a spent budget does, so that the next begins with a fresh
	 * slice: a store-exclusive has just marked a site that none had marked
	 * (jit_reservation_life.hpp). Answered from the state, with no call, as
	 * it is asked at every block. */
	[[nodiscard]] bool renewal_pending(const CpuState &cpu) const noexcept
	{
		return cpu.jit_reservation.renew;
	}
	/* While set, every run_block retires at most one guest instruction. */
	void set_single_step(bool enabled) noexcept;
	[[nodiscard]] std::uint64_t fault_address() const noexcept;
	[[nodiscard]] ::uml::memory::Access fault_access() const noexcept;
	[[nodiscard]] bool fault_alignment() const noexcept;
	[[nodiscard]] std::uint32_t floating_point_syndrome() const noexcept;
	/* False when the process-wide configured executor ceiling was full, or when
	 * standalone construction raced or overlapped a managed pool session. Such
	 * an object owns no cache or executable mappings; begin_execution() fails
	 * and run_block() fail-closes if called directly despite that result.
	 */
	[[nodiscard]] bool budget_admitted() const noexcept;
#if UML_JIT_RUNTIME_DIAGNOSTICS
	[[nodiscard]] JitCacheValidationDiagnostics
	cache_validation_diagnostics() const noexcept;
	[[nodiscard]] JitIndirectLinkDiagnostics
	indirect_link_diagnostics() const noexcept;
	/* Whether a miss in the executor's TLB is filled through the execution
	 * context the executor holds (once one was made: begin_execution). */
	[[nodiscard]] bool tlb_fills_through_execution_context() const noexcept;
#endif

private:
	friend class JitExecutorPool;
	struct ManagedPoolConstruction final {};
	[[nodiscard]] static std::unique_ptr<JitExecutor>
	make_for_managed_pool(JitExecutorOptions options);
	JitExecutor(ManagedPoolConstruction, JitExecutorOptions options);

	class Implementation;
	std::unique_ptr<Implementation> implementation_;
};

[[nodiscard]] bool native_jit_available() noexcept;

} // namespace uml::cpu::arm64
