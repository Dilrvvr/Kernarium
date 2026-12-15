// SPDX-License-Identifier: GPL-2.0-or-later
#include "code_memory.hpp"

#include "cpu/jit_memory/executable_memory.hpp"

#include <algorithm>
#include <new>

namespace uml::cpu::x86_64::jit {

namespace {

namespace owner_api = ::uml::cpu::jit_memory;

constexpr std::uintptr_t granule = executable_granule_bytes;

[[nodiscard]] std::uintptr_t down(std::uintptr_t address) noexcept
{
	return address & ~(granule - 1U);
}

[[nodiscard]] std::uintptr_t up(std::uintptr_t address) noexcept
{
	return (address + granule - 1U) & ~(granule - 1U);
}

/* The engine of the call this thread is in. */
thread_local CodeMemory *current_memory = nullptr;

} // namespace

bool WrittenPages::note(std::uintptr_t address, std::size_t size) noexcept
{
	if (size == 0)
		return true;
	auto begin = down(address);
	auto end = up(address + size);
	/* The first range that touches or follows the new one. */
	std::size_t first = 0;
	while (first != count_ && ranges_[first].end < begin)
		++first;
	std::size_t last = first;
	while (last != count_ && ranges_[last].begin <= end) {
		begin = std::min(begin, ranges_[last].begin);
		end = std::max(end, ranges_[last].end);
		bytes_ -= ranges_[last].end - ranges_[last].begin;
		++last;
	}
	const auto merged = last - first;
	if (merged == 0 && count_ == ranges_.size())
		return false;
	if (merged == 0) {
		std::move_backward(ranges_.begin() + first, ranges_.begin() + count_,
			ranges_.begin() + count_ + 1);
		++count_;
	} else if (merged > 1) {
		std::move(ranges_.begin() + last, ranges_.begin() + count_,
			ranges_.begin() + first + 1);
		count_ -= merged - 1;
	}
	ranges_[first] = {begin, end};
	bytes_ += end - begin;
	return true;
}

void WrittenPages::drop(std::uintptr_t address, std::size_t size) noexcept
{
	if (size == 0)
		return;
	const auto begin = down(address);
	const auto end = up(address + size);
	for (std::size_t index = 0; index < count_;) {
		auto &range = ranges_[index];
		if (range.end <= begin || range.begin >= end) {
			++index;
			continue;
		}
		bytes_ -= range.end - range.begin;
		const bool keeps_left = range.begin < begin;
		const bool keeps_right = range.end > end;
		const auto left = Range{range.begin, begin};
		const auto right = Range{end, range.end};
		if (keeps_left) {
			range = left;
			bytes_ += left.end - left.begin;
			if (keeps_right && count_ != ranges_.size()) {
				std::move_backward(ranges_.begin() + index + 1,
					ranges_.begin() + count_, ranges_.begin() + count_ + 1);
				++count_;
				ranges_[index + 1] = right;
				bytes_ += right.end - right.begin;
				++index;
			}
			/* A right part with no room is forgotten: its pages stay
			 * charged and are given back with their block. */
			++index;
			continue;
		}
		if (keeps_right) {
			range = right;
			bytes_ += right.end - right.begin;
			++index;
			continue;
		}
		std::move(ranges_.begin() + index + 1, ranges_.begin() + count_,
			ranges_.begin() + index);
		--count_;
	}
}

const CodeMemoryOwner &process_code_memory_owner() noexcept
{
	static const CodeMemoryOwner owner{
		.allocate = &owner_api::allocate,
		.release = &owner_api::release,
		.retire = &owner_api::retire_written_pages,
	};
	return owner;
}

CodeMemory::CodeMemory(std::size_t kept_blocks_limit,
	const CodeMemoryOwner &owner) noexcept
	: owner_{owner}, kept_limit_{kept_blocks_limit}
{
	try {
		kept_.reserve(kept_blocks_limit);
	} catch (...) {
		kept_limit_ = 0;
	}
}

CodeMemory::~CodeMemory()
{
	for (const auto &block : kept_) {
		pages_.drop(reinterpret_cast<std::uintptr_t>(block.executable), block.size);
		owner_.release(block.executable, block.size);
	}
}

void *CodeMemory::allocate(std::size_t size) noexcept
{
	for (auto it = kept_.begin(); it != kept_.end(); ++it) {
		if (it->size != size)
			continue;
		void *const executable = it->executable;
		*it = kept_.back();
		kept_.pop_back();
		++counters_.reused_blocks;
		return executable;
	}
	++counters_.owner_allocations;
	return owner_.allocate(size);
}

void CodeMemory::release(void *executable, std::size_t size) noexcept
{
	if (kept_.size() < kept_limit_) {
		/* Held for the next context: its pages stay the engine's, and the
		 * ranges it wrote are given back with the others. */
		kept_.push_back({executable, size});
		++counters_.kept_blocks;
		return;
	}
	++counters_.returned_blocks;
	pages_.drop(reinterpret_cast<std::uintptr_t>(executable), size);
	owner_.release(executable, size);
}

void CodeMemory::written(void *executable, std::size_t size) noexcept
{
	const auto address = reinterpret_cast<std::uintptr_t>(executable);
	if (pages_.note(address, size))
		return;
	retire_all();
	(void)pages_.note(address, size);
}

void CodeMemory::retire_all() noexcept
{
	for (std::size_t index = 0; index != pages_.count(); ++index) {
		const auto &range = pages_.range(index);
		owner_.retire(reinterpret_cast<void *>(range.begin),
			range.end - range.begin);
		++counters_.retired_ranges;
	}
	pages_.clear();
}

void CodeMemory::flush(bool force) noexcept
{
	if (pages_.bytes() >= written_page_retire_bytes ||
	    (force && pages_.bytes() != 0))
		retire_all();
}

CodeMemoryScope::CodeMemoryScope(CodeMemory *memory) noexcept
	: memory_{memory}, outer_{current_memory}
{
	if (memory_ != nullptr)
		current_memory = memory_;
}

CodeMemoryScope::~CodeMemoryScope()
{
	if (memory_ == nullptr)
		return;
	current_memory = outer_;
	if (outer_ != memory_)
		memory_->flush();
}

namespace code_memory_hooks {

void *allocate(std::size_t size) noexcept
{
	if (auto *memory = current_memory)
		return memory->allocate(size);
	return owner_api::allocate(size);
}

void release(void *executable, std::size_t size)
{
	if (auto *memory = current_memory) {
		memory->release(executable, size);
		return;
	}
	owner_api::release(executable, size);
}

void set_writable(bool writable)
{
	owner_api::set_writable(writable);
}

void *writable_alias(void *executable) noexcept
{
	if (auto *memory = current_memory)
		memory->written(executable, 1);
	return owner_api::writable_alias(executable);
}

void invalidate_instruction_cache(void *code, std::size_t size)
{
	owner_api::invalidate_instruction_cache(code, size);
	if (auto *memory = current_memory)
		memory->written(code, size);
}

} // namespace code_memory_hooks

} // namespace uml::cpu::x86_64::jit
