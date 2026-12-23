// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/* The executable memory of one x86-64 JIT engine on an iOS device, between
 * FEXCore and the owner of executable memory (cpu/jit_memory): the blocks
 * FEXCore asks for, and the host pages it writes through the writable
 * mapping.
 *
 * Blocks. FEXCore allocates a dispatcher and a code buffer for every context
 * and frees both with it, and the region the process prepared is a fixed
 * budget the owner serves in first-fit runs of granules. An engine that
 * released a context's blocks to the owner and asked for the next context's
 * could find the region fragmented with the room it needs in two pieces, and
 * a failed allocation ends the process. The engine therefore keeps the blocks
 * of a context it releases and serves the next request of the same size from
 * them, so its share of the region is the blocks of its most contexts and
 * never more, and only an engine that ends gives them back.
 *
 * Written pages. A page written through the writable mapping stays mapped
 * there as well as at its executable address, and the system charges the
 * process for both. FEXCore writes a block's bytes once and patches links in
 * place, so the engine notes every page FEXCore is about to write and every
 * range it publishes, and gives the writable mapping's entries back for the
 * pages written since once enough of them are
 * (jit_memory::retire_written_pages), at the end of the call that wrote them,
 * when no thread writes any of them. A page written again costs its entry
 * again and is given back again. The pages a block holds are the engine's,
 * and so is every thread that runs it: an engine belongs to one vCPU thread.
 *
 * Only a process with the region route uses any of this: the hooks of an
 * engine on a MAP_JIT window are the owner's. */

#include "jit_cache_geometry.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace uml::cpu::x86_64::jit {

/* The bytes of pages written since they were last given back that an engine
 * waits for before it gives them back. The call costs about as much as a
 * page's first write, and a threshold spreads it over many writes. A process
 * holds at most this and a page of each range of every engine's. */
inline constexpr std::size_t written_page_retire_bytes = 256U * 1024U;

/* The ranges of pages the engine keeps to give back: more than that and it
 * gives back what it has. */
inline constexpr std::size_t written_page_ranges = 32;

/* The granule ranges written and not yet given back, in ascending addresses
 * and never overlapping or touching. */
class WrittenPages final {
public:
	/* Notes the granules that hold the `size` bytes at `address` (a nonzero
	 * size; zero notes nothing) as written. False when there is no room for a
	 * range of its own: the caller gives back what it holds (take) and notes
	 * again. */
	[[nodiscard]] bool note(std::uintptr_t address, std::size_t size) noexcept;

	/* Forgets every granule inside [address, address + size), which the owner
	 * gives back itself and may serve to another thread. */
	void drop(std::uintptr_t address, std::size_t size) noexcept;

	struct Range final {
		std::uintptr_t begin{};
		std::uintptr_t end{};
	};

	[[nodiscard]] std::size_t bytes() const noexcept { return bytes_; }
	[[nodiscard]] std::size_t count() const noexcept { return count_; }
	[[nodiscard]] const Range &range(std::size_t index) const noexcept
	{
		return ranges_[index];
	}
	void clear() noexcept
	{
		count_ = 0;
		bytes_ = 0;
	}

private:
	std::array<Range, written_page_ranges> ranges_{};
	std::size_t count_{};
	std::size_t bytes_{};
};

/* What the owner does for an engine; the process's owner by default
 * (jit_memory). A test states its own. */
struct CodeMemoryOwner final {
	void *(*allocate)(std::size_t size) noexcept;
	void (*release)(void *executable, std::size_t size);
	void (*retire)(void *executable, std::size_t size);
};

[[nodiscard]] const CodeMemoryOwner &process_code_memory_owner() noexcept;

struct CodeMemoryCounters final {
	/* Blocks asked of the owner, and served from the engine's own. */
	std::uint64_t owner_allocations{};
	std::uint64_t reused_blocks{};
	/* Blocks the engine kept when FEXCore released them, and gave the
	 * owner back because it already kept as many as it may. */
	std::uint64_t kept_blocks{};
	std::uint64_t returned_blocks{};
	/* Ranges of written pages given back. */
	std::uint64_t retired_ranges{};
};

class CodeMemory final {
public:
	/* `kept_blocks_limit` is the most blocks the engine keeps: two for each
	 * context it may hold. */
	explicit CodeMemory(std::size_t kept_blocks_limit,
		const CodeMemoryOwner &owner = process_code_memory_owner()) noexcept;
	~CodeMemory();
	CodeMemory(const CodeMemory &) = delete;
	CodeMemory &operator=(const CodeMemory &) = delete;

	[[nodiscard]] void *allocate(std::size_t size) noexcept;
	void release(void *executable, std::size_t size) noexcept;

	/* FEXCore is about to write at `executable`, or has written the `size`
	 * bytes there and published them. */
	void written(void *executable, std::size_t size) noexcept;

	/* Gives back the written pages once they are `written_page_retire_bytes`
	 * or `force` says so. The caller is the engine's thread, between writes. */
	void flush(bool force = false) noexcept;

	[[nodiscard]] std::size_t written_bytes() const noexcept
	{
		return pages_.bytes();
	}
	[[nodiscard]] std::size_t kept_block_count() const noexcept
	{
		return kept_.size();
	}
	[[nodiscard]] CodeMemoryCounters counters() const noexcept
	{
		return counters_;
	}

private:
	struct Block final {
		void *executable;
		std::size_t size;
	};

	void retire_all() noexcept;

	CodeMemoryOwner owner_;
	std::size_t kept_limit_;
	std::vector<Block> kept_;
	WrittenPages pages_;
	CodeMemoryCounters counters_;
};

/* The engine whose calls run on this thread: FEXCore's hooks (code_memory_hooks)
 * reach the engine's CodeMemory through it. A scope covers every call into
 * FEXCore that may allocate, write or free executable memory, and the end of
 * the outermost one gives written pages back. A null memory makes a scope that
 * does nothing, as on the MAP_JIT route. */
class CodeMemoryScope final {
public:
	explicit CodeMemoryScope(CodeMemory *memory) noexcept;
	~CodeMemoryScope();
	CodeMemoryScope(const CodeMemoryScope &) = delete;
	CodeMemoryScope &operator=(const CodeMemoryScope &) = delete;

private:
	CodeMemory *memory_;
	CodeMemory *outer_;
};

/* FEXCore's executable-memory hooks (FEXCore::Allocator::ExecutableMemoryHooks
 * has the same members) for a process with the region route: the owner's
 * functions, with the scope's engine in between. With no scope on the thread
 * they are the owner's alone. */
namespace code_memory_hooks {

[[nodiscard]] void *allocate(std::size_t size) noexcept;
void release(void *executable, std::size_t size);
void set_writable(bool writable);
[[nodiscard]] void *writable_alias(void *executable) noexcept;
void invalidate_instruction_cache(void *code, std::size_t size);

} // namespace code_memory_hooks

} // namespace uml::cpu::x86_64::jit
