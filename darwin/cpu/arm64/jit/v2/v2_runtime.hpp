// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/arm64/cpu_state.hpp"
#include "cpu/arm64/jit/jit_arena.hpp"
#include "cpu/arm64/jit/jit_publication.hpp"
#include "cpu/arm64/jit/v2/v2_abi.hpp"
#include "cpu/arm64/jit/v2/v2_fixups.hpp"
#include "cpu/arm64/jit/v2/v2_unit.hpp"
#include "memory/tlb.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <type_traits>

namespace uml::cpu::arm64::jit::v2 {

/* An arena's slabs for v2 are as large as the range of B, so that the thunk
 * copy at a slab's start is within reach of every unit in it (the design's
 * 64 MiB: half of B's 128 MiB, with the whole slab between a unit and it). */
inline constexpr std::size_t slab_bytes = std::size_t{64} * 1024 * 1024;
static_assert(slab_bytes <= std::size_t{128} * 1024 * 1024,
    "a BL anywhere in a slab reaches the slab's copy of a routine");

/* The code every slab of a v2 arena begins with: the exits of units. */
[[nodiscard]] std::span<const std::uint32_t> thunk_words() noexcept;

/* The side record of a cold stub of a memory access (the stub is three words
 * of the unit: it names its record's number and leaves for the thunk's
 * mem_slow entry, which finds the record by that number in the arena's
 * table). The thunk reads `pc` and `refund`. */
struct MemSite final {
    /* The guest PC of the instruction. */
    std::uint64_t pc{};
    /* What the exit adds back to the budget: the instructions of the unit
	 * from this one to its end (the unit's charge took the whole length). */
    std::uint32_t refund{};
    /* The guest word, which the helper runs. */
    std::uint32_t instruction{};
    /* Where the unit goes on after a refill that proved the access, as a
	 * byte offset from the base of the arena (SiteTable::base), or zero when
	 * the stub is no TLB miss (a check that failed) and is never a refill.
	 * The offset is from the arena, not from its slab: an arena of several
	 * slabs has one table. */
    std::uint32_t resume{};
    /* How many bytes from the address the access covers (a pair's two
	 * registers included). */
    std::uint16_t span{};
    Helper helper{Helper::memory};
    /* Whether the access writes. */
    std::uint8_t write : 1 {};
    /* The access is through SP, whose alignment the stub is also reached
	 * for: a misaligned SP is the terminal exit with no refill. */
    std::uint8_t sp_base : 1 {};
    /* The site is a run's: the helper runs its first access alone. */
    std::uint8_t run : 1 {};
    /* The alignment its address needs for the translation to serve it, as
	 * a power of two: an ordered or atomic access that is not aligned is the
	 * helper's, which raises its alignment fault, whatever the page holds. */
    std::uint8_t align_log2 : 3 {};
    /* Zero.  The flags byte has no padding, so the thunk's test of it reads
	 * only what a member wrote. */
    std::uint8_t reserved : 2 {};

    [[nodiscard]] std::uint64_t align() const noexcept {
        return std::uint64_t{1} << align_log2;
    }
};

static_assert(offsetof(MemSite, pc) == UML_V2_SITE_PC);
static_assert(offsetof(MemSite, refund) == UML_V2_SITE_REFUND);
/* The table holds one for each 64 bytes of arena, and the cache budget
 * charges it at its capacity. */
static_assert(sizeof(MemSite) == 24);
/* The thunk retries a displaced read by itself (v2_trampolines.S) for a site
 * whose helper is Helper::memory, which is zero, with every flag clear: a
 * read through a register other than SP, at no alignment.  It reads the
 * helper and the flags as one halfword, which no padding shares. */
static_assert(static_cast<unsigned>(Helper::memory) == 0);
static_assert(offsetof(MemSite, span) == UML_V2_SITE_SPAN);
static_assert(offsetof(MemSite, helper) == UML_V2_SITE_KIND);
static_assert(sizeof(Helper) == 1 && UML_V2_SITE_KIND + 2 == sizeof(MemSite));
static_assert(std::has_unique_object_representations_v<MemSite>);

/* The sites an arena of `arena_bytes` may have records for: one for each 64
 * bytes (an access takes at least 36: its probe, the access and its stub, and
 * the units of a compiler's workload average about 90 bytes of arena for each
 * site), and the sites of one unit at the least. A table at its capacity
 * recycles the cache when the next unit is compiled, as a full arena does, so
 * that the records stay within about two fifths of the arena's size in
 * memory. */
inline constexpr std::size_t site_bytes_per_record = 64;

[[nodiscard]] constexpr std::size_t site_capacity(std::size_t arena_bytes) noexcept {
    const auto capacity = arena_bytes / site_bytes_per_record;
    return capacity < UnitBuilder::maximum_sites ? UnitBuilder::maximum_sites : capacity;
}

/* A table of no arena holds the records of one unit of the most a builder
 * keeps: a unit that an empty table refused would be refused on every
 * attempt. */
static_assert(site_capacity(0) >= UnitBuilder::maximum_sites);

/* The sites of one executor's arena, in the order their units were placed in
 * it: a stub carries the index of its site, which a unit is numbered with
 * when it is placed (install) from the size of the table, and whose records
 * are added after it in the same order (register_sites). The table is
 * cleared with the arena, so a unit that is placed again after a reset is
 * numbered again from the new size. */
class SiteTable final {
public:
    /* A table of at most `capacity` sites. */
    explicit SiteTable(std::size_t capacity) noexcept : capacity_{capacity} {}
    ~SiteTable();
    SiteTable(const SiteTable&) = delete;
    SiteTable& operator=(const SiteTable&) = delete;

    /* Makes room for `count` more sites. False when there is none (the table
	 * would hold more than its capacity, or the memory is not there), and no
	 * site may be added then. */
    [[nodiscard]] bool reserve_more(std::size_t count) noexcept;
    /* Adds a site; the room was reserved. */
    void add(const MemSite& site) noexcept;
    /* The site numbered `number`, or none for a number that no record has
	 * (a stub that was never numbered carries unnumbered_site). */
    [[nodiscard]] const MemSite* find(std::uint64_t number) const noexcept;
    /* The record of a straddle member's call, which returned to the word
	 * `offset` bytes from the arena's base: the one whose label is the word
	 * after it. Records are added in the order their code was placed, and
	 * the labels of a unit's sites ascend in the order they were added, so
	 * the nonzero labels ascend over the table: an index of the first label
	 * in each 4 KiB of the arena bounds the binary search, which steps over
	 * the records that have none. A table that was added labels out of order
	 * is searched whole. None for a word that is no member's return. */
    [[nodiscard]] const MemSite* find_return(std::uint64_t offset) const noexcept;
    /* The bytes of the index that a table of `capacity` sites holds beside
     * its records: the cache budget charges them with the records. */
    [[nodiscard]] static constexpr std::size_t index_bytes(std::size_t capacity) noexcept {
        return ((capacity * site_bytes_per_record >> bucket_shift) + 1) * sizeof(std::uint32_t);
    }
    /* Drops every site and retains the reserved table. */
    void clear() noexcept;
    [[nodiscard]] std::size_t size() const noexcept {
        return begin_ == nullptr ? 0 : static_cast<std::size_t>(next_ - begin_);
    }
    [[nodiscard]] std::size_t capacity() const noexcept {
        return capacity_;
    }
    /* The base of the arena that the records' resume offsets are from: set
	 * once, before a unit is registered. */
    void set_base(const void* arena_base) noexcept {
        base_ = arena_base;
    }
    [[nodiscard]] const void* base() const noexcept {
        return base_;
    }

private:
    const void* base_{};
    std::size_t capacity_;
    MemSite* begin_{};
    MemSite* next_{};
    MemSite* end_{};
    /* The index of find_return: for each 4 KiB of the arena that the labels
     * reach, the index of the first record whose label is in it or beyond. A
     * label past the last bucket takes the last. */
    static constexpr unsigned bucket_shift = 12;
    std::uint32_t* buckets_{};
    std::size_t bucket_count_{};
    std::size_t filled_{};
    std::uint32_t last_resume_{};
    bool ordered_{true};

    friend struct RuntimeContext;
};

struct RuntimeContext;
struct LinkState;

/* What a refill returns: where to resume and the host address less the
 * address (MOPS returns the updated source instead), or no label and the
 * site the terminal exit runs. */
struct RefillResult final {
    std::uint64_t resume{};
    std::uint64_t value{};
};

enum class MopsAdmission : std::uint32_t {
    resume = 0,
    mode = UML_V2_MOPS_MODE,
    tagged = UML_V2_MOPS_TAGGED,
    crossing = UML_V2_MOPS_CROSSING,
    source_miss = UML_V2_MOPS_READ_MISS,
    destination_miss = UML_V2_MOPS_WRITE_MISS,
    oversize = UML_V2_MOPS_OVERSIZE,
};

/* The two entries the thunk calls (v2_layout.h: UML_V2_CTX_*). */
struct ContextEntries final {
    /* The thunk's refill: `stub` is the number of the cold stub that was
	 * reached (its site's index in the table), `address` the untagged
	 * address of the access (nothing when
	 * the stub was reached by a failed check of SP's alignment, which
	 * `guest_sp` says), `guest_sp` the guest's SP. It translates the page for
	 * the site's access and resumes the unit only when that succeeded and
	 * the whole span of the site lies in the page; every other case is the
	 * site's terminal exit. It runs under the host's FP environment, between
	 * the thunk's save and restore of the guest's registers. For MOPS,
	 * address carries the source, and frame and saved are the unit and
	 * bridge save areas. The budget also identifies one-block execution. */
    RefillResult (*refill)(RuntimeContext*, ::uml::memory::Tlb*, std::uint64_t stub,
        std::uint64_t address, std::uint64_t guest_sp, std::byte* frame, std::byte* saved,
        std::int64_t budget) noexcept;
    /* The terminal exit's helper: the semantic helper of the site's
	 * instruction, run on CpuState once the thunk has stored the state, with
	 * the PC at the instruction; a misaligned SP of an ordinary access is the
	 * alignment fault. Returns
	 * pack_jit_result(event, retired) for the instruction alone. */
    std::uint64_t (*terminal)(::uml::cpu::arm64::CpuState*, ::uml::memory::Tlb*, const MemSite*,
        RuntimeContext*, MopsAdmission) noexcept;
};

static_assert(offsetof(ContextEntries, refill) == UML_V2_CTX_REFILL);
static_assert(offsetof(ContextEntries, terminal) == UML_V2_CTX_TERMINAL);

/* The number the stub of a one-instruction unit carries, which no table of
 * sites reaches (RuntimeContext::single_site). */
inline constexpr std::uint32_t single_site_number = unnumbered_site - 1U;

/* The capacity of the site table of a context made with no other. */
inline constexpr std::size_t default_site_capacity = std::size_t{1} << 16;

/* An executor's state that its units reach through the frame: the entries
 * the thunk calls, and the sites of the arena's stubs. It also holds the
 * builder that the executor's compiles lower a unit into. */
struct RuntimeContext final {
    explicit RuntimeContext(std::size_t site_capacity = default_site_capacity) noexcept;
    ~RuntimeContext();
    static constexpr auto base_offset = offsetof(SiteTable, base_);
    static constexpr auto begin_offset = offsetof(SiteTable, begin_);
    static constexpr auto next_offset = offsetof(SiteTable, next_);
    RuntimeContext(const RuntimeContext&) = delete;
    RuntimeContext& operator=(const RuntimeContext&) = delete;

    ContextEntries entries;
    /* How the next unit is entered (UML_V2_FLAG_*), set before each run. */
    std::uint64_t flags{};
    /* The table of indirect targets the next unit probes and the tag of its
	 * keys, set before each run (a context with no links probes a table that
	 * names nothing). The entry also written by the exits: the patch word of
	 * the link site the unit left through, and whether it left through an
	 * indirect branch that missed; the executor clears both before each run. */
    const IndirectEntry* itab{empty_indirect_table()};
    std::uint64_t tag{std::uint64_t{1} << 51U};
    const void* site{};
    std::uint64_t indirect_miss{};
    /* The word of an atomic that a terminal exit left to the dispatcher
	 * (Helper::exclusive), or zero: the dispatcher runs it once the unit's
	 * publication has ended, and clears it before each unit. */
    std::uint32_t deferred_exclusive{};
    /* What a measurement build's units counted (UML_V2_CTX_PROBE_HITS). */
    std::uint32_t probe_hits{};
    /* Where a unit compiled to record its stores writes them
	 * (UML_V2_CTX_STORES): the executor's array of one range for each
	 * instruction of a unit, which it sets once. */
    JitStoreRange* tracked_stores{};
    void (*sme_enter)() noexcept;
    void (*sme_leave)() noexcept;
    SiteTable sites;
    UnitBuilder unit;
    /* The links between units, which the executor makes (null for a context
	 * that only runs units one at a time). */
    std::unique_ptr<LinkState> links;
    /* The record of the one stub that a unit of one instruction, placed in an
	 * arena of its own, carries (single_site_number): the record is not in
	 * the table, which only grows with its arena, and the resume offset is
	 * from the base of that arena, `single_base`. */
    MemSite single_site;
    const void* single_base{};
    /* The store publication state of the executor that runs the units, set
	 * once by it. A context with no executor reads idle. */
    const std::atomic<JitStoreState>* store_state;
};

/* The guard has already resolved MOPS' site. The ordinary stubs pass a
 * 32-bit number, including the single-instruction form, and a straddle
 * member's call passes the offset of its return with a bit set. The offset of
 * a call from below the table's base wraps into the marker's bit as well: no
 * site has both bits, so it names none. */
[[nodiscard]] inline const MemSite* refill_site(
    const RuntimeContext& context, std::uint64_t stub) noexcept {
    constexpr auto marker = std::uint64_t{1} << UML_V2_MOPS_SITE_BIT;
    constexpr auto call = std::uint64_t{1} << UML_V2_CALL_SITE_BIT;
    if ((stub & call) != 0)
        return (stub & marker) != 0 ? nullptr : context.sites.find_return(stub & ~call);
    if ((stub & marker) != 0)
        return reinterpret_cast<const MemSite*>(stub & ~marker);
    return stub == single_site_number ? &context.single_site : context.sites.find(stub);
}

static_assert(
    offsetof(RuntimeContext, sites) + RuntimeContext::base_offset == UML_V2_CTX_SITE_BASE);
static_assert(
    offsetof(RuntimeContext, sites) + RuntimeContext::begin_offset == UML_V2_CTX_SITE_BEGIN);
static_assert(
    offsetof(RuntimeContext, sites) + RuntimeContext::next_offset == UML_V2_CTX_SITE_NEXT);
static_assert(offsetof(MemSite, instruction) == UML_V2_SITE_INSTRUCTION);
static_assert(offsetof(MemSite, resume) == UML_V2_SITE_RESUME);
static_assert(offsetof(::uml::memory::Tlb, entries) == 0);
static_assert(::uml::memory::tlb_index_bits == UML_V2_TLB_INDEX_BITS);
static_assert(sizeof(::uml::memory::TlbEntry) == 32);
static_assert(offsetof(::uml::memory::TlbEntry, read_page) == 0);
static_assert(offsetof(::uml::memory::TlbEntry, write_page) == 16);
/* The shared straddle check loads a half's key and its delta with one LDP
 * (v2_trampolines.S). */
static_assert(offsetof(::uml::memory::TlbEntry, read_data_minus_address) == 8);
static_assert(offsetof(::uml::memory::TlbEntry, write_data_minus_address) == 24);

static_assert(offsetof(RuntimeContext, entries) == 0);
static_assert(offsetof(RuntimeContext, flags) == UML_V2_CTX_FLAGS);
static_assert(UML_V2_CTX_FLAGS == sizeof(ContextEntries));
static_assert(offsetof(RuntimeContext, itab) == UML_V2_CTX_ITAB);
static_assert(offsetof(RuntimeContext, tag) == UML_V2_CTX_TAG);
static_assert(offsetof(RuntimeContext, site) == UML_V2_CTX_SITE);
static_assert(offsetof(RuntimeContext, indirect_miss) == UML_V2_CTX_INDIRECT);
static_assert(offsetof(RuntimeContext, probe_hits) == UML_V2_CTX_PROBE_HITS);
/* The measurement build's word is the padding that followed the deferred
 * atomic, so the context is no larger for it. */
static_assert(
    offsetof(RuntimeContext, deferred_exclusive) + sizeof(std::uint32_t) == UML_V2_CTX_PROBE_HITS);
static_assert(
    UML_V2_CTX_PROBE_HITS + sizeof(std::uint32_t) == offsetof(RuntimeContext, tracked_stores));
static_assert(offsetof(RuntimeContext, tracked_stores) == UML_V2_CTX_STORES);
static_assert(offsetof(RuntimeContext, sme_enter) == UML_V2_CTX_SME_ENTER);
static_assert(offsetof(RuntimeContext, sme_leave) == UML_V2_CTX_SME_LEAVE);

/* The bytes of context that the cache budget has always charged an executor
 * of the v2 backend: what the context held when the budgets were derived.
 * What it holds beyond them (the builder's headroom, the pointers and the
 * record of a later stage) is paid by the executor's compile arena, which is
 * that much smaller (jit_v2_compile_arena_bytes), so the bytes an executor
 * of the backend is accounted at, and the arena, the tables and the region
 * a device is prepared from, are what they were at every budget. */
inline constexpr std::size_t funded_context_bytes = 13'512;
static_assert(sizeof(RuntimeContext) >= funded_context_bytes);
/* The most the context may hold: the least per-executor budget that funds the
 * backend charges it, and the compile arena pays the growth over
 * funded_context_bytes (jit_v2_compile_arena_bytes). */
inline constexpr std::size_t maximum_context_bytes = 26'272;
static_assert(sizeof(RuntimeContext) <= maximum_context_bytes,
    "the runtime context outgrew what the least budget holds");

/* Makes `arena` a v2 arena: slabs of slab_bytes, each with the thunks. */
inline void use_slabs(jit::detail::ExecutableArena& arena) noexcept {
    arena.enable_slabs(thunk_words(), slab_bytes);
}

enum class InstallStatus : std::uint8_t {
    installed,
    /* The arena has no room for the unit. */
    arena_full,
    /* A displacement of the unit does not reach: the unit is refused and
	 * none of it is stored. An arena without slabs has no thunks to reach.
	 * Also a unit whose stubs cannot be numbered from the base it is given. */
    out_of_reach,
};

struct Installed final {
    const void* code{};
    InstallStatus status{InstallStatus::arena_full};
};

/* Places `unit` in `arena`, numbers its stubs from `site_base` (the size of
 * the arena's table of sites, into which register_sites adds the unit's
 * records after the unit is placed), resolves its fixups for that place and
 * the thunk copy of its slab, and stores it. The unit's words hold the
 * numbered and resolved unit afterwards; placing it again, after a reset of
 * the arena, numbers it again. */
[[nodiscard]] Installed install(
    jit::detail::ExecutableArena& arena, UnitBuilder& unit, std::uint32_t site_base) noexcept;

/* The same for words that the caller has numbered or that hold no stub: a stub
 * that was never numbered carries unnumbered_site and takes the fatal exit. */
[[nodiscard]] Installed install(jit::detail::ExecutableArena& arena, std::span<std::uint32_t> words,
    const FixupTable& fixups) noexcept;

/* Records the stub of the one-instruction unit `unit`, placed at `code` in an
 * arena based at `arena_base` after install() numbered it from
 * single_site_number, as the context's single site. False (nothing changed)
 * when the unit has more than one stub or does not lie within 32 bits of the
 * base. */
[[nodiscard]] bool register_single_site(RuntimeContext& context, const UnitBuilder& unit,
    const void* code, const void* arena_base) noexcept;

/* Adds the records of a placed unit's stubs to `table`, which must hold
 * exactly the `site_base` sites the unit was numbered from. False (nothing
 * added) when it does not: the unit's stubs would name other units' records. */
[[nodiscard]] bool register_sites(
    SiteTable& table, const UnitBuilder& unit, const void* code, std::uint32_t site_base) noexcept;

/* Runs the unit of `length` instructions at `code`: a dispatch enters at its
 * charge with the dispatch's budget, and the AOT step (`step`) past it with a
 * budget no charge can empty, so that it retires exactly the unit's own
 * instructions and never chains. A dispatch that must enter no unit with a
 * store (`tracked`, the unit at `code` has none) takes the tracked dispatch
 * budget (v2_abi.hpp). `context` holds the sites of the arena the unit is in.
 * Returns pack_jit_result(event, retired). */
[[nodiscard]] std::uint64_t enter(::uml::cpu::arm64::CpuState& cpu, ::uml::memory::Tlb& tlb,
    RuntimeContext& context, const void* code, std::size_t length, bool step,
    bool tracked = false) noexcept;

} // namespace uml::cpu::arm64::jit::v2

extern "C" {
/* Runs the unit at `entry` on `cpu` and returns pack_jit_result(event,
 * retired): see v2_trampolines.S. The first word of a unit is its charge, so
 * a dispatch enters at the unit with dispatch_budget for both budgets and the
 * AOT step at charge_bytes with step_budget and step_b0(). */
[[nodiscard]] std::uint64_t uml_arm64_jit_v2_enter(::uml::cpu::arm64::CpuState* cpu,
    ::uml::memory::Tlb* tlb, const void* entry, std::int64_t budget, std::int64_t b0,
    ::uml::cpu::arm64::jit::v2::RuntimeContext* context) noexcept;
}
