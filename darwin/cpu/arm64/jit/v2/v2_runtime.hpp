// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/arm64/cpu_state.hpp"
#include "cpu/arm64/jit/jit_arena.hpp"
#include "cpu/arm64/jit/v2/v2_abi.hpp"
#include "cpu/arm64/jit/v2/v2_fixups.hpp"
#include "cpu/arm64/jit/v2/v2_unit.hpp"
#include "memory/tlb.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace uml::cpu::arm64::jit::v2 {

/* An arena's slabs for v2 are as large as the range of B, so that the thunk
 * copy at a slab's start is within reach of every unit in it (the design's
 * 64 MiB: half of B's 128 MiB, with the whole slab between a unit and it). */
inline constexpr std::size_t slab_bytes = std::size_t{64} * 1024 * 1024;

/* The code every slab of a v2 arena begins with: the exits of units. */
[[nodiscard]] std::span<const std::uint32_t> thunk_words() noexcept;

/* The side record of a cold stub of a memory access (the stub is two words
 * of the unit: it names itself and leaves for the thunk's mem_slow entry,
 * which finds the record by that address). The thunk reads `pc` and
 * `refund`. */
struct MemSite final {
	/* The guest PC of the instruction. */
	std::uint64_t pc{};
	/* What the exit adds back to the budget: the instructions of the unit
	 * from this one to its end (the unit's charge took the whole length). */
	std::uint32_t refund{};
	/* The guest word, which the helper runs. */
	std::uint32_t instruction{};
	/* The address of the stub: the record's key. */
	std::uint64_t stub{};
	/* Where the unit goes on after a refill that proved the access, or zero
	 * when the stub is no TLB miss (a check that failed) and is never a
	 * refill. */
	std::uint64_t resume{};
	Helper helper{Helper::memory};
	/* Whether the access writes, and how many bytes from the address it
	 * covers (a pair's two registers included). */
	bool write{};
	std::uint16_t span{};
	/* The alignment its address needs for the translation to serve it: an
	 * ordered or atomic access that is not aligned is the helper's, which
	 * raises its alignment fault, whatever the page holds. */
	std::uint8_t align{1};
	/* The access is through SP, whose alignment the stub is also reached
	 * for: a misaligned SP is the terminal exit with no refill. */
	bool sp_base{};
};

static_assert(offsetof(MemSite, pc) == UML_V2_SITE_PC);
static_assert(offsetof(MemSite, refund) == UML_V2_SITE_REFUND);

/* The sites an arena of `arena_bytes` may have records for: one for each 48
 * bytes (an access takes at least 36: its probe, the access and its stub),
 * and the sites of one unit at the least. A table at its capacity refuses the
 * next unit, which the legacy backend then compiles, so that the records stay
 * within about the arena's size in memory. */
inline constexpr std::size_t site_bytes_per_record = 48;

[[nodiscard]] constexpr std::size_t site_capacity(
	std::size_t arena_bytes) noexcept
{
	const auto capacity = arena_bytes / site_bytes_per_record;
	return capacity < maximum_unit_instructions ? maximum_unit_instructions
						    : capacity;
}

/* The sites of one executor's arena, in the order of their stubs' addresses:
 * units are placed at increasing addresses between two resets of the arena,
 * so a site that does not follow the last one means the arena was reset, and
 * the records of the earlier placement go. */
class SiteTable final {
public:
	/* A table of at most `capacity` sites. */
	explicit SiteTable(std::size_t capacity) noexcept : capacity_{capacity}
	{
	}
	/* Makes room for `count` more sites. False when there is none (the table
	 * would hold more than its capacity, or the memory is not there), and no
	 * site may be added then. */
	[[nodiscard]] bool reserve_more(std::size_t count) noexcept;
	/* Adds a site; the room was reserved. */
	void add(const MemSite &site) noexcept;
	[[nodiscard]] const MemSite *find(std::uint64_t stub) const noexcept;
	/* Drops every site, and the memory the table holds beyond its
	 * capacity. */
	void clear() noexcept;
	[[nodiscard]] std::size_t size() const noexcept { return sites_.size(); }
	[[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

private:
	std::size_t capacity_;
	std::vector<MemSite> sites_;
};

struct RuntimeContext;
struct LinkState;

/* What a refill returns: where to resume and the host address less the
 * address, or no label and the site the terminal exit runs. */
struct RefillResult final {
	std::uint64_t resume{};
	std::uint64_t value{};
};

/* The two entries the thunk calls (v2_layout.h: UML_V2_CTX_*). */
struct ContextEntries final {
	/* The thunk's refill: `stub` is the address of the cold stub that was
	 * reached, `address` the untagged address of the access (nothing when
	 * the stub was reached by a failed check of SP's alignment, which
	 * `guest_sp` says), `guest_sp` the guest's SP. It translates the page for
	 * the site's access and resumes the unit only when that succeeded and
	 * the whole span of the site lies in the page; every other case is the
	 * site's terminal exit. It runs under the host's FP environment, between
	 * the thunk's save and restore of the guest's registers. */
	RefillResult (*refill)(RuntimeContext *, ::uml::memory::Tlb *,
			       std::uint64_t stub, std::uint64_t address,
			       std::uint64_t guest_sp) noexcept;
	/* The terminal exit's helper: the semantic helper of the site's
	 * instruction, run on CpuState once the thunk has stored the state, with
	 * the PC at the instruction; a misaligned SP of an ordinary access is the
	 * alignment fault, as the legacy decoder gives it. Returns
	 * pack_jit_result(event, retired) for the instruction alone. */
	std::uint64_t (*terminal)(::uml::cpu::arm64::CpuState *,
				  ::uml::memory::Tlb *, const MemSite *,
				  RuntimeContext *) noexcept;
};

static_assert(offsetof(ContextEntries, refill) == UML_V2_CTX_REFILL);
static_assert(offsetof(ContextEntries, terminal) == UML_V2_CTX_TERMINAL);

/* The capacity of the site table of a context made with no other. */
inline constexpr std::size_t default_site_capacity = std::size_t{1} << 16;

/* An executor's state that its units reach through the frame: the entries
 * the thunk calls, and the sites of the arena's stubs. It also holds the
 * builder that the executor's compiles lower a unit into. */
struct RuntimeContext final {
	explicit RuntimeContext(
		std::size_t site_capacity = default_site_capacity) noexcept;
	~RuntimeContext();
	RuntimeContext(const RuntimeContext &) = delete;
	RuntimeContext &operator=(const RuntimeContext &) = delete;

	ContextEntries entries;
	/* How the next unit is entered (UML_V2_FLAG_*), set before each run. */
	std::uint64_t flags{};
	/* The table of indirect targets the next unit probes and the tag of its
	 * keys, set before each run (a context with no links probes a table that
	 * names nothing). The entry also written by the exits: the patch word of
	 * the link site the unit left through, and whether it left through an
	 * indirect branch that missed; the executor clears both before each run. */
	const IndirectEntry *itab{empty_indirect_table()};
	std::uint64_t tag{std::uint64_t{1} << 51U};
	const void *site{};
	std::uint64_t indirect_miss{};
	/* The word of an atomic that a terminal exit left to the dispatcher
	 * (Helper::exclusive), or zero: the dispatcher runs it once the unit's
	 * publication has ended, and clears it before each unit. */
	std::uint32_t deferred_exclusive{};
	SiteTable sites;
	UnitBuilder unit;
	/* The links between units, which the executor makes (null for a context
	 * that only runs units one at a time). */
	std::unique_ptr<LinkState> links;
};

static_assert(offsetof(RuntimeContext, entries) == 0);
static_assert(offsetof(RuntimeContext, flags) == UML_V2_CTX_FLAGS);
static_assert(UML_V2_CTX_FLAGS == sizeof(ContextEntries));
static_assert(offsetof(RuntimeContext, itab) == UML_V2_CTX_ITAB);
static_assert(offsetof(RuntimeContext, tag) == UML_V2_CTX_TAG);
static_assert(offsetof(RuntimeContext, site) == UML_V2_CTX_SITE);
static_assert(offsetof(RuntimeContext, indirect_miss) == UML_V2_CTX_INDIRECT);

/* Makes `arena` a v2 arena: slabs of slab_bytes, each with the thunks. */
inline void use_slabs(jit::detail::ExecutableArena &arena) noexcept
{
	arena.enable_slabs(thunk_words(), slab_bytes);
}

enum class InstallStatus : std::uint8_t {
	installed,
	/* The arena has no room for the unit. */
	arena_full,
	/* A displacement of the unit does not reach: the unit is refused and
	 * none of it is stored. An arena without slabs has no thunks to reach. */
	out_of_reach,
};

struct Installed final {
	const void *code{};
	InstallStatus status{InstallStatus::arena_full};
};

/* Places the unit `words` in `arena`, resolves its fixups for that place and
 * the thunk copy of its slab, and stores it. `words` hold the resolved unit
 * afterwards. */
[[nodiscard]] Installed install(jit::detail::ExecutableArena &arena,
				std::span<std::uint32_t> words,
				const FixupTable &fixups) noexcept;

/* Runs the unit of `length` instructions at `code`: a dispatch enters at its
 * charge with the dispatch's budget, and the AOT step (`step`) past it with a
 * budget no charge can empty, so that it retires exactly the unit's own
 * instructions and never chains. A dispatch that must enter no unit with a
 * store (`tracked`, the unit at `code` has none) takes the tracked dispatch
 * budget (v2_abi.hpp). `context` holds the sites of the arena the unit is in.
 * Returns pack_jit_result(event, retired). */
[[nodiscard]] std::uint64_t enter(::uml::cpu::arm64::CpuState &cpu,
				  ::uml::memory::Tlb &tlb,
				  RuntimeContext &context, const void *code,
				  std::size_t length, bool step,
				  bool tracked = false) noexcept;

} // namespace uml::cpu::arm64::jit::v2

extern "C" {
/* Runs the unit at `entry` on `cpu` and returns pack_jit_result(event,
 * retired): see v2_trampolines.S. The first word of a unit is its charge, so
 * a dispatch enters at the unit with dispatch_budget for both budgets and the
 * AOT step at charge_bytes with step_budget and step_b0(). */
[[nodiscard]] std::uint64_t uml_arm64_jit_v2_enter(
	::uml::cpu::arm64::CpuState *cpu, ::uml::memory::Tlb *tlb,
	const void *entry, std::int64_t budget, std::int64_t b0,
	::uml::cpu::arm64::jit::v2::RuntimeContext *context) noexcept;
}
