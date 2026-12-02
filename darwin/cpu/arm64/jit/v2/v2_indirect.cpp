// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/arm64/jit/v2/v2_indirect.hpp"

#include <algorithm>

namespace uml::cpu::arm64::jit::v2 {

namespace {

constinit const IndirectEntry empty_table[indirect_entry_count]{};

} // namespace

const IndirectEntry *empty_indirect_table() noexcept
{
	return empty_table;
}

IndirectTable::IndirectTable()
	: entries_{std::make_unique<IndirectEntry[]>(indirect_entry_count)},
	  owners_{std::make_unique<UnitId[]>(indirect_entry_count)},
	  dirty_{std::make_unique<std::uint16_t[]>(indirect_dirty_capacity)},
	  listed_{std::make_unique<std::uint8_t[]>(indirect_entry_count / 8U)}
{
}

std::uint16_t IndirectTable::tag_for(PatchTable::Context &context) noexcept
{
	if (context.round != round_) {
		context.tag = 0;
		context.round = round_;
	}
	if (context.tag != 0)
		return context.tag;
	if (next_tag_ > indirect_tag_limit) {
		/* No tag is left: nothing the table holds may match again. */
		clear();
		++round_;
		next_tag_ = 1;
		context.round = round_;
	}
	context.tag = next_tag_++;
	return context.tag;
}

void IndirectTable::drop_tags(PatchTable::Context &context) noexcept
{
	context.tag = 0;
	context.round = 0;
}

bool IndirectTable::train(std::uint64_t target, std::uint64_t tag_bits,
			  const void *host_entry, UnitId owner) noexcept
{
	if ((target >> 48U) != 0 || (target & 3U) != 0 || tag_bits == 0 ||
	    host_entry == nullptr || owner == no_unit)
		return false;
	const auto index = index_of(target);
	entries_[index] = {.key = target | tag_bits,
			   .entry = reinterpret_cast<std::uint64_t>(host_entry)};
	owners_[index] = owner;
	auto &flags = listed_[index / 8U];
	const auto bit = static_cast<std::uint8_t>(1U << (index % 8U));
	if ((flags & bit) == 0) {
		if (dirty_count_ < indirect_dirty_capacity) {
			flags |= bit;
			dirty_[dirty_count_++] = static_cast<std::uint16_t>(index);
		} else {
			overflow_ = true;
		}
	}
	return true;
}

std::size_t IndirectTable::clear_dead(
	bool (*dead)(const void *self, UnitId unit) noexcept,
	const void *self) noexcept
{
	std::size_t cleared = 0;
	const auto clear_index = [&](std::size_t index) noexcept {
		const auto owner = owners_[index];
		if (owner == no_unit || !dead(self, owner))
			return;
		entries_[index] = {};
		owners_[index] = no_unit;
		++cleared;
	};
	if (overflow_) {
		for (std::size_t index = 0; index < indirect_entry_count; ++index)
			clear_index(index);
	} else {
		for (std::size_t item = 0; item < dirty_count_; ++item)
			clear_index(dirty_[item]);
	}
	return cleared;
}

void IndirectTable::clear() noexcept
{
	std::fill_n(entries_.get(), indirect_entry_count, IndirectEntry{});
	std::fill_n(owners_.get(), indirect_entry_count, UnitId{});
	std::fill_n(listed_.get(), indirect_entry_count / 8U, std::uint8_t{});
	dirty_count_ = 0;
	overflow_ = false;
}

} // namespace uml::cpu::arm64::jit::v2
