// SPDX-License-Identifier: GPL-2.0-or-later
#include "native_entry.hpp"
#include "cpu/x86_64/code_page_registry.hpp"
#include "cpu/x86_64/decoder.hpp"
#include "cpu/x86_64/segments.hpp"
#include "cpu/x86_64/split_operand_lock.hpp"
#include "executor.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <span>

namespace uml::cpu::x86_64::gadgets {
namespace {

constexpr std::uint64_t page_mask = ~std::uint64_t{4095};
constexpr std::uint32_t maximum_bulk_size = 832;
constexpr std::uint64_t write_code_tag = UML_X86_64_TLB_WRITE_CODE;
constexpr std::uint64_t write_cached_code_tag =
	UML_X86_64_TLB_WRITE_CACHED_CODE;
constexpr std::uint8_t write_code_published = UML_X86_64_WRITE_CODE_PUBLISHED;

void record_fault(NativeExecutionContext &context, std::uint64_t address,
	::uml::memory::MemoryAccess access) noexcept
{
	if (context.memory != nullptr && context.memory->has_fault()) {
		const auto fault = context.memory->last_fault();
		context.fault = {fault.address, fault.access};
	} else {
		context.fault = {address, access};
	}
	/* A locked operand faults as a write even while loading its old value. */
	if (context.split_lock)
		context.fault.access = ::uml::memory::MemoryAccess::write;
}

void invalidate_cached_code(NativeExecutionContext &context,
	std::uint64_t address, std::size_t size) noexcept
{
	if (context.sequence_context != nullptr)
		static_cast<Executor *>(context.sequence_context)
			->invalidate_cached_code(address, size);
}

/* One record per store to an executable page that holds cached code. A record
 * covers its whole page, but the page stamp another vCPU validates against
 * moves only with a record, and a vCPU that revalidated a block of the page
 * between two stores of this program keeps the bytes it read until the stamp
 * moves again. So a store the record of an earlier one covers still owes its
 * own: the writer's order is the bytes, then the stamp, then the sequence,
 * for every store. The writer also cools its own cached blocks by exact range
 * on every store.
 */
void publish_code_page(NativeExecutionContext &context,
	std::uint64_t address) noexcept
{
	context.memory->invalidate_code(address, context.execution_context);
	++context.code_publications;
	context.write_code = write_code_published;
}

/* Whether the frame the page maps has a holder other than the page itself:
 * an executor of this or another generation translated it at some other
 * address, so a store here owes its publication there too. */
[[nodiscard]] bool frame_has_other_holder(NativeExecutionContext &context,
	std::uint64_t address) noexcept
{
#if DARWIN_UML_X86_64_GUEST
	::uml::memory::FrameFill fill;
	return context.memory->frame_fill(address, context.execution_context,
		fill) && fill.other_holder;
#else
	(void)context;
	(void)address;
	return false;
#endif
}

/* Publishes the store of `count` bytes at `address` at every holder of its
 * frame, in each holder's own generation, when the frame has a holder other
 * than the page itself, and cools this executor's own blocks at the holders'
 * addresses in its generation. `overlaps` is set if one of those addresses
 * lies in the block that is running: the store wrote into it through an
 * alias, and the run must leave. False when the frame has no other holder or
 * the publication did not take it (the caller publishes as it always did). */
[[nodiscard]] bool publish_frame_holders(NativeExecutionContext &context,
	std::uint64_t address, std::size_t count, bool &overlaps) noexcept
{
#if DARWIN_UML_X86_64_GUEST
	if (!frame_has_other_holder(context, address))
		return false;
	std::array<std::uint64_t, 32> own;
	::uml::memory::FramePublication done;
	if (!context.memory->publish_frame_store(address, count,
		    context.execution_context, own.data(), own.size(), done))
		return false;
	if (done.overflow) {
		/* More holders in this generation than the buffer names: every
		 * cached block cools, and the run leaves. */
		invalidate_cached_code(context, 0, std::uint64_t{1} << 47);
		overlaps = true;
	}
	for (std::size_t index = 0; index < done.own_count; ++index) {
		invalidate_cached_code(context, own[index], count);
		if (own[index] < context.program_end &&
		    own[index] + count > context.program_begin)
			overlaps = true;
	}
	context.code_publications += done.own_records;
	context.write_code = write_code_published;
	return true;
#else
	(void)context;
	(void)address;
	(void)count;
	(void)overlaps;
	return false;
#endif
}

struct CodeWrite {
	bool overlaps;
	bool published;
};

/* Report whether this store published a change and whether a holder of its
 * frame lies in the running block. */
CodeWrite publish_code_write(NativeExecutionContext &context,
	std::uint64_t address, std::size_t size) noexcept
{
	if (context.memory == nullptr || size == 0)
		return {};
	bool cooled = false;
	bool overlaps = false;
	bool published = false;
	std::size_t completed = 0;
	while (completed < size) {
		const auto current = address + completed;
		const auto in_page = static_cast<std::size_t>(current & ~page_mask);
		const auto count = std::min(size - completed,
			static_cast<std::size_t>(4096) - in_page);
		/* The slow paths protect the same cached translations the fast
		 * path does, so they publish on the same list. */
		if (publish_frame_holders(context, current, count, overlaps)) {
			published = true;
			completed += count;
			continue;
		}
		if (context.memory->is_executable(current) &&
		    (context.code_pages == nullptr ||
			    context.code_pages->holds(current))) {
			if (!cooled) {
				invalidate_cached_code(context, address, size);
				cooled = true;
			}
			publish_code_page(context, current);
		}
		completed += count;
	}
	if (overlaps) {
		context.write_reached = 1;
		context.write_reached_address = address;
		context.write_reached_size = size;
	}
	return {overlaps, published || cooled};
}

/* Compatibility mode's linear addresses wrap at 4 GiB, so an access that runs
 * past it goes on at 0 (as segments.cpp's transfer does). The bytes of a
 * `size`-byte access at `address` before the wrap: all of them when it does
 * not wrap. */
[[nodiscard]] std::size_t bytes_before_wrap(
	const NativeExecutionContext &context, std::uint64_t address,
	std::size_t size) noexcept
{
	constexpr std::uint64_t end = std::uint64_t{1} << 32;
	return context.compat32 != 0 && address < end && size > end - address ?
		static_cast<std::size_t>(end - address) : size;
}

/* Reads `data` at `address`, as two accesses when it wraps. A refusal leaves
 * the start of the refused part in `address`. */
[[nodiscard]] bool read_guest(const NativeExecutionContext &context,
	std::uint64_t &address, std::span<std::byte> data)
{
	const auto first = bytes_before_wrap(context, address, data.size());
	if (!context.memory->read(address, data.first(first)))
		return false;
	if (first == data.size() ||
		context.memory->read(0, data.subspan(first)))
		return true;
	address = 0;
	return false;
}

/* Whether `size` bytes at `address` allow `access`, both parts of a range that
 * wraps. A refusal leaves the refused part's start in `address`. */
[[nodiscard]] bool validate_guest(const NativeExecutionContext &context,
	std::uint64_t &address, std::size_t size,
	::uml::memory::MemoryAccess access)
{
	const auto first = bytes_before_wrap(context, address, size);
	if (!context.memory->validate_access(address, first, access))
		return false;
	if (first == size ||
		context.memory->validate_access(0, size - first, access))
		return true;
	address = 0;
	return false;
}

/* Stores `data` at `address`. A range that wraps is checked whole before
 * either part is written, so a refused page leaves memory as it was. */
[[nodiscard]] bool write_guest(const NativeExecutionContext &context,
	std::uint64_t &address, std::span<const std::byte> data)
{
	const auto first = bytes_before_wrap(context, address, data.size());
	if (first == data.size())
		return context.memory->write(address, data);
	auto refused = address;
	if (!validate_guest(context, refused, data.size(),
			::uml::memory::MemoryAccess::write)) {
		address = refused;
		return false;
	}
	return context.memory->write(address, data.first(first)) &&
		context.memory->write(0, data.subspan(first));
}

/* The publication of a store of `size` bytes at `address`, which may wrap. */
void publish_guest_write(NativeExecutionContext &context,
	std::uint64_t address, std::size_t size) noexcept
{
	const auto first = bytes_before_wrap(context, address, size);
	publish_code_write(context, address, first);
	if (first != size)
		publish_code_write(context, 0, size - first);
}

/* The blocks of PUSHA and POPA, and the elements of a masked form, reach the
 * helpers below at an address past 4 GiB unwrapped. */
[[nodiscard]] std::uint64_t linear_address(
	const NativeExecutionContext *context, std::uint64_t address) noexcept
{
	return context != nullptr && context->compat32 != 0 ?
		static_cast<std::uint32_t>(address) : address;
}

} // namespace

extern "C" std::byte *uml_x86_64_gadget_tlb_miss(
	NativeExecutionContext *context, std::uint64_t address,
	std::uint32_t access, std::uint32_t size) noexcept
{
	if (context == nullptr || context->memory == nullptr ||
		context->tlb_entries == nullptr || access > 1U || size == 0U) {
		return nullptr;
	}
	/* The element loops of the masked forms, and a split compare-exchange's
	 * probe, pass an address past 4 GiB unwrapped. No tag holds it, so it
	 * comes here each time. */
	if (context->compat32 != 0)
		address = static_cast<std::uint32_t>(address);
	const auto memory_access = access == 0 ?
		::uml::memory::MemoryAccess::read :
		::uml::memory::MemoryAccess::write;
	auto *pointer = context->memory->atomic_pointer(
		address, size, memory_access);
	if (pointer == nullptr) {
		record_fault(*context, address, memory_access);
		return nullptr;
	}
	auto &entry = context->tlb_entries[native_tlb_index(address)];
	const auto page = address & page_mask;
	const auto delta = reinterpret_cast<std::uintptr_t>(pointer) - address;
	if (access == 0) {
		entry.read_data_minus_address = delta;
		entry.read_page = page;
		return pointer;
	}
	/* A store publishes only where a publication has something to protect:
	 * a page holding a cached translation in some executor. The registry is
	 * shared with the other vCPU threads, one of which may be adding this
	 * very page, so the tag is settled like a sequence lock -- fill, then
	 * re-read the change count and start over if it moved. The adder retires
	 * this entry after its own count bump, so either it sees the fill or the
	 * fill sees the bump.
	 *
	 * Publication only has work to do when this executor holds a translation
	 * covering the page. Recording that here lets an ordinary store skip the
	 * call entirely; the executor retires this entry when the page later gains
	 * cached code.
	 */
	const bool executable = context->memory->is_executable(address);
	auto *registry = context->code_pages;
	auto *executor = static_cast<Executor *>(context->sequence_context);
	bool writes_code = executable;
	for (;;) {
		const auto changes = registry == nullptr ? 0 : registry->changes();
		/* A frame that some executor translated at another address owes
		 * this store a publication too, whatever this page holds: the tag
		 * is settled against the frame's holders as against the registry
		 * (the fill, then a re-read of what it read). */
		bool other_holder = false;
#if DARWIN_UML_X86_64_GUEST
		::uml::memory::FrameFill frame;
		const bool framed = context->memory->frame_fill(
			address, context->execution_context, frame);
		other_holder = framed && frame.other_holder;
#endif
		/* An executor with no registry cannot be retired from a holder's
		 * registration (register_frame finds no registry for its
		 * generation), so every one of its write fills is tagged: an
		 * untagged entry filled before a holder existed would outlive it. */
		writes_code = registry == nullptr ||
			(executable && registry->holds(address)) || other_holder;
		const bool caches_code = writes_code && executor != nullptr &&
			executor->page_holds_cached_code(address);
		std::atomic_ref<std::uintptr_t>{entry.write_data_minus_address}
			.store(delta, std::memory_order_relaxed);
		std::atomic_ref<std::uint64_t>{entry.write_page}.store(
			page | (writes_code ? write_code_tag : 0) |
				(caches_code ? write_cached_code_tag : 0),
			std::memory_order_relaxed);
		std::atomic_thread_fence(std::memory_order_seq_cst);
		bool settled = registry == nullptr || registry->changes() == changes;
#if DARWIN_UML_X86_64_GUEST
		settled = settled &&
			(!framed || context->memory->frame_fill_unchanged(frame));
#endif
		if (settled)
			break;
	}
	if (writes_code)
		context->write_code = UML_X86_64_WRITE_CODE_PENDING;
	return pointer;
}

extern "C" unsigned __int128 uml_x86_64_gadget_cross_page_load(
	NativeExecutionContext *context, std::uint64_t address,
	std::uint32_t size) noexcept
{
	std::array<std::byte, sizeof(std::uint64_t)> bytes{};
	address = linear_address(context, address);
	/* A locked operand faults as a write, on the first byte its pages refuse
	 * in operand order: the write check comes before the read, so a lower
	 * page's refusal wins over a higher page's. */
	const bool refused = context != nullptr && context->split_lock &&
		context->memory != nullptr && size != 0U && size <= bytes.size() &&
		!validate_guest(*context, address, size,
			::uml::memory::MemoryAccess::write);
	if (refused || context == nullptr || context->memory == nullptr ||
		size == 0U || size > bytes.size() || !read_guest(
			*context, address, std::span{bytes}.first(size))) {
		if (context != nullptr)
			record_fault(*context, address, refused ?
				::uml::memory::MemoryAccess::write :
				::uml::memory::MemoryAccess::read);
		return 0;
	}
	std::uint64_t value{};
	std::memcpy(&value, bytes.data(), size);
	return (static_cast<unsigned __int128>(1) << 64U) | value;
}

extern "C" std::uint32_t uml_x86_64_gadget_cross_page_store(
	NativeExecutionContext *context, std::uint64_t address,
	std::uint64_t value, std::uint32_t size) noexcept
{
	std::array<std::byte, sizeof(std::uint64_t)> bytes{};
	if (context == nullptr || context->memory == nullptr || size == 0U ||
		size > bytes.size())
		return 0;
	std::memcpy(bytes.data(), &value, size);
	address = linear_address(context, address);
	const auto start = address;
	if (write_guest(*context, address, std::span{bytes}.first(size))) {
		publish_guest_write(*context, start, size);
		return 1;
	}
	record_fault(*context, address, ::uml::memory::MemoryAccess::write);
	return 0;
}

extern "C" std::uint32_t uml_x86_64_gadget_publish_code_write(
	NativeExecutionContext *context, std::uint64_t address,
	std::uint32_t size) noexcept
{
	/* The write TLB tagged this page executable while resolving it, and the
	 * translation left `write_code` pending exactly when this store's page
	 * holds cached code or its frame has a holder elsewhere, so the store
	 * owes a record. Mapping mutation is excluded by the execution gate until
	 * this block returns. Every executable store selectively cools
	 * overlapping cached blocks.
	 *
	 * A store whose range reaches a second page -- a masked store whose
	 * base is on one page and whose selected elements are on the next --
	 * may owe that page the record, so it asks each page, as the
	 * cross-page helpers do.
	 *
	 * The result is 1 when the store wrote, through another address of its
	 * frame, into the block that is running, which then leaves as it does for
	 * a store at its own address.
	 */
	if (context == nullptr || context->memory == nullptr || size == 0)
		return 0;
	/* A helper that stored and published itself -- a bulk store, a store
	 * across a page, the segment model's -- found the store in the block
	 * that is running and left that to the instruction's epilogue, which is
	 * this call: the publication is not owed twice, the exit is. The reach
	 * is taken here, once, by the store it stands for; a later store of the
	 * instruction (ENTER's next push, the next element of a repeated string
	 * store) publishes for itself. A reach that no store of this range
	 * answered for, because its epilogue never ran, is still owed as an
	 * exit. */
	bool owed = false;
	if (context->write_reached != 0) {
		const auto begin = context->write_reached_address;
		const auto end = begin + context->write_reached_size;
		context->write_reached = 0;
		if (address < end && address + size > begin)
			return 1;
		owed = true;
	}
	if (((address ^ (address + size - 1U)) & page_mask) != 0) {
		const bool reached = publish_code_write(*context, address, size).overlaps;
		/* This call is the epilogue: it answered for the store itself. */
		context->write_reached = 0;
		return reached || owed ? 1U : 0U;
	}
	invalidate_cached_code(*context, address, size);
	bool overlaps = false;
	if (context->write_code != write_code_published &&
	    !publish_frame_holders(*context, address, size, overlaps))
		publish_code_page(*context, address);
	return overlaps || owed ? 1U : 0U;
}

extern "C" std::uint64_t uml_x86_64_gadget_random_value() noexcept
{
	std::uint64_t value{};
	arc4random_buf(&value, sizeof(value));
	return value;
}

extern "C" void uml_x86_64_gadget_segment_limit(CpuState *cpu,
	std::uint32_t selector, std::uint32_t destination) noexcept
{
	constexpr std::uint64_t zero_flag = 1ULL << 6U;
	const auto limit = segment_limit(*cpu,
		static_cast<std::uint16_t>(selector));
	if (!limit) {
		cpu->rflags &= ~zero_flag;
		return;
	}
	cpu->rflags |= zero_flag;
	auto &value = cpu->registers[(destination & 0xffU) / 8U];
	switch ((destination >> 8U) & 3U) {
	case 1:
		value = (value & ~std::uint64_t{0xffff}) | (*limit & 0xffffU);
		break;
	default:
		value = *limit;
		break;
	}
}

namespace {

/* The segment model's accesses, through this run's memory: a failure
 * records the run's fault, and a store to code publishes as a gadget's
 * does. */
class GadgetSegmentMemory final : public SegmentMemory {
public:
	explicit GadgetSegmentMemory(NativeExecutionContext &context) noexcept :
		context_(context)
	{
	}

	[[nodiscard]] bool read(std::uint64_t address,
		std::span<std::byte> destination) noexcept override
	{
		if (context_.memory->read(address, destination))
			return true;
		record_fault(context_, address, ::uml::memory::MemoryAccess::read);
		return false;
	}

	[[nodiscard]] bool write(std::uint64_t address,
		std::span<const std::byte> source) noexcept override
	{
		if (context_.memory->write(address, source)) {
			publish_code_write(context_, address, source.size());
			return true;
		}
		record_fault(context_, address, ::uml::memory::MemoryAccess::write);
		return false;
	}

	[[nodiscard]] bool write_image(std::span<const ::uml::memory::GuestWriteFragment>
		fragments) noexcept override
	{
		if (!context_.memory->write_image(fragments)) {
			record_fault(context_, fragments.front().address, ::uml::memory::MemoryAccess::write);
			context_.fault.access = ::uml::memory::MemoryAccess::write;
			return false;
		}
		for (const auto &field : fragments)
			published_image_code_ |= publish_code_write(context_, field.address,
				field.bytes.size()).published;
		return true;
	}

	[[nodiscard]] bool published_image_code() const noexcept { return published_image_code_; }

private:
	NativeExecutionContext &context_;
	bool published_image_code_{};
};

} // namespace

extern "C" std::uint32_t uml_x86_64_gadget_run_segment_instruction(
	NativeExecutionContext *context, CpuState *cpu) noexcept
{
	const auto decoded = decode(*context->memory, cpu->rip,
		cpu->execution_mode);
	if (decoded.status == DecodeStatus::fetch_fault) {
		context->fault = {decoded.fault_address,
			::uml::memory::MemoryAccess::execute};
		return UML_X86_64_SEGMENT_MEMORY_FAULT;
	}
	if (decoded.status != DecodeStatus::decoded ||
		!segment_instruction(decoded.instruction)) {
		context->segment_vector = general_protection_vector;
		context->segment_error = 0;
		return UML_X86_64_SEGMENT_FAULT;
	}
	GadgetSegmentMemory memory{*context};
	const auto result = execute_segment_instruction(*cpu, memory,
		decoded.instruction);
	switch (result.outcome) {
	case SegmentOutcome::retired:
		/* A store the instruction made reached the block that is running:
		 * the block leaves with RIP at the next instruction. */
		if (!decoded.instruction.terminal() && context->write_reached == 0 &&
		    !memory.published_image_code())
			return UML_X86_64_SEGMENT_NEXT;
		[[fallthrough]];
	case SegmentOutcome::retired_changed:
		return result.trap_armed ? UML_X86_64_SEGMENT_TRAP :
			UML_X86_64_SEGMENT_LEAVE;
	case SegmentOutcome::memory_fault:
		return UML_X86_64_SEGMENT_MEMORY_FAULT;
	case SegmentOutcome::fault:
	case SegmentOutcome::run:
	case SegmentOutcome::yielded:
		break;
	}
	context->segment_vector = result.fault.vector != 0 ?
		result.fault.vector : general_protection_vector;
	context->segment_error = result.fault.error;
	return UML_X86_64_SEGMENT_FAULT;
}

extern "C" void uml_x86_64_gadget_invalidate_code(
	NativeExecutionContext *context, std::uint64_t address) noexcept
{
	if (context != nullptr && context->memory != nullptr &&
		context->memory->is_executable(address))
		context->memory->invalidate_code(
			address, context->execution_context);
}

extern "C" void uml_x86_64_gadget_split_lock_enter(
	NativeExecutionContext *context) noexcept
{
	split_operand_lock.lock();
	context->split_lock = 1;
}

extern "C" void uml_x86_64_gadget_split_lock_leave(
	NativeExecutionContext *context) noexcept
{
	context->split_lock = 0;
	split_operand_lock.unlock();
}

extern "C" std::uint32_t uml_x86_64_gadget_code_link_safe(
	NativeExecutionContext *context) noexcept
{
	if (context == nullptr || context->execution_context == nullptr ||
	    context->sequence_context == nullptr ||
	    context->code_change_reader == nullptr ||
	    context->code_publications == 0 ||
	    context->code_changes >
		std::numeric_limits<std::uint64_t>::max() -
			context->code_publications)
		return 0;
	const auto expected =
		context->code_changes + context->code_publications;
	if (context->code_change_reader(context->sequence_context) != expected)
		return 0;
	auto *executor = static_cast<Executor *>(context->sequence_context);
	if (!executor->accept_code_changes(expected))
		return 0;
	context->code_changes = expected;
	context->code_publications = 0;
	return 1U;
}

extern "C" std::uint32_t uml_x86_64_gadget_cross_page_vector_load(
	NativeExecutionContext *context, std::uint64_t address,
	void *destination, std::uint32_t size) noexcept
{
	if (context == nullptr || context->memory == nullptr ||
		destination == nullptr ||
		(size != 8U && size != 16U && size != 32U))
		return 0;
	if (read_guest(*context, address, {
		static_cast<std::byte *>(destination), size}))
		return 1;
	record_fault(*context, address, ::uml::memory::MemoryAccess::read);
	return 0;
}

extern "C" std::uint32_t uml_x86_64_gadget_cross_page_vector_store(
	NativeExecutionContext *context, std::uint64_t address,
	const void *source, std::uint32_t size) noexcept
{
	/* Six bytes are SGDT's and SIDT's in compatibility mode. */
	if (context == nullptr || context->memory == nullptr || source == nullptr ||
		(size != 6U && size != 8U && size != 10U && size != 16U &&
			size != 32U))
		return 0;
	const auto start = address;
	if (write_guest(*context, address, {
		static_cast<const std::byte *>(source), size})) {
		publish_guest_write(*context, start, size);
		return 1;
	}
	record_fault(*context, address, ::uml::memory::MemoryAccess::write);
	return 0;
}

extern "C" std::uint32_t uml_x86_64_gadget_bulk_load(
	NativeExecutionContext *context, std::uint64_t address,
	void *destination, std::uint32_t size) noexcept
{
	if (context == nullptr || context->memory == nullptr ||
		destination == nullptr || size == 0U || size > maximum_bulk_size)
		return 0;
	try {
		if (read_guest(*context, address,
			{static_cast<std::byte *>(destination), size}))
			return 1;
	} catch (...) {
	}
	record_fault(*context, address, ::uml::memory::MemoryAccess::read);
	return 0;
}

extern "C" std::uint32_t uml_x86_64_gadget_bulk_store(
	NativeExecutionContext *context, std::uint64_t address,
	const void *source, std::uint32_t size) noexcept
{
	if (context == nullptr || context->memory == nullptr || source == nullptr ||
		size == 0U || size > maximum_bulk_size)
		return 0;
	try {
		const auto start = address;
		if (write_guest(*context, address, {
			static_cast<const std::byte *>(source), size})) {
			publish_guest_write(*context, start, size);
			return 1;
		}
	} catch (...) {
	}
	record_fault(*context, address, ::uml::memory::MemoryAccess::write);
	return 0;
}

namespace {

/* The largest x87 image, FNSAVE's and FRSTOR's: seven environment fields of
 * four bytes and eight registers of an 8- and a 2-byte part. */
constexpr std::uint32_t largest_x87_image = 108;

/* How many of an image's `size` bytes come before its wrap, `room` bytes
 * before the end of the address size's space. An x87 image wraps between
 * fields, so a field that starts before the end runs on past it; extended
 * state wraps between bytes. */
[[nodiscard]] std::uint32_t bytes_before_wrap(std::uint32_t size,
	std::uint64_t room) noexcept
{
	if (size > largest_x87_image)
		return static_cast<std::uint32_t>(room);
	std::uint32_t start = 0;
	while (start < room && start < size)
		start += x87_field_size(size, start);
	return start;
}

/* The two parts of an image whose offset reaches `boundary`, the end of a
 * narrowed address size's space: `first_size` bytes lie at `address`, and the
 * rest at `second`, which wrapped to the segment's start. Only compatibility
 * mode addresses with 16 bits, and its linear addresses wrap at 4 GiB. */
struct WrappedImage {
	std::uint64_t second;
	std::uint32_t first_size;
};

[[nodiscard]] WrappedImage wrapped_image(std::uint64_t address,
	std::uint64_t offset, std::uint64_t boundary,
	std::uint32_t size) noexcept
{
	auto start = address - offset;
	if (boundary == 0x10000U)
		start = static_cast<std::uint32_t>(start);
	const auto first = bytes_before_wrap(size, boundary - offset);
	return {start + (offset + first - boundary), first};
}

} // namespace

extern "C" std::uint32_t uml_x86_64_gadget_bulk_load_wrapped(
	NativeExecutionContext *context, std::uint64_t address,
	void *destination, std::uint32_t size, std::uint64_t offset,
	std::uint64_t boundary) noexcept
{
	if (offset + size <= boundary)
		return uml_x86_64_gadget_bulk_load(context, address,
			destination, size);
	const auto parts = wrapped_image(address, offset, boundary, size);
	if (parts.first_size >= size)
		return uml_x86_64_gadget_bulk_load(context, address,
			destination, size);
	auto *bytes = static_cast<std::byte *>(destination);
	if (uml_x86_64_gadget_bulk_load(context, address, bytes,
		parts.first_size) == 0U)
		return 0;
	return uml_x86_64_gadget_bulk_load(context, parts.second,
		bytes + parts.first_size, size - parts.first_size);
}

extern "C" std::uint32_t uml_x86_64_gadget_bulk_store_wrapped(
	NativeExecutionContext *context, std::uint64_t address,
	const void *source, std::uint32_t size, std::uint64_t offset,
	std::uint64_t boundary) noexcept
{
	if (offset + size <= boundary)
		return uml_x86_64_gadget_bulk_store(context, address, source,
			size);
	if (context == nullptr || context->memory == nullptr ||
		source == nullptr || size == 0U || size > maximum_bulk_size)
		return 0;
	const auto parts = wrapped_image(address, offset, boundary, size);
	if (parts.first_size >= size)
		return uml_x86_64_gadget_bulk_store(context, address, source,
			size);
	const auto *bytes = static_cast<const std::byte *>(source);
	const std::array<::uml::memory::GuestWriteFragment, 2> fragments{{
		{address, {bytes, parts.first_size}, false},
		{parts.second, {bytes + parts.first_size,
			size - parts.first_size}, false}}};
	try {
		if (context->memory->write_image(fragments)) {
			for (const auto &fragment : fragments)
				publish_code_write(*context, fragment.address,
					fragment.bytes.size());
			/* The gadget leaves the block, whatever was written. */
			context->write_reached = 0;
			return 2;
		}
	} catch (...) {
	}
	record_fault(*context, address, ::uml::memory::MemoryAccess::write);
	return 0;
}

} // namespace uml::cpu::x86_64::gadgets
