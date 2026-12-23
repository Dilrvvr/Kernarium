// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/* The x86-64 JIT engine: FEXCore's frontend, IR passes and arm64 backend,
 * embedded so that guest memory stays behind the static MMU. Only the x86-64
 * guest builds it (UML_BUILD_X86_64_JIT): macOS, and the iOS device's x86-64
 * runtime, where a debugger-prepared region is its executable memory.
 *
 * One engine belongs to one vCPU thread. It keeps a FEXCore context and
 * thread per guest address space, execution mode, store ordering and
 * floating-point mode, because FEXCore's block caches are keyed by guest RIP
 * alone. */

#include "code_memory.hpp"
#include "cpu/execution_types.hpp"
#include "cpu/x86_64/cpu_state.hpp"
#include "jit_cache_geometry.hpp"
#include "memory/guest_address_space.hpp"
#include "platform/host_capabilities.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace uml::cpu::x86_64::jit {

struct GuestRange final {
	std::uint64_t address{};
	std::uint64_t length{};
};

/* What the address space reports changed since the engine last looked: the
 * ranges, or `all_*` when it cannot describe them.
 *
 * Mapping ranges are for the software TLB alone. A change that can leave a
 * translation wrong -- a page that stops being executable or holds other
 * bytes -- is also a code range, so translations answer to code ranges only;
 * a code range of length zero names the whole address space, as a flush of
 * its mappings does. */
struct AddressSpaceChanges final {
	std::uint64_t mapping_sequence{};
	std::uint64_t code_sequence{};
	std::span<const GuestRange> mapping_ranges{};
	std::span<const GuestRange> code_ranges{};
	bool all_mappings{};
	bool all_code{};
	/* The history no longer names the changed ranges. `changed_pages`,
	 * where set, sets `changed` for each of `count` held guest pages whose
	 * code may have changed after `sequence` and returns how many it set, or
	 * a negative value when it cannot tell; without it, or then, every
	 * translation goes. */
	bool code_history_lost{};
	int (*changed_pages)(void *context, std::uint64_t sequence,
		const std::uint64_t *pages, std::size_t count,
		std::uint8_t *changed){};
	void *changed_pages_context{};
};

struct JitRunRequest final {
	unsigned long generation{};
	/* Guest instructions this dispatch may start. */
	std::size_t instruction_budget{};
	/* The static MMU's execution context, through which a store into guest
	 * code publishes the change to other translators. */
	void *execution_context{};
	/* Polled between chunks of a long repeated string instruction. */
	const ::uml::cpu::InterruptToken *interrupt{};
	/* Whether another agent may observe the address space's memory: the
	 * run then keeps x86's total store order. Each ordering has code of its
	 * own, so a space that stops being shared runs unordered again. */
	bool orders_stores{true};
	/* Run only the instruction at RIP, translated on its own: one whose
	 * accesses the host's segment model checked (`prepare_segment_step`),
	 * under a SegmentBypass. */
	bool single_instruction{};
};

struct JitRunResult final {
	::uml::cpu::ExecutionResult execution{};
	/* The error code of a #GP the run ended in: for INT n, its IDT entry. */
	std::int32_t error_code{};
	/* Whether the code that ran kept x86's total store order. */
	bool stores_ordered{};
	/* The run ended after a serializing instruction, CPUID or IRET: x86
	 * runs the code another processor stored before it, so the caller hands
	 * over the address space's code changes before it runs on. */
	bool serialized{};
	/* Within `run`: a dispatch stopped, unretired, at an instruction the
	 * segment model runs (`execute_segment_instruction`), or at one whose
	 * accesses through a segment it checks first (`prepare_segment_step`). */
	bool segment_instruction{};
	bool segment_check{};
};

/* The most address-space contexts an engine may be asked to keep. */
inline constexpr std::size_t maximum_spaces_limit = 64;
/* The contexts an engine keeps when its options state no number. */
inline constexpr std::size_t default_maximum_spaces = 8;

class TranslatedCodeStore;

struct FexEngineOptions final {
	/* Bytes of host code a compile first reserves per IR node, 0 for
	 * FEXCore's default. A unit that outgrows its reservation restarts with
	 * twice as much, so a small value costs only compile time; a test lowers
	 * it to make every large unit grow. */
	std::uint32_t code_bytes_per_node{};
	/* Bytes of the engine's one pool of translated code, which all its
	 * address spaces share: a multiple of 16 KiB, at least 64 KiB, of which
	 * the pool uses whole segments of 128 KiB, or of a quarter of a pool too
	 * small for four. A full pool gives one segment up
	 * (code_buffer_wraps()) and only its translations are lost; a unit too
	 * long for a segment is compiled again from fewer of its instructions
	 * (code_buffer_splits()). Zero is FEXCore's own buffer for each space,
	 * 16 MiB, which a larger one replaces when translations fill it, except
	 * on a debugger-prepared region (jit_memory::debugger_route()), whose
	 * memory is a fixed budget: there it is a default size. */
	std::uint32_t code_pool_bytes{};
	/* The bytes of the pool in use at first; it takes twice as much each
	 * time that much has been placed within a second of the vCPU thread's
	 * CPU time, up to code_pool_bytes. Zero is 4 MiB. */
	std::uint32_t code_pool_start_bytes{};
	/* The most entries, a power of two, the first level of an address
	 * space's lookup cache grows to. Zero is FEXCore's 1 Mi entries, and
	 * the region's default on a debugger-prepared region. */
	std::uint32_t lookup_l1_entries{};
	/* The most address spaces the engine keeps contexts for at once, up to
	 * `maximum_spaces_limit`; one more releases the least recently used.
	 * Zero is `default_maximum_spaces`. The runtime uses the published
	 * geometry (jit_cache_geometry.hpp) when the run has a bounded plan. A number
	 * above the limit stops the process with a message. */
	std::size_t maximum_spaces{};
	/* Of those, the most that keep the pages of their software TLB and lookup
	 * cache: the least recently run beyond it give them back and fill them
	 * again when they next run. Zero is every space. */
	std::size_t awake_spaces{};
	/* Whether an address space is still there. A generation that is gone
	 * never runs again, so its space gives way to the next one the engine
	 * needs; without this every generation counts as live. */
	bool (*generation_live)(unsigned long generation) noexcept{};
	/* The file the engine appends FEXCore's code map to: each block it
	 * compiles, as the content digest of its entry's page and the entry's
	 * offset in the page (code_page_digest.hpp), so a tool places the code
	 * by content and not by a guest path. Null reads
	 * DARWIN_UML_X86_JIT_CODE_MAP; none there, or an empty path, records
	 * nothing. The file must be a regular file, and a link is not followed. */
	const char *code_map_path{};
	/* The most page contents the code map names. A block of a page beyond
	 * that is not recorded, and the map ends with a library record of file
	 * id 0 named "refused N" for the N pages it refused. */
	std::size_t code_map_page_limit{std::size_t{1} << 16};
	/* A borrow held by the admitted executor's slot. */
	TranslatedCodeStore *translated_store{};
};

/* The options the geometry of a published budget gives every engine of the
 * process (jit_cache_geometry.hpp), a debugger-prepared region's engines. The
 * caller adds what the runtime owns, the live-generation function. */
[[nodiscard]] inline FexEngineOptions engine_options_for(
	const JitCacheGeometry &geometry) noexcept
{
	return {.code_pool_bytes =
			static_cast<std::uint32_t>(geometry.code_pool_bytes),
		.lookup_l1_entries =
			static_cast<std::uint32_t>(geometry.lookup_l1_entries),
		.maximum_spaces = geometry.spaces_per_executor,
		.awake_spaces = geometry.awake_spaces_per_executor};
}

class FexEngine final {
public:
	explicit FexEngine(const ::uml::platform::HostCapabilities &host,
		FexEngineOptions options = {}) noexcept;
	~FexEngine();
	FexEngine(const FexEngine &) = delete;
	FexEngine &operator=(const FexEngine &) = delete;

	/* The types the runtime's hand-over names through the engine, so that
	 * header includes no engine (x86_jit_sync.hpp). */
	using Changes = AddressSpaceChanges;
	using Range = GuestRange;

	/* The sequences this engine last consumed for `generation`, so the
	 * runtime can ask the address space only for what is new. Returns false
	 * when the engine holds nothing for it yet. */
	[[nodiscard]] bool consumed_sequences(unsigned long generation,
		ExecutionMode mode, std::uint64_t &mapping_sequence,
		std::uint64_t &code_sequence) const noexcept;

	/* Before the hand-over of the address space's changes, whatever they
	 * are: drops the code of `generation` and `mode` that was compiled
	 * while a vCPU stayed inside the engine for longer than a registration
	 * waits for it, until that vCPU has left. A store it translated before
	 * may land after the compile read its bytes and publish nothing, so a
	 * vCPU that has seen the store compiles that code again at each
	 * hand-over. Costs one load when nothing is stuck. */
	void settle_stuck_participants(unsigned long generation, ExecutionMode mode) noexcept;

	/* What the engine has done that a check reads, like the gadget cache's
	 * diagnostics: always compiled in, moving on cold paths only. */
	struct Diagnostics final {
		/* Pages dropped at a hand-over because a participant a registration
		 * waited out had not left the engine since. */
		std::uint64_t escalation_invalidations{};
		/* Frame registrations made, for pages a query asked for that the
		 * space did not already hold. */
		std::uint64_t frame_registrations{};
		/* Fetch faults charged to registration failures, the space's run
		 * of failures since its last successful registration, and spaces
		 * that reached the limit. Waiting for settlement leaves these
		 * counts alone. */
		std::uint64_t registration_failures{};
		std::uint64_t consecutive_registration_failures{};
		std::uint64_t failed_spaces{};
		/* Code history ranges handed to FEXCore for invalidation. */
		std::uint64_t replayed_code_ranges{};
		/* A space's whole translation dropped at a hand-over, by why: a
		 * published range that names everything, a history too short to
		 * tell which pages changed, or more than half of the held pages
		 * changed. A space that held no page is not counted. */
		std::uint64_t whole_drops_named{};
		std::uint64_t whole_drops_unknown{};
		std::uint64_t whole_drops_broad{};
		/* Hand-overs at which the history was too short for ranges and only
		 * the pages it marks were dropped from a space that held some, and
		 * the pages so dropped and kept. */
		std::uint64_t selective_drops{};
		std::uint64_t selective_pages_dropped{};
		std::uint64_t selective_pages_kept{};
		/* A new native mapping published from a translated template. */
		std::uint64_t translated_code_placements{};
	};
	/* Failed or refused registrations in a row after which a space gives up. */
	static constexpr std::uint64_t registration_failure_limit = 64;
	/* Pages a space whose history is too short drops one by one at most. */
	static constexpr std::size_t selective_page_limit = 1024;
	[[nodiscard]] Diagnostics diagnostics() const noexcept;

	/* Retires the software-TLB entries the mapping changes cover and the
	 * translations the code changes cover, and makes the space's context on
	 * first use, ordering stores as the next run will. */
	void apply_changes(unsigned long generation, ExecutionMode mode,
		const AddressSpaceChanges &changes,
		bool orders_stores = true) noexcept;

	/* Runs guest code until it exits. RFLAGS.TF set on entry makes the run
	 * retire one instruction and report a single step. The segment model
	 * completes the instructions a dispatch leaves to it, so a result never
	 * names `segment_instruction` or `segment_check`. */
	[[nodiscard]] JitRunResult run(CpuState &cpu,
		::uml::memory::GuestAddressSpace &memory,
		const JitRunRequest &request) noexcept;

	/* Compiles this engine restarted with a larger code buffer. */
	[[nodiscard]] std::uint64_t code_buffer_restarts() const noexcept;
	/* Segments of the pool given up to make room. */
	[[nodiscard]] std::uint64_t code_buffer_wraps() const noexcept;
	/* Units too long for a segment of the pool, compiled again from fewer
	 * of their instructions. */
	[[nodiscard]] std::uint64_t code_buffer_splits() const noexcept;
	/* The bytes of the pool in use: 0 before the first dispatch, and without
	 * a pool. */
	[[nodiscard]] std::size_t code_pool_limit_bytes() const noexcept;
	/* How many spaces were made over a gone generation's instead of built. */
	[[nodiscard]] std::uint64_t recycled_spaces() const noexcept;
	/* The spaces the engine holds now, and how many it has released to make
	 * room under its maximum for another address space. */
	[[nodiscard]] std::size_t space_count() const noexcept;
	/* The spaces whose software TLB and lookup cache are resident. */
	[[nodiscard]] std::size_t awake_space_count() const noexcept;
	[[nodiscard]] std::uint64_t evicted_spaces() const noexcept;
	/* What the engine did with the executable memory of its spaces on the
	 * region route: blocks it kept for the next space and written pages it
	 * gave back (code_memory.hpp). All zero elsewhere. */
	[[nodiscard]] CodeMemoryCounters code_memory_counters() const noexcept;

	/* The storage the guest pages the spaces hold code for take: the pages
	 * the spaces count, the entries their registries keep (shared by the
	 * spaces of one address space, counted once), and how often a space gave
	 * them all back because the spaces together counted more than
	 * `maximum_tracked_pages`. */
	struct CodePageStorage final {
		std::size_t space_pages{};
		std::size_t registry_entries{};
		std::uint64_t reclaims{};
		/* Pages given back because the pool gave up every unit on them. */
		std::uint64_t released_pages{};
	};
	[[nodiscard]] CodePageStorage code_page_storage() const noexcept;
	/* The most pages the spaces count together at a dispatch boundary
	 * (jit_cache_geometry.hpp, maximum_tracked_pages_for): that of the pool.
	 * Zero without one, which has no such limit. */
	[[nodiscard]] std::size_t maximum_tracked_pages() const noexcept;
	/* The entries of the first level of each space's lookup cache that the
	 * engine gives FEXCore: the option's, or on a debugger-prepared region
	 * its default. Zero is FEXCore's own, 1 Mi. */
	[[nodiscard]] std::size_t lookup_l1_entries() const noexcept;

	struct Impl;

private:
	/* One dispatch of translated code. */
	[[nodiscard]] JitRunResult dispatch(CpuState &cpu,
		::uml::memory::GuestAddressSpace &memory,
		const JitRunRequest &request) noexcept;

	std::unique_ptr<Impl> impl_;
};

/* Whether the host's features can run the engine: FEAT_LSE and FEAT_LSE2. A
 * fact of the host, which does not change while the process runs. */
[[nodiscard]] bool fex_engine_host_supported(
	const ::uml::platform::HostCapabilities &host) noexcept;

/* Whether this process can run the engine now: the host's features and JIT
 * memory with a write window. On an iOS device the memory appears when a
 * debugger prepares the region, so the answer can change from no to yes. */
[[nodiscard]] bool fex_engine_available(
	const ::uml::platform::HostCapabilities &host) noexcept;

} // namespace uml::cpu::x86_64::jit
