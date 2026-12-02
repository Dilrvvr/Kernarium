// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/arm64/jit/v2/v2_runtime.hpp"

#include "cpu/arm64/jit/v2/v2_links.hpp"

#include "cpu/arm64/jit/jit_semantic_memory.hpp"
#include "uml_darwin_guest.h"

#include <algorithm>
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
};

[[nodiscard]] bool exit_slot(Event event, std::size_t &slot) noexcept
{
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

std::span<const std::uint32_t> thunk_words() noexcept
{
	return {uml_arm64_jit_v2_thunk,
		uml_arm64_jit_v2_thunk_layout[layout_bytes] / sizeof(std::uint32_t)};
}

bool thunk_has_exit(Event event) noexcept
{
	std::size_t slot{};
	return exit_slot(event, slot);
}

std::uint32_t thunk_exit_offset(Event event) noexcept
{
	std::size_t slot{};
	return exit_slot(event, slot) ? uml_arm64_jit_v2_thunk_layout[slot] : 0U;
}

std::uint32_t thunk_memory_slow_offset() noexcept
{
	return uml_arm64_jit_v2_thunk_layout[layout_memory_slow];
}

std::uint32_t thunk_link_offset() noexcept
{
	return uml_arm64_jit_v2_thunk_layout[layout_link];
}

std::uint32_t thunk_indirect_offset() noexcept
{
	return uml_arm64_jit_v2_thunk_layout[layout_indirect];
}

bool SiteTable::reserve_more(std::size_t count) noexcept
{
	const auto needed = sites_.size() + count;
	if (needed > capacity_)
		return false;
	if (needed <= sites_.capacity())
		return true;
	try {
		/* The one buffer of the table is the funded capacity, taken at
		 * first use. A table that grew would hold its old buffer and the
		 * new at once, which the geometry did not charge. */
		sites_.reserve(capacity_);
	} catch (const std::bad_alloc &) {
		return false;
	}
	return true;
}

void SiteTable::clear() noexcept
{
	sites_.clear();
	if (sites_.capacity() > capacity_)
		std::vector<MemSite>{}.swap(sites_);
}

void SiteTable::add(const MemSite &site) noexcept
{
	/* An address that does not follow the last site's is a placement after a
	 * reset of the arena: the records at and above it name bytes that no
	 * longer hold their stubs. */
	while (!sites_.empty() && sites_.back().stub >= site.stub)
		sites_.pop_back();
	sites_.push_back(site);
}

const MemSite *SiteTable::find(std::uint64_t stub) const noexcept
{
	const auto found = std::ranges::lower_bound(
		sites_, stub, {}, &MemSite::stub);
	return found != sites_.end() && found->stub == stub ? &*found : nullptr;
}

namespace {

/* The site a stub that no record names takes the terminal exit of. */
constexpr MemSite unknown_site{.helper = Helper::fatal};

RefillResult refill(RuntimeContext *context, ::uml::memory::Tlb *tlb,
		    std::uint64_t stub, std::uint64_t address,
		    std::uint64_t guest_sp) noexcept
{
	const auto *site = context->sites.find(stub);
	if (site == nullptr)
		return {0, reinterpret_cast<std::uint64_t>(&unknown_site)};
	const auto terminal = RefillResult{0, reinterpret_cast<std::uint64_t>(site)};
	/* A check that failed, not a miss: SP's alignment comes before the
	 * access, whatever the address register holds. */
	if (site->resume == 0 || (site->sp_base && (guest_sp & 15U) != 0))
		return terminal;
	/* An access the translation serves only aligned: the page being there
	 * does not admit it. */
	if ((address & (std::uint64_t{site->align} - 1U)) != 0U)
		return terminal;
	/* The page's translation serves the access only when every byte of its
	 * span is in that page: anything else (a page crossing, a fault) is for
	 * the semantic helper, which does it exactly. */
	if ((address & (DARWIN_UML_GUEST_PAGE_SIZE - 1U)) + site->span >
	    DARWIN_UML_GUEST_PAGE_SIZE)
		return terminal;
	auto *host = tlb->translate(address, site->write
						     ? ::uml::memory::Access::write
						     : ::uml::memory::Access::read);
	if (host == nullptr)
		return terminal;
	return {site->resume, reinterpret_cast<std::uint64_t>(host) - address};
}

std::uint64_t terminal(::uml::cpu::arm64::CpuState *cpu, ::uml::memory::Tlb *tlb,
		       const MemSite *site, RuntimeContext *context) noexcept
{
	switch (site->helper) {
	case Helper::memory:
		/* The stub is reached for a misaligned SP before any access. */
		if (site->sp_base && (cpu->sp & 15U) != 0)
			return uml_arm64_jit_alignment_fault(cpu, tlb,
							     site->instruction);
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
		 * the unit's publication, as it does for the legacy backend. */
		context->deferred_exclusive = site->instruction;
		return pack_jit_result(Event::continued, 0);
	case Helper::structure:
		/* The helper checks SP's alignment too. */
		return uml_arm64_jit_execute_simd_structure(cpu, tlb,
							    site->instruction);
	case Helper::fault:
		/* The translation that failed recorded the address and the
		 * access, as the legacy backend's own cold exit leaves them. */
		return pack_jit_result(Event::memory_fault, 0);
	case Helper::fatal:
		break;
	}
	return pack_jit_result(Event::fatal, 0);
}

} // namespace

RuntimeContext::RuntimeContext(std::size_t site_capacity) noexcept
	: entries{&refill, &terminal}, sites{site_capacity}
{
}

RuntimeContext::~RuntimeContext() = default;

Installed install(jit::detail::ExecutableArena &arena,
		  std::span<std::uint32_t> words,
		  const FixupTable &fixups) noexcept
{
	const auto place = arena.placement(words.size_bytes());
	if (!place)
		return {nullptr, InstallStatus::arena_full};
	/* Without slabs there is no thunk copy for the unit to branch to. */
	if (place.thunk == nullptr ||
	    !fixups.resolve(words, reinterpret_cast<std::uintptr_t>(place.code),
			    reinterpret_cast<std::uintptr_t>(place.thunk)))
		return {nullptr, InstallStatus::out_of_reach};
	const auto *code = arena.store(words);
	if (code != place.code)
		return {nullptr, InstallStatus::arena_full};
	return {code, InstallStatus::installed};
}

std::uint64_t enter(::uml::cpu::arm64::CpuState &cpu, ::uml::memory::Tlb &tlb,
		    RuntimeContext &context, const void *code, std::size_t length,
		    bool step, bool tracked) noexcept
{
	if (!step) {
		const auto budget = tracked ? tracked_dispatch_budget
					    : dispatch_budget;
		return uml_arm64_jit_v2_enter(&cpu, &tlb, code, budget, budget,
					      &context);
	}
	return uml_arm64_jit_v2_enter(
		&cpu, &tlb, static_cast<const std::byte *>(code) + charge_bytes,
		step_budget, step_b0(length), &context);
}

} // namespace uml::cpu::arm64::jit::v2
