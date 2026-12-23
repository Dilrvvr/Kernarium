// SPDX-License-Identifier: GPL-2.0-or-later
#include "jit_arena.hpp"
#include "jit_measurement.hpp"

#include "cpu/jit_memory/executable_memory.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <limits>
#include <memory>

namespace uml::cpu::arm64::jit::detail {

namespace {

/* The finished bytes of an arena that wait for their entries to be given back
 * (jit_memory::retire_written_pages), so that no more than this and a page
 * of each arena holds one. The call costs about as much as a page's first
 * write, and a chunk spreads it over many stores. */
constexpr std::size_t retire_chunk = 256U * 1024U;
static_assert(retire_chunk % jit_memory::host_page_bytes == 0);

/* The records a block can need that the table does not hold yet: its own,
 * the target of the exit that each of its instructions can make (a block of
 * conditional branches takes the maximum), and the fall-through after the
 * last one, whose address no instruction names. */
constexpr std::size_t own_record = 1;
constexpr std::size_t fall_through_record = 1;
constexpr std::size_t maximum_missing_keys =
	own_record + maximum_block_instructions + fall_through_record;
static_assert(maximum_missing_keys == maximum_block_instructions + 2U,
	"a block of the most instructions, each leaving by a branch to a target "
	"of its own, and its fall-through must fit");

} // namespace

ExecutableArena::ExecutableArena(std::size_t size) noexcept : size_{size}
{
	mapping_ = jit_memory::allocate(size_);
	writable_ = static_cast<std::byte *>(jit_memory::writable_alias(mapping_));
}

ExecutableArena::~ExecutableArena()
{
	if (mapping_ != nullptr)
		jit_memory::release(mapping_, size_);
}

bool ExecutableArena::valid() const noexcept
{
	return mapping_ != nullptr;
}

void ExecutableArena::enable_slabs(std::span<const std::uint32_t> thunk,
	std::size_t slab_bytes,
	std::span<const std::uint32_t> routine) noexcept
{
	thunk_ = thunk;
	routine_ = routine;
	slab_bytes_ = slab_bytes;
	slabs_written_ = 0;
	routine_at_ = no_routine;
}

std::size_t ExecutableArena::place(std::size_t bytes) const noexcept
{
	auto offset = (used_ + 15U) & ~std::size_t{15};
	if (slab_bytes_ == 0)
		return offset;
	const auto first_free = (thunk_.size_bytes() + 15U) & ~std::size_t{15};
	for (;;) {
		const auto start = offset - offset % slab_bytes_;
		if (offset < start + first_free)
			offset = start + first_free;
		if (offset > size_ || bytes > size_ - offset)
			return std::numeric_limits<std::size_t>::max();
		if (bytes <= start + slab_bytes_ - offset)
			return offset;
		offset = start + slab_bytes_;
	}
}

ExecutableArena::Placement ExecutableArena::placement(
	std::size_t bytes) const noexcept
{
	const auto offset = place(bytes);
	if (mapping_ == nullptr || bytes == 0 || offset > size_ ||
	    bytes > size_ - offset)
		return {};
	auto *base = static_cast<std::byte *>(mapping_);
	return {
		.code = base + offset,
		.thunk = slab_bytes_ == 0 ? nullptr :
			base + offset - offset % slab_bytes_,
	};
}

ExecutableArena::ThunkWrite ExecutableArena::write_thunk(
	std::size_t offset) noexcept
{
	if (slab_bytes_ == 0 || thunk_.empty())
		return {};
	const auto slab = offset / slab_bytes_;
	if (slab < slabs_written_)
		return {};
	const auto start = slab * slab_bytes_;
	std::memcpy(writable_ + start, thunk_.data(), thunk_.size_bytes());
	slabs_written_ = slab + 1U;
	return {start, thunk_.size_bytes()};
}

void *ExecutableArena::store(
	std::span<const std::uint32_t> words) noexcept
{
	const auto bytes = words.size_bytes();
	const auto aligned = place(bytes);
	if (mapping_ == nullptr || bytes == 0 || aligned > size_ ||
	    bytes > size_ - aligned)
		return nullptr;
	auto *destination = static_cast<std::byte *>(mapping_) + aligned;
	jit_memory::set_writable(true);
	const auto thunk = write_thunk(aligned);
	std::memcpy(writable_ + aligned, words.data(), bytes);
	jit_memory::set_writable(false);
	if (thunk.bytes != 0)
		jit_memory::invalidate_instruction_cache(
			static_cast<std::byte *>(mapping_) + thunk.offset, thunk.bytes);
	jit_memory::invalidate_instruction_cache(destination, bytes);
	used_ = aligned + bytes;
	retire_completed();
	return destination;
}

ExecutableArena::StoredBlock ExecutableArena::store_block(
	std::uint64_t key,
	std::span<const std::uint32_t> words,
	std::span<const JitRelocation> relocations,
	std::span<const std::uintptr_t> values,
	JitBlockLinkTable &links,
	JitBlockLink &empty_link,
	unsigned long generation,
	bool allow_unlinked,
	[[maybe_unused]] bool measure_phases) noexcept
{
	if (!values.empty() && relocations.size() != values.size())
		return {};
	const auto bytes = words.size_bytes();
	auto aligned = place(bytes);
	bool calls_routine = false;
	std::array<std::uint64_t, maximum_missing_keys> missing_keys{};
	std::size_t missing_count = 0;
	const auto add_missing = [&](std::uint64_t wanted) noexcept {
		if (links.find(wanted, generation) != nullptr)
			return true;
		for (std::size_t index = 0; index < missing_count; ++index)
			if (missing_keys[index] == wanted)
				return true;
		if (missing_count == missing_keys.size())
			return false;
		missing_keys[missing_count++] = wanted;
		return true;
	};
	if (!add_missing(key))
		return {};
	for (const auto &relocation : relocations) {
		/* A BL is one word, a literal two. */
		if (relocation.kind == JitRelocationKind::cold_routine) {
			if (routine_.empty() || slab_bytes_ == 0 ||
			    relocation.word >= words.size())
				return {};
			calls_routine = true;
			continue;
		}
		if (relocation.word + 1U >= words.size())
			return {};
		switch (relocation.kind) {
		case JitRelocationKind::direct_link:
			if (!add_missing(relocation.key))
				return {};
			break;
		case JitRelocationKind::indirect_link:
			break;
		default:
			return {};
		}
	}
	/* The first block of a slab that calls the routine brings it: the two
	 * are placed as one, so a BL of the block reaches back to it. */
	std::size_t routine_at = routine_at_;
	bool write_routine = false;
	if (calls_routine && (routine_at == no_routine ||
		    routine_at / slab_bytes_ != aligned / slab_bytes_)) {
		const auto lead =
			(routine_.size_bytes() + 15U) & ~std::size_t{15};
		routine_at = place(lead + bytes);
		aligned = routine_at > size_ ? routine_at : routine_at + lead;
		write_routine = true;
	}
	if (mapping_ == nullptr || bytes == 0 || aligned > size_ ||
	    bytes > size_ - aligned)
		return {};
	if (!allow_unlinked && links.size() != 0 &&
	    missing_count > links.capacity() - links.size())
		return {.links_exhausted = true};
	const auto padding = (16U - used_ % 16U) % 16U;
	const auto code_end = aligned + bytes;
	for (std::size_t index = 0; index < missing_count; ++index)
		(void)links.find_or_create(missing_keys[index], generation);
	auto *destination = static_cast<std::byte *>(mapping_) + aligned;
	jit_memory::set_writable(true);
	const auto thunk = write_thunk(aligned);
	if (write_routine) {
		std::memcpy(writable_ + routine_at, routine_.data(),
			routine_.size_bytes());
		routine_at_ = routine_at;
	}
#if UML_JIT_MEASUREMENT
	const auto copy_start = measure_phases ? jit_measurement_ticks() : 0;
#endif
	std::memcpy(writable_ + aligned, words.data(), bytes);
#if UML_JIT_MEASUREMENT
	const auto copy_ticks = measure_phases ? jit_measurement_ticks() - copy_start : 0;
#endif
	auto *stored = reinterpret_cast<std::uint32_t *>(writable_ + aligned);
	auto *target_link = links.find(key, generation);
	std::size_t direct_refusals = 0;
	for (std::size_t index = 0; index < relocations.size(); ++index) {
		const auto &relocation = relocations[index];
		if (relocation.kind == JitRelocationKind::cold_routine) {
			const auto from = aligned + relocation.word * 4U;
			const auto distance = (static_cast<std::int64_t>(routine_at) -
				static_cast<std::int64_t>(from)) / 4;
			stored[relocation.word] = 0x9400'0000U |
				(static_cast<std::uint32_t>(distance) & 0x03ff'ffffU);
			continue;
		}
		std::uint64_t value = 0;
		if (relocation.kind == JitRelocationKind::direct_link) {
			auto *record = links.find(relocation.key, generation);
			if (record == nullptr) {
				++direct_refusals;
				record = &empty_link;
			}
			value = reinterpret_cast<std::uintptr_t>(record);
		} else if (values.empty()) {
			continue;
		} else {
			value = values[index];
		}
		stored[relocation.word] =
			static_cast<std::uint32_t>(value);
		stored[relocation.word + 1U] =
			static_cast<std::uint32_t>(value >> 32U);
	}
	jit_memory::set_writable(false);
#if UML_JIT_MEASUREMENT
	const auto invalidate_start = measure_phases ? jit_measurement_ticks() : 0;
#endif
	if (thunk.bytes != 0)
		jit_memory::invalidate_instruction_cache(
			static_cast<std::byte *>(mapping_) + thunk.offset, thunk.bytes);
	if (write_routine)
		jit_memory::invalidate_instruction_cache(
			static_cast<std::byte *>(mapping_) + routine_at,
			routine_.size_bytes());
	jit_memory::invalidate_instruction_cache(destination, bytes);
#if UML_JIT_MEASUREMENT
	const auto invalidate_ticks =
		measure_phases ? jit_measurement_ticks() - invalidate_start : 0;
#endif
	used_ = code_end;
	retire_completed();
	return {
		.code = destination,
		.target_link = target_link,
		.direct_link_refusals = direct_refusals,
		.placement_padding_bytes = padding,
#if UML_JIT_MEASUREMENT
		.copy_ticks = copy_ticks,
		.invalidate_ticks = invalidate_ticks,
#endif
	};
}

void ExecutableArena::activate_link(
	JitBlockLink &link,
	const JitBlockLinkActivation &activation) noexcept
{
	link.instruction_count = activation.instruction_count;
	link.internal_entry = activation.internal_entry;
	/* Generated code tests only the selectors before it branches to the
	 * entry, so a record has them only with an entry. */
	link.allowed_selectors =
		activation.internal_entry != 0 ? activation.allowed_selectors : 0U;
	link.activation_epoch = activation.epoch;
	link.guest_span_bytes = activation.guest_span_bytes;
}

void ExecutableArena::deactivate_links(
	std::span<JitBlockLink *const> active_targets) noexcept
{
	for (auto *link : active_targets) {
		link->instruction_count = 0;
		link->internal_entry = 0;
		link->allowed_selectors = 0;
		link->activation_epoch = 0;
		link->listed = 0;
	}
}

bool ExecutableArena::patch_word(void *address, std::uint32_t word,
				 PatchedPageSet &patched) noexcept
{
	auto *at = static_cast<std::byte *>(address);
	auto *start = static_cast<std::byte *>(mapping_);
	if (start == nullptr || at < start)
		return false;
	const auto offset = static_cast<std::size_t>(at - start);
	if ((offset & 3U) != 0 || offset > used_ || used_ - offset < sizeof(word))
		return false;
	jit_memory::set_writable(true);
	__atomic_store_n(reinterpret_cast<std::uint32_t *>(writable_ + offset),
			 word, __ATOMIC_RELAXED);
	jit_memory::set_writable(false);
	jit_memory::invalidate_instruction_cache(at, sizeof(word));
	/* A page that was given back holds an entry again. */
	if (offset < retired_) {
		const auto page =
			static_cast<std::uint32_t>(offset / jit_memory::host_page_bytes);
		if (!patched.contains(page) && patched.add(page))
			give_back_patched(patched);
	}
	return true;
}

void ExecutableArena::give_back_patched(PatchedPageSet &patched) noexcept
{
	/* The pages in order, and the ones that follow each other in one call:
	 * the call is a protection change of the range, and costs about the
	 * same for one page as for sixteen. Only pages that are in the set join,
	 * so a gap of a page ends a range: a page that was not patched has no
	 * entry to give back, and is not this call's. */
	std::array<std::uint32_t, PatchedPageSet::batch> pages{};
	const auto count = patched.size();
	for (std::size_t index = 0; index < count; ++index)
		pages[index] = patched.page(index);
	std::sort(pages.begin(), pages.begin() + static_cast<std::ptrdiff_t>(count));
	for (std::size_t first = 0; first < count;) {
		auto last = first;
		while (last + 1 < count && pages[last + 1] - pages[last] <= 1U)
			++last;
		jit_memory::retire_written_pages(
			static_cast<std::byte *>(mapping_) +
				std::size_t{pages[first]} * jit_memory::host_page_bytes,
			std::size_t{pages[last] - pages[first] + 1U} *
				jit_memory::host_page_bytes);
		first = last + 1;
	}
	patched.clear();
}

void ExecutableArena::retire_completed() noexcept
{
	const auto done = used_ - used_ % jit_memory::host_page_bytes;
	if (done - retired_ < retire_chunk)
		return;
	jit_memory::retire_written_pages(
		static_cast<std::byte *>(mapping_) + retired_, done - retired_);
	retired_ = done;
}

void ExecutableArena::reset() noexcept
{
	/* A fill that ends before the next one would pass it leaves its pages
	 * charged, so those written since the last retirement go now. A fill of
	 * less than a chunk has none to give back and makes no call. The arena
	 * owns the whole host page that holds used_: the allocation is whole
	 * pages. */
	if (retired_ != 0 && used_ > retired_) {
		const auto end = (used_ + jit_memory::host_page_bytes - 1U) &
			~(jit_memory::host_page_bytes - 1U);
		jit_memory::retire_written_pages(
			static_cast<std::byte *>(mapping_) + retired_, end - retired_);
	}
	used_ = 0;
	retired_ = 0;
	slabs_written_ = 0;
	routine_at_ = no_routine;
}

bool ExecutableArena::available() noexcept
{
	return jit_memory::available();
}

} // namespace uml::cpu::arm64::jit::detail
