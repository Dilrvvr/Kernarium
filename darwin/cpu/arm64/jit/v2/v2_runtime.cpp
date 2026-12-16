// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/arm64/jit/v2/v2_runtime.hpp"

#include "cpu/arm64/jit/v2/v2_links.hpp"

#include "cpu/arm64/code_synchronization.hpp"
#include "cpu/arm64/detail/memory_copy_set.hpp"
#include "cpu/arm64/fp_environment.hpp"
#include "cpu/arm64/jit/jit_semantic_memory.hpp"
#include "cpu/arm64/jit/jit_sme_transition.hpp"
#include "uml_darwin_guest.h"

#include <algorithm>
#include <bit>
#include <cassert>
#include <cstring>
#include <limits>
#include <new>

extern "C" {
/* The thunk and its layout table (v2_trampolines.S). */
extern const std::uint32_t uml_arm64_jit_v2_thunk[];
extern const std::uint32_t uml_arm64_jit_v2_thunk_layout[];
}

namespace uml::cpu::arm64::jit::v2 {

namespace {

/* The layout table's words: the thunk's size in bytes, then the offset of
 * each exit's entry, in this order. */
enum Layout : std::size_t {
    layout_bytes,
    layout_continued,
    layout_system_call,
    layout_memory_fault,
    layout_illegal,
    layout_breakpoint,
    layout_memory_slow,
    layout_link,
    layout_indirect,
    layout_mops,
    /* The straddle's entries: the six sizes (1 to 32 bytes) of a read, then of
     * a write. */
    layout_straddle,
    layout_straddle_sizes = 6,
};

[[nodiscard]] bool exit_slot(Event event, std::size_t& slot) noexcept {
    switch (event) {
    case Event::continued:
        slot = layout_continued;
        return true;
    case Event::system_call:
        slot = layout_system_call;
        return true;
    case Event::memory_fault:
        slot = layout_memory_fault;
        return true;
    case Event::illegal_instruction:
        slot = layout_illegal;
        return true;
    case Event::breakpoint:
        slot = layout_breakpoint;
        return true;
    default:
        return false;
    }
}

} // namespace

std::span<const std::uint32_t> thunk_words() noexcept {
    return {uml_arm64_jit_v2_thunk,
        uml_arm64_jit_v2_thunk_layout[layout_bytes] / sizeof(std::uint32_t)};
}

bool thunk_has_exit(Event event) noexcept {
    std::size_t slot{};
    return exit_slot(event, slot);
}

std::uint32_t thunk_exit_offset(Event event) noexcept {
    std::size_t slot{};
    return exit_slot(event, slot) ? uml_arm64_jit_v2_thunk_layout[slot] : 0U;
}

std::uint32_t thunk_memory_slow_offset() noexcept {
    return uml_arm64_jit_v2_thunk_layout[layout_memory_slow];
}

std::uint32_t thunk_straddle_offset(bool write, unsigned span) noexcept {
    if (!straddle_span_supported(span))
        return 0U;
    return uml_arm64_jit_v2_thunk_layout[layout_straddle + (write ? layout_straddle_sizes : 0U) +
        static_cast<std::size_t>(std::countr_zero(span))];
}

std::uint32_t thunk_link_offset() noexcept {
    return uml_arm64_jit_v2_thunk_layout[layout_link];
}

std::uint32_t thunk_indirect_offset() noexcept {
    return uml_arm64_jit_v2_thunk_layout[layout_indirect];
}

std::uint32_t thunk_mops_offset() noexcept {
    return uml_arm64_jit_v2_thunk_layout[layout_mops];
}

SiteTable::~SiteTable() {
    if (begin_ != nullptr) {
        std::allocator<MemSite>{}.deallocate(begin_, capacity_);
        std::allocator<std::uint32_t>{}.deallocate(buckets_, bucket_count_);
    }
}

bool SiteTable::reserve_more(std::size_t count) noexcept {
    if (begin_ != nullptr)
        return count <= static_cast<std::size_t>(end_ - next_);
    if (count > capacity_)
        return false;
    if (count == 0)
        return true;
    /* An arena holds a site for 64 bytes at the most (site_bytes_per_record),
     * and a smaller one reaches fewer buckets than this holds. */
    const auto buckets = (capacity_ * site_bytes_per_record >> bucket_shift) + 1;
    try {
        /* Reserve the funded backing once. Only installed records are
		 * constructed, so unused pages need no first touch. */
        begin_ = std::allocator<MemSite>{}.allocate(capacity_);
        try {
            buckets_ = std::allocator<std::uint32_t>{}.allocate(buckets);
        } catch (const std::bad_alloc&) {
            std::allocator<MemSite>{}.deallocate(begin_, capacity_);
            begin_ = nullptr;
            return false;
        }
    } catch (const std::bad_alloc&) {
        return false;
    }
    bucket_count_ = buckets;
    next_ = begin_;
    end_ = begin_ + capacity_;
    return true;
}

void SiteTable::clear() noexcept {
    next_ = begin_;
    filled_ = 0;
    last_resume_ = 0;
    ordered_ = true;
}

void SiteTable::add(const MemSite& site) noexcept {
    const auto index = static_cast<std::uint32_t>(next_ - begin_);
    std::construct_at(next_++, site);
    if (site.resume == 0)
        return;
    if (site.resume < last_resume_)
        ordered_ = false;
    last_resume_ = site.resume;
    const auto bucket = std::min<std::size_t>(site.resume >> bucket_shift, bucket_count_ - 1);
    while (filled_ <= bucket)
        buckets_[filled_++] = index;
}

const MemSite* SiteTable::find(std::uint64_t number) const noexcept {
    return number < size() ? begin_ + number : nullptr;
}

const MemSite* SiteTable::find_return(std::uint64_t offset) const noexcept {
    /* The label of the member is the word the call returns to, and the
     * word after it. */
    const auto label = offset + sizeof(std::uint32_t);
    if (begin_ == nullptr)
        return nullptr;
    if (!ordered_) {
        for (auto* record = begin_; record != next_; ++record) {
            if (record->resume != 0 && record->resume == label)
                return record;
        }
        return nullptr;
    }
    const auto bucket = std::min<std::uint64_t>(label >> bucket_shift, bucket_count_ - 1);
    if (bucket >= filled_)
        return nullptr;
    std::size_t low = buckets_[bucket];
    std::size_t high = bucket + 1 < filled_ ? buckets_[bucket + 1] : size();
    while (low < high) {
        const auto middle = low + (high - low) / 2;
        auto probe = middle;
        while (probe < high && begin_[probe].resume == 0)
            ++probe;
        if (probe == high) {
            high = middle;
        } else if (begin_[probe].resume < label) {
            low = probe + 1;
        } else if (begin_[probe].resume > label) {
            high = middle;
        } else {
            return begin_ + probe;
        }
    }
    return nullptr;
}

namespace {

/* The site a stub that no record numbers takes the terminal exit of. */
constexpr MemSite unknown_site{.helper = Helper::fatal};

/* What a context with no executor reads as its publication state. */
const std::atomic<JitStoreState> no_publication{JitStoreState::idle};

template <typename T> [[nodiscard]] T frame_load(const std::byte* frame, unsigned offset) noexcept {
    T value;
    std::memcpy(&value, frame + offset, sizeof(value));
    return value;
}

[[nodiscard]] RefillResult resume_mops(const RuntimeContext& context, const MemSite& site,
    ::uml::memory::Tlb& tlb, std::uint64_t source, std::byte* frame, std::byte* saved) noexcept {
    const RefillResult terminal{0, reinterpret_cast<std::uint64_t>(&site)};
    /* The one condition under which the chunk may be stored as the unit's
	 * native stores are, without exclusive_memory_mutex: the dispatch holds
	 * its store publication in the direct state. A software reservation is
	 * made only inside the exclusive operation gate, which first waits for
	 * every publication to end, and a publication that finds a reservation
	 * is tracked. So while the state is direct no vCPU holds a reservation
	 * and none can take one, and the locked store would invalidate nothing.
	 * In any other state the terminal helper takes the sequence, and it
	 * locks. */
    if (context.store_state->load(std::memory_order_relaxed) != JitStoreState::direct)
        return terminal;
    const auto family = arm64::detail::decode_mops(site.instruction).family;
    auto& cpu = *frame_load<CpuState*>(frame, UML_V2_SLOT_CPU);
    auto destination = frame_load<std::uint64_t>(frame, UML_V2_SLOT_SITE);
    auto count = frame_load<std::uint64_t>(frame, UML_V2_SLOT_SPILL);

    /* The owning executor keeps both cached translations live across this
	 * call. The epilogue uses them for one region, with no page to resolve
	 * after its first store. A failing epilogue has made no stores. */
#ifndef NDEBUG
    const auto contains = [count](std::uint64_t address) {
        return count <= DARWIN_UML_GUEST_PAGE_SIZE - (address & (DARWIN_UML_GUEST_PAGE_SIZE - 1));
    };
    const auto entry = [&tlb](std::uint64_t address) -> const auto& {
        const auto key = address >> DARWIN_UML_GUEST_PAGE_SHIFT;
        return tlb.entries[key & (::uml::memory::tlb_entry_count - 1)];
    };
    assert(count == 0 ||
        (contains(destination) &&
            entry(destination).write_page == (destination >> DARWIN_UML_GUEST_PAGE_SHIFT)));
    assert(count == 0 || family == arm64::detail::MopsFamily::set ||
        (contains(source) && entry(source).read_page == (source >> DARWIN_UML_GUEST_PAGE_SHIFT)));
#endif
    const auto resume = reinterpret_cast<std::uint64_t>(context.sites.base()) + site.resume;
    std::uint32_t flags{};
    if (execute_resumable_mops(cpu, tlb, family, {destination, count, source, flags}) !=
        arm64::detail::MopsOutcome::complete)
        return terminal;
    const auto* record = &site;
    std::memcpy(frame + UML_V2_SLOT_SITE, &record, sizeof(record));
    std::memcpy(frame + UML_V2_SLOT_SPILL, &destination, sizeof(destination));
    const std::uint64_t nzcv = flags;
    std::memcpy(saved + UML_V2_BRIDGE_X30 + 8, &nzcv, sizeof(nzcv));
    return {resume, source};
}

RefillResult refill(RuntimeContext* context, ::uml::memory::Tlb* tlb, std::uint64_t number,
    std::uint64_t address, std::uint64_t guest_sp, std::byte* frame, std::byte* saved,
    std::int64_t) noexcept {
    /* A stub of the one-instruction unit has its record in the context and
	 * its label in the arena that unit was placed in. */
    const bool single = number == single_site_number;
    const auto* site = refill_site(*context, number);
    if (site == nullptr)
        return {0, reinterpret_cast<std::uint64_t>(&unknown_site)};
    if (site->helper == Helper::mops_resumable)
        return resume_mops(*context, *site, *tlb, address, frame, saved);
    const auto terminal = RefillResult{0, reinterpret_cast<std::uint64_t>(site)};
    /* A check that failed, not a miss: SP's alignment comes before the
	 * access, whatever the address register holds. */
    if (site->resume == 0 || (site->sp_base && (guest_sp & 15U) != 0))
        return terminal;
    /* An access the translation serves only aligned: the page being there
	 * does not admit it. */
    if ((address & (site->align() - 1U)) != 0U)
        return terminal;
    /* The page's translation serves the access only when every byte of its
	 * span is in that page: anything else (a page crossing, a fault) is for
	 * the semantic helper, which does it exactly. */
    if ((address & (DARWIN_UML_GUEST_PAGE_SIZE - 1U)) + site->span > DARWIN_UML_GUEST_PAGE_SIZE)
        return terminal;
    auto* host = tlb->translate(
        address, site->write ? ::uml::memory::Access::write : ::uml::memory::Access::read);
    if (host == nullptr)
        return terminal;
    const auto* base = single ? context->single_base : context->sites.base();
    return {reinterpret_cast<std::uint64_t>(base) + site->resume,
        reinterpret_cast<std::uint64_t>(host) - address};
}

std::uint64_t terminal(::uml::cpu::arm64::CpuState* cpu, ::uml::memory::Tlb* tlb,
    const MemSite* site, RuntimeContext* context, MopsAdmission) noexcept {
    switch (site->helper) {
    case Helper::memory:
        /* The stub is reached for a misaligned SP before any access. */
        if (site->sp_base && (cpu->sp & 15U) != 0)
            return uml_arm64_jit_alignment_fault(cpu, tlb, site->instruction);
        return uml_arm64_jit_execute_memory(cpu, tlb, site->instruction);
    case Helper::pair:
        /* The helper checks SP's alignment itself, and reports the
		 * address register as the guest has it. */
        return uml_arm64_jit_execute_pair(cpu, tlb, site->instruction);
    case Helper::ordered:
        return uml_arm64_jit_execute_ordered(cpu, tlb, site->instruction);
    case Helper::semantic:
        /* The helper raises the alignment fault itself, SP's included. */
        return uml_arm64_jit_execute_memory(cpu, tlb, site->instruction);
    case Helper::exclusive:
        /* The helper takes the reservation gate, which a unit's store
		 * publication must not hold: the dispatcher runs the word after
		 * the unit's publication ends. */
        context->deferred_exclusive = site->instruction;
        return pack_jit_result(Event::continued, 0);
    case Helper::structure:
        /* The helper checks SP's alignment too. */
        return uml_arm64_jit_execute_simd_structure(cpu, tlb, site->instruction);
    case Helper::fault:
        /* The translation that failed recorded the address and the
		 * access. */
        return pack_jit_result(Event::memory_fault, 0);
    case Helper::code_synchronize: {
        /* For IC IVAU, the address is the
		 * register's, with the top byte dropped where the guest ignores
		 * it and zero for the zero register, the PC is the next
		 * instruction's, and the word counts as retired. An address the
		 * address space maps nothing at leaves a note that the executor
		 * turns into a read fault at this instruction, which it takes
		 * back from the PC and the retired count. The bridge is host
		 * C++, so it runs under the host's FP environment, which a
		 * unit that used the guest's has not restored. */
        ::uml::cpu::arm64::restore_native_fp_environment(*cpu);
        const unsigned source = site->instruction & 31U;
        std::uint64_t address = 0;
        if (source != 31U) {
            address = cpu->registers[source];
            if (cpu->tbi_enabled)
                address &= (std::uint64_t{1} << 56) - 1U;
        }
        uml_arm64_guest_code_synchronize(address);
        cpu->pc += sizeof(std::uint32_t);
        return pack_jit_result(Event::continued, 1);
    }
    case Helper::mops:
        /* Execute the stage in isolation: the prologue
		 * formats the registers, the epilogue transfers and restarts. */
        return uml_arm64_jit_execute_mops(cpu, tlb, site->instruction, 1U);
    case Helper::mops_sequence:
    case Helper::mops_resumable:
        /* The prologue, the main stage and the epilogue, which retires
		 * the first two before it faults. */
        return uml_arm64_jit_execute_mops(cpu, tlb, site->instruction, 3U);
    case Helper::sm0_spill:
        return uml_arm64_jit_execute_sm0_spill(cpu, tlb, site->instruction);
    case Helper::sme_svcr:
        return uml_arm64_jit_write_svcr(cpu, tlb, site->instruction);
    case Helper::sme_memory:
        return uml_arm64_jit_execute_sme(cpu, tlb, site->instruction);
    case Helper::fatal:
        break;
    }
    return pack_jit_result(Event::fatal, 0);
}

} // namespace

RuntimeContext::RuntimeContext(std::size_t site_capacity) noexcept
    : entries{&refill, &terminal}, sme_enter{&uml_arm64_jit_sme_enter},
      sme_leave{&uml_arm64_jit_sme_leave}, sites{site_capacity}, store_state{&no_publication} {}

RuntimeContext::~RuntimeContext() = default;

Installed install(
    jit::detail::ExecutableArena& arena, UnitBuilder& unit, std::uint32_t site_base) noexcept {
    if (!unit.number_sites(site_base))
        return {nullptr, InstallStatus::out_of_reach};
    return install(arena, unit.words(), unit.fixups());
}

Installed install(jit::detail::ExecutableArena& arena, std::span<std::uint32_t> words,
    const FixupTable& fixups) noexcept {
    const auto place = arena.placement(words.size_bytes());
    if (!place)
        return {nullptr, InstallStatus::arena_full};
    /* Without slabs there is no thunk copy for the unit to branch to. */
    if (place.thunk == nullptr ||
        !fixups.resolve(words, reinterpret_cast<std::uintptr_t>(place.code),
            reinterpret_cast<std::uintptr_t>(place.thunk)))
        return {nullptr, InstallStatus::out_of_reach};
    const auto* code = arena.store(words);
    if (code != place.code)
        return {nullptr, InstallStatus::arena_full};
    return {code, InstallStatus::installed};
}

namespace {

/* Whether the unit's whole emitted extent, placed at `code`, lies at offsets
 * of 32 bits from `arena_base` (the offsets of its records' labels): the unit
 * starts at or above it (below, the difference wraps) and ends within them. */
[[nodiscard]] bool within_offsets(
    const UnitBuilder& unit, const void* code, const void* arena_base) noexcept {
    const auto arena = reinterpret_cast<std::uint64_t>(arena_base);
    const auto base = reinterpret_cast<std::uint64_t>(code);
    const auto code_bytes = std::uint64_t{4} * unit.here();
    return base >= arena && base - arena <= std::numeric_limits<std::uint32_t>::max() - code_bytes;
}

/* The record of the stub `record` of `unit`, placed at `code` in the arena
 * based at `arena_base` (within_offsets). */
[[nodiscard]] MemSite site_record(const UnitBuilder& unit, const SiteRecord& record,
    const void* code, const void* arena_base) noexcept {
    const auto arena = reinterpret_cast<std::uint64_t>(arena_base);
    const auto base = reinterpret_cast<std::uint64_t>(code);
    MemSite site;
    site.pc = unit.pc() + 4U * std::uint64_t{record.index};
    /* The fault and the helper leave without retiring the instruction. */
    site.refund = static_cast<std::uint32_t>(unit.length()) - record.index;
    site.instruction = record.instruction;
    site.resume = record.terminal_only
        ? 0U
        : static_cast<std::uint32_t>(base - arena + 4U * std::uint64_t{record.resume_word});
    site.helper = record.helper;
    site.write = record.write;
    site.span = record.span;
    site.align_log2 = static_cast<std::uint8_t>(std::countr_zero(record.align));
    site.sp_base = record.sp_base;
    site.run = record.run;
    return site;
}

} // namespace

bool register_sites(
    SiteTable& table, const UnitBuilder& unit, const void* code, std::uint32_t site_base) noexcept {
    if (table.size() != site_base || table.base() == nullptr)
        return false;
    /* The offsets are 32 bits from the arena's base. Nothing is added
	 * otherwise. */
    if (!within_offsets(unit, code, table.base()))
        return false;
    for (const auto& record : unit.sites())
        table.add(site_record(unit, record, code, table.base()));
    return true;
}

bool register_single_site(RuntimeContext& context, const UnitBuilder& unit, const void* code,
    const void* arena_base) noexcept {
    if (arena_base == nullptr || unit.sites().size() > 1U ||
        !within_offsets(unit, code, arena_base))
        return false;
    context.single_site =
        unit.sites().empty() ? MemSite{} : site_record(unit, unit.sites()[0], code, arena_base);
    context.single_base = arena_base;
    return true;
}

std::uint64_t enter(::uml::cpu::arm64::CpuState& cpu, ::uml::memory::Tlb& tlb,
    RuntimeContext& context, const void* code, std::size_t length, bool step,
    bool tracked) noexcept {
    if (!step) {
        const auto budget = tracked ? tracked_dispatch_budget : dispatch_budget;
        return uml_arm64_jit_v2_enter(&cpu, &tlb, code, budget, budget, &context);
    }
    return uml_arm64_jit_v2_enter(&cpu, &tlb, static_cast<const std::byte*>(code) + charge_bytes,
        step_budget, step_b0(length), &context);
}

} // namespace uml::cpu::arm64::jit::v2
