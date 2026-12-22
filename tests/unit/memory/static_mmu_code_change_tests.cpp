// SPDX-License-Identifier: GPL-2.0-or-later
/* What the static MMU publishes as a code change. A translator keeps code for
 * a page it could fetch from, a guest-code page that grants execute, and a
 * change to the mapping leaves such a translation wrong only when the page
 * stops being executable or holds other bytes: another backing, or another
 * place in it. The tests hold both halves of that contract. A change that
 * keeps execute and the bytes (a fork write-protecting a page, an mprotect
 * round trip) publishes no code change, which is what keeps a forking process
 * from retranslating its working set; every change that can leave a
 * translation wrong publishes a range covering exactly the pages it can, so a
 * reader that retires only those ranges runs no stale code. */
#if DARWIN_UML_X86_64_GUEST
#include "frame_accounting.hpp"
#include "frame_heap.hpp"
#endif
#include "uml_darwin_guest.h"
#include "uml_darwin_static_mmu.h"
#include "address_space_types.hpp"
#include "allocation_fault.hpp"
#include "domain_registry_testing.hpp"
#include "execution_gate.hpp"
#include "require.hpp"
#include "scratch_backing.hpp"
#include "wait_until.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <span>
#include <sys/mman.h>
#include <algorithm>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

using uml::testing::ScratchBacking;
using uml::testing::require;

constexpr std::string_view backing_name = "uml-static-mmu-code-XXXXXX";
constexpr unsigned long page = DARWIN_UML_GUEST_PAGE_SIZE;
constexpr int rwx = PROT_READ | PROT_WRITE | PROT_EXEC;
constexpr int rx = PROT_READ | PROT_EXEC;
constexpr int rw = PROT_READ | PROT_WRITE;

struct Range final {
	std::uint64_t address;
	std::uint64_t length;
};

/* One generation, observed as a vCPU's engine does: through an execution
 * context, from the sequences the engine last consumed. */
class Observer final {
public:
	explicit Observer(unsigned long generation)
		: generation_{generation},
		  context_{darwin_uml_static_vm_execution_context_create(generation)}
	{
		require(context_ != nullptr);
		consume();
	}

	~Observer()
	{
		darwin_uml_static_vm_execution_context_destroy(context_);
	}

	Observer(const Observer &) = delete;
	Observer &operator=(const Observer &) = delete;

	/* Takes what changed since the last call: the mapping changes (-1 when
	 * the history cannot say) and the code ranges (-1 likewise). */
	void consume()
	{
		const auto now = darwin_uml_static_vm_execution_context_sequences(
			context_);
		std::array<darwin_uml_static_code_change, 64> coded{};
		std::uint64_t current = now.code_changes;
		const int count =
			darwin_uml_static_vm_execution_context_code_change_ranges(
				context_, code_seen_, coded.data(), coded.size(), &current);
		code_untracked = count < 0;
		code.clear();
		for (int index = 0; index < count; ++index)
			code.push_back({coded[index].address, coded[index].length});
		code_seen_ = current;

		std::array<darwin_uml_static_mapping_change, 64> mapped{};
		std::uint64_t mapping_current = now.mapping_changes;
		const int mapping_count = darwin_uml_static_vm_mapping_changes(
			generation_, mapping_seen_, mapped.data(), mapped.size(),
			&mapping_current);
		mapping_untracked = mapping_count < 0;
		mapping.clear();
		for (int index = 0; index < mapping_count; ++index)
			mapping.push_back({mapped[index].address, mapped[index].length});
		mapping_seen_ = mapping_current;
	}

	std::vector<Range> code;
	std::vector<Range> mapping;
	bool code_untracked{};
	bool mapping_untracked{};

private:
	unsigned long generation_;
	void *context_;
	std::uint64_t code_seen_{};
	std::uint64_t mapping_seen_{};
};

void map(unsigned long generation, unsigned long address, ScratchBacking &backing,
	unsigned long offset, unsigned long pages, int protection, int code)
{
	require(darwin_uml_static_vm_map_generation(generation,
		reinterpret_cast<void *>(address), backing.descriptor(), offset,
		pages * page, protection, code, 1) == 0);
}

void protect(unsigned long address, unsigned long pages, int protection)
{
	require(darwin_uml_static_vm_protect(reinterpret_cast<void *>(address),
		pages * page, protection) == 0);
}

void unmap(unsigned long generation, unsigned long address, unsigned long pages)
{
	require(darwin_uml_static_vm_unmap_generation(generation,
		reinterpret_cast<void *>(address), pages * page) == 0);
}

/* The change published exactly this code range, or none when `pages` is 0. */
void require_code(const Observer &seen, unsigned long address,
	unsigned long pages)
{
	if (pages == 0) {
		require(!seen.code_untracked && seen.code.empty());
		return;
	}
	require(!seen.code_untracked && seen.code.size() == 1 &&
		seen.code[0].address == address && seen.code[0].length == pages * page);
}

/* Fork write-protects the parent's pages and the parent writes them again
 * once the copy is broken or the child is gone: protection moves, the bytes
 * and execute stay, and no translation is wrong. Every kind of mapping call
 * says so, and the TLB-bound mapping history still names the pages. */
void test_a_protection_change_that_keeps_execute_and_bytes_changes_no_code()
{
	constexpr unsigned long generation = 501;
	constexpr unsigned long base = 0x100'0000;
	ScratchBacking backing{backing_name, 4 * page};
	map(generation, base, backing, 0, 4, rwx, 1);
	require(darwin_uml_static_vm_activate(generation) == 0);
	Observer seen{generation};

	protect(base, 4, rx);
	seen.consume();
	require_code(seen, 0, 0);
	require(!seen.mapping_untracked && seen.mapping.size() == 1 &&
		seen.mapping[0].address == base && seen.mapping[0].length == 4 * page);

	protect(base + page, 2, rwx);
	seen.consume();
	require_code(seen, 0, 0);
	require(seen.mapping.size() == 1);

	/* Through a mapping call over the same pages: the same backing and
	 * offsets, only the protection moves. */
	map(generation, base, backing, 0, 4, rx, 1);
	seen.consume();
	require_code(seen, 0, 0);
	require(seen.mapping.size() == 1);

	/* A batch of them, as a fork's walker publishes. */
	require(darwin_uml_static_vm_batch_begin(generation) == 0);
	map(generation, base, backing, 0, 2, rwx, 1);
	map(generation, base + 2 * page, backing, 2 * page, 2, rwx, 1);
	require(darwin_uml_static_vm_batch_end() == 0);
	seen.consume();
	require_code(seen, 0, 0);
	require(seen.mapping.size() == 2);

	/* Whether the guest may write does not change a translation either. */
	require(darwin_uml_static_vm_map_generation(generation,
		reinterpret_cast<void *>(base), backing.descriptor(), 0, 4 * page,
		rwx, 1, 0) == 0);
	seen.consume();
	require_code(seen, 0, 0);
	require(darwin_uml_static_vm_destroy(generation) == 0);
}

/* A page that stops being executable can no longer be translated from, and
 * the translations it had go: exactly the pages that lose execute. */
void test_losing_execute_publishes_the_pages_that_lose_it()
{
	constexpr unsigned long generation = 502;
	constexpr unsigned long base = 0x110'0000;
	ScratchBacking backing{backing_name, 4 * page};
	/* Two executable pages, then two that never could be translated from. */
	map(generation, base, backing, 0, 2, rwx, 1);
	map(generation, base + 2 * page, backing, 2 * page, 1, rw, 1);
	map(generation, base + 3 * page, backing, 3 * page, 1, rwx, 0);
	require(darwin_uml_static_vm_activate(generation) == 0);
	Observer seen{generation};

	protect(base, 4, PROT_READ);
	seen.consume();
	require_code(seen, base, 2);
	require(seen.mapping.size() == 1);

	/* Gaining it again was never a change a translation could be wrong
	 * about: none exists for the page. */
	protect(base, 4, rwx);
	seen.consume();
	require_code(seen, 0, 0);

	/* A round trip through no access at all, page by page. */
	protect(base + page, 1, PROT_NONE);
	seen.consume();
	require_code(seen, base + page, 1);
	protect(base + page, 1, rwx);
	seen.consume();
	require_code(seen, 0, 0);

	/* A mapping call that drops execute names the same pages. */
	map(generation, base, backing, 0, 2, rw, 1);
	seen.consume();
	require_code(seen, base, 2);
	require(darwin_uml_static_vm_destroy(generation) == 0);
}

/* The bytes of an executable page change by remapping it: to another place
 * in its backing, to another backing, or to a page that is no longer guest
 * code. Each publishes the page. */
void test_remapping_an_executable_page_publishes_it()
{
	constexpr unsigned long generation = 503;
	constexpr unsigned long base = 0x120'0000;
	ScratchBacking backing{backing_name, 8 * page};
	ScratchBacking other{backing_name, 8 * page};
	map(generation, base, backing, 0, 4, rwx, 1);
	require(darwin_uml_static_vm_activate(generation) == 0);
	Observer seen{generation};

	/* Copy-on-write breaks by giving the page another frame. */
	map(generation, base + page, backing, 5 * page, 1, rwx, 1);
	seen.consume();
	require_code(seen, base + page, 1);

	/* Another backing at the same offsets. */
	map(generation, base + 2 * page, other, 2 * page, 1, rwx, 1);
	seen.consume();
	require_code(seen, base + 2 * page, 1);

	/* Still guest code and still executable, in the place it was: nothing. */
	map(generation, base + 2 * page, other, 2 * page, 1, rx, 1);
	seen.consume();
	require_code(seen, 0, 0);

	/* It stops being guest code. */
	map(generation, base + 3 * page, backing, 3 * page, 1, rwx, 0);
	seen.consume();
	require_code(seen, base + 3 * page, 1);
	/* And starts again, which no translation was waiting for. */
	map(generation, base + 3 * page, backing, 3 * page, 1, rwx, 1);
	seen.consume();
	require_code(seen, 0, 0);

	/* A mapping that spans pages of both kinds publishes the span of those
	 * that change, no wider. */
	map(generation, base, backing, 4 * page, 4, rwx, 1);
	seen.consume();
	require(!seen.code_untracked && seen.code.size() == 1);
	require(seen.code[0].address == base && seen.code[0].length == 4 * page);
	require(darwin_uml_static_vm_destroy(generation) == 0);
}

/* A page that was not mapped has no translation to retire, so mapping one
 * publishes nothing (demand paging stays free of code changes), and removing
 * an executable one publishes it. */
void test_mapping_and_unmapping_pages()
{
	constexpr unsigned long generation = 504;
	constexpr unsigned long base = 0x130'0000;
	ScratchBacking backing{backing_name, 4 * page};
	require(darwin_uml_static_vm_activate(generation) == 0);
	Observer seen{generation};

	map(generation, base, backing, 0, 2, rwx, 1);
	map(generation, base + 2 * page, backing, 2 * page, 1, rw, 1);
	map(generation, base + 3 * page, backing, 3 * page, 1, rwx, 0);
	seen.consume();
	require_code(seen, 0, 0);
	require(seen.mapping.size() == 3);

	/* Pages that held no translations and an absent range. */
	unmap(generation, base + 2 * page, 2);
	unmap(generation, base + 8 * page, 4);
	seen.consume();
	require_code(seen, 0, 0);

	unmap(generation, base, 3);
	seen.consume();
	require_code(seen, base, 2);

	/* The same through a batch: a page the batch maps and unmaps again
	 * leaves nothing to retire, one it unmaps does. */
	map(generation, base, backing, 0, 2, rwx, 1);
	seen.consume();
	require(darwin_uml_static_vm_batch_begin(generation) == 0);
	map(generation, base + 4 * page, backing, 0, 1, rwx, 1);
	unmap(generation, base + 4 * page, 1);
	unmap(generation, base + page, 1);
	require(darwin_uml_static_vm_batch_end() == 0);
	seen.consume();
	require_code(seen, base + page, 1);
	require(darwin_uml_static_vm_destroy(generation) == 0);
}

/* exit_mmap() unmaps a task's whole user range in one call, 64 TiB or more.
 * The cost follows the pages mapped, not the range: a walk of every page of
 * it takes half a minute per exit. The pages inside go, those outside stay,
 * and the code range spans the translatable pages that went. */
void test_unmapping_a_sparse_user_range_costs_by_the_pages_mapped()
{
	constexpr unsigned long generation = 509;
	constexpr unsigned long below = 0x140'0000;
	constexpr unsigned long range_start = DARWIN_UML_NATIVE_ADDRESS_END;
	constexpr unsigned long range_end = DARWIN_UML_GUEST_ADDRESS_LIMIT;
	constexpr unsigned long inside = range_start + page;
	constexpr unsigned long above = range_end / 2;
	ScratchBacking backing{backing_name, 4 * page};
	map(generation, below, backing, 0, 1, rwx, 1);
	map(generation, inside, backing, page, 1, rwx, 1);
	map(generation, above, backing, 2 * page, 1, rx, 1);
	require(darwin_uml_static_vm_activate(generation) == 0);
	Observer seen{generation};

	const auto started = std::chrono::steady_clock::now();
	unmap(generation, range_start, (range_end - range_start) / page);
	require(std::chrono::steady_clock::now() - started <
		std::chrono::seconds{5});
	seen.consume();
	require_code(seen, inside, (above + page - inside) / page);

	/* What was below stays mapped, and what was inside is gone. */
	unmap(generation, inside, 1);
	unmap(generation, above, 1);
	seen.consume();
	require_code(seen, 0, 0);
	unmap(generation, below, 1);
	seen.consume();
	require_code(seen, below, 1);

	/* An empty generation costs the same: nothing to find. */
	const auto empty_started = std::chrono::steady_clock::now();
	unmap(generation, range_start, (range_end - range_start) / page);
	require(std::chrono::steady_clock::now() - empty_started <
		std::chrono::seconds{5});
	require(darwin_uml_static_vm_destroy(generation) == 0);
}

/* A batch judges each page against the mapping it replaces, once, and a
 * change that does not touch a translation costs a reader nothing. */
void test_a_batch_publishes_what_it_changes()
{
	constexpr unsigned long generation = 505;
	constexpr unsigned long base = 0x140'0000;
	ScratchBacking backing{backing_name, 8 * page};
	map(generation, base, backing, 0, 8, rwx, 1);
	require(darwin_uml_static_vm_activate(generation) == 0);
	Observer seen{generation};

	/* Write-protecting everything, then moving page 3 to another frame. */
	require(darwin_uml_static_vm_batch_begin(generation) == 0);
	map(generation, base, backing, 0, 8, rx, 1);
	map(generation, base + 3 * page, backing, 3 * page + 4 * page, 1, rx, 1);
	require(darwin_uml_static_vm_batch_end() == 0);
	seen.consume();
	require_code(seen, base + 3 * page, 1);

	/* More changed pages than a batch publishes ranges for: sixteen
	 * operations each remapping one page is as many ranges as it carries,
	 * a seventeenth leaves the history unable to say. */
	require(darwin_uml_static_vm_batch_begin(generation) == 0);
	for (unsigned long index = 0; index < 8; ++index)
		map(generation, base + index * page, backing,
			((index + 1) % 8) * page, 1, rx, 1);
	for (unsigned long index = 0; index < 8; ++index)
		map(generation, base + index * page, backing,
			((index + 2) % 8) * page, 1, rx, 1);
	map(generation, base, backing, 3 * page, 1, rx, 1);
	require(darwin_uml_static_vm_batch_end() == 0);
	seen.consume();
	require(seen.code_untracked);
	require(darwin_uml_static_vm_destroy(generation) == 0);
}

#if DARWIN_UML_X86_64_GUEST
/* A batch too wide to replay as ranges still marks its pages, for a reader
 * that can use the marks. */
void test_a_wide_batch_marks_its_pages()
{
	constexpr unsigned long generation = 511;
	constexpr unsigned long base = 0x1c0'0000;
	constexpr unsigned long untouched = base + 8 * page;
	ScratchBacking backing{backing_name, 9 * page};
	map(generation, base, backing, 0, 8, rwx, 1);
	map(generation, untouched, backing, 8 * page, 1, rwx, 1);
	require(darwin_uml_static_vm_activate(generation) == 0);
	void *const context =
		darwin_uml_static_vm_execution_context_create(generation);
	require(context != nullptr);
	/* Past the floor below which nothing is marked. */
	require(darwin_uml_static_vm_execution_context_begin(context,
		untouched) == 0);
	for (std::uint64_t change = 0;
	     change < uml::memory::CodeChangeRing::marks_floor; ++change)
		require(uml::memory::execution_context_publish_code_change(
			context, untouched));
	require(darwin_uml_static_vm_execution_context_end(context) == 0);
	Observer seen{generation};
	const auto before = darwin_uml_static_vm_execution_context_sequences(
		context).code_changes;

	/* Seventeen operations, one more than a batch publishes ranges for. */
	require(darwin_uml_static_vm_batch_begin(generation) == 0);
	for (unsigned long index = 0; index < 8; ++index)
		map(generation, base + index * page, backing,
			((index + 1) % 8) * page, 1, rx, 1);
	for (unsigned long index = 0; index < 8; ++index)
		map(generation, base + index * page, backing,
			((index + 2) % 8) * page, 1, rx, 1);
	map(generation, base, backing, 3 * page, 1, rx, 1);
	require(darwin_uml_static_vm_batch_end() == 0);
	seen.consume();
	require(seen.code_untracked);

	std::array<std::uint64_t, 9> asked{};
	for (std::size_t index = 0; index < asked.size(); ++index)
		asked[index] = base + index * page;
	std::array<std::uint8_t, 9> changed{};
	require(darwin_uml_static_vm_execution_context_code_pages_changed(
		context, before, asked.data(), asked.size(), changed.data()) == 8,
		"the marks do not name the eight pages the batch changed");
	for (std::size_t index = 0; index < 8; ++index)
		require(changed[index] == 1);
	require(changed[8] == 0);
	darwin_uml_static_vm_execution_context_destroy(context);
	require(darwin_uml_static_vm_destroy(generation) == 0);
}
#endif

/* A flush drops every mapping at once and names the whole address space,
 * because a reader that kept a translation could not tell which pages
 * Linux dropped for good. */
void test_a_flush_publishes_the_whole_address_space()
{
	constexpr unsigned long generation = 506;
	constexpr unsigned long base = 0x150'0000;
	ScratchBacking backing{backing_name, 2 * page};
	map(generation, base, backing, 0, 2, rwx, 1);
	Observer seen{generation};

	require(darwin_uml_static_vm_flush_generation(generation) == 0);
	seen.consume();
	require(!seen.code_untracked && seen.code.size() == 1);
	require(seen.code[0].length == 0);
	require(seen.mapping_untracked);

	/* Mapping again after the flush is a first mapping. */
	map(generation, base, backing, 0, 2, rwx, 1);
	seen.consume();
	require_code(seen, 0, 0);
	require(darwin_uml_static_vm_destroy(generation) == 0);
}

/* The page a uaccess found mapped to other backing than the kernel's PTE is
 * discarded, and its translations with it. */
void test_discarding_a_stale_page_publishes_it()
{
	constexpr unsigned long generation = 507;
	constexpr unsigned long base = 0x160'0000;
	ScratchBacking backing{backing_name, 2 * page};
	map(generation, base, backing, 0, 2, rwx, 1);
	require(darwin_uml_static_vm_activate(generation) == 0);
	Observer seen{generation};

	/* The page already names this backing and offset. */
	require(darwin_uml_static_vm_discard_if_stale(
		base, backing.descriptor(), 0) == 0);
	seen.consume();
	require_code(seen, 0, 0);
	require(seen.mapping.empty());

	require(darwin_uml_static_vm_discard_if_stale(
		base, backing.descriptor(), page) == 0);
	seen.consume();
	require_code(seen, base, 1);
	require(darwin_uml_static_vm_destroy(generation) == 0);
}

/* The stamp of a page certifies the bytes a translation was validated
 * against, and a store into a page that is writable but not executable moves
 * nothing, because no translator holds such a page. A page that leaves the
 * translatable state therefore moves its own stamp with the publication, and
 * only then: a change that keeps execute and the bytes leaves it alone. */
void test_a_published_page_moves_its_stamp()
{
	constexpr unsigned long generation = 508;
	constexpr unsigned long base = 0x170'0000;
	ScratchBacking backing{backing_name, 8 * page};
	map(generation, base, backing, 0, 6, rwx, 1);
	require(darwin_uml_static_vm_activate(generation) == 0);

	std::array<void *, 6> handles{};
	std::array<darwin_uml_static_code_page_stamp, 6> stamps{};
	for (unsigned long index = 0; index < handles.size(); ++index)
		require(darwin_uml_static_vm_code_page(generation,
			base + index * page, &handles[index], &stamps[index]) ==
			DARWIN_UML_STATIC_TRANSLATED);
	const auto moved = [&](unsigned long index) {
		darwin_uml_static_code_page_stamp now{};
		require(darwin_uml_static_vm_code_page_stamp(
			handles[index], &now) == 0);
		return now.version != stamps[index].version;
	};

	/* Keeping execute and the bytes: no stamp moves. */
	protect(base, 6, rx);
	protect(base, 6, rwx);
	for (unsigned long index = 0; index < handles.size(); ++index)
		require(!moved(index));

	/* Losing execute moves the pages that lose it, not their neighbours. */
	protect(base + page, 2, rw);
	require(!moved(0) && moved(1) && moved(2) && !moved(3));
	protect(base + page, 2, rwx);

	/* So does unmapping, and remapping to other bytes. */
	unmap(generation, base + 3 * page, 1);
	require(moved(3) && !moved(4));
	map(generation, base + 4 * page, backing, 7 * page, 1, rwx, 1);
	require(moved(4) && !moved(5));

	require(darwin_uml_static_vm_destroy(generation) == 0);
}

/* The kernel's immutable fact travels in bit 1 of `guest_code` and means
 * something only for guest code (bit 0). A caller that passes 0 or 1 never
 * sets it, and 3 does. The fact belongs to the mapping: changing it replaces
 * the mapping, which a translator sees as a mapping change, but it changes
 * neither the bytes nor the right to execute them, so it moves no stamp.
 * Gaining the fact publishes no code change. Losing it does, for the page
 * alone: what a consumer kept about the bytes on the strength of the fact
 * (rewritten code bound to the page by a hash) holds no longer, since another
 * mapping of the frame can change them with no word to this address space. A
 * replay of the same fact changes nothing. */
void test_the_immutable_fact_replaces_a_mapping_without_a_code_change()
{
	constexpr unsigned long generation = 509;
	constexpr unsigned long base = 0x180'0000;
	ScratchBacking backing{backing_name, 8 * page};
	map(generation, base, backing, 0, 4, rwx, 1);
	require(darwin_uml_static_vm_activate(generation) == 0);
	Observer seen{generation};

	void *handle = nullptr;
	darwin_uml_static_code_page_stamp before{};
	require(darwin_uml_static_vm_code_page(generation, base + page, &handle,
		&before) == DARWIN_UML_STATIC_TRANSLATED);
	const auto moved = [&] {
		darwin_uml_static_code_page_stamp now{};
		require(darwin_uml_static_vm_code_page_stamp(handle, &now) == 0);
		return now.version != before.version || now.identity != before.identity;
	};

	/* The fact on for one page. */
	map(generation, base + page, backing, page, 1, rwx, 3);
	seen.consume();
	require_code(seen, 0, 0);
	require(!seen.mapping_untracked && seen.mapping.size() == 1 &&
		seen.mapping[0].address == base + page &&
		seen.mapping[0].length == page);
	require(!moved());

	/* Again: the same mapping, nothing to publish. */
	map(generation, base + page, backing, page, 1, rwx, 3);
	seen.consume();
	require_code(seen, 0, 0);
	require(seen.mapping.empty());

	/* Bit 1 without bit 0 is guest code and never immutable; as it is the
	 * same mapping as the unflagged one, it publishes nothing for the pages
	 * that are not flagged. */
	map(generation, base + 2 * page, backing, 2 * page, 1, rwx, 2);
	seen.consume();
	require_code(seen, 0, 0);
	require(seen.mapping.empty());

	/* The protection round trip of a flagged page changes nothing; a fact
	 * that goes off replaces the mapping again and is published as a code
	 * change of that page, with the stamp where it was. */
	protect(base + page, 1, rx);
	protect(base + page, 1, rwx);
	seen.consume();
	require_code(seen, 0, 0);
	map(generation, base + page, backing, page, 1, rwx, 1);
	seen.consume();
	require_code(seen, base + page, 1);
	require(!seen.mapping_untracked && !seen.mapping.empty());
	require(!moved());
	/* Off to off again is a replay, and the fact coming back is a gain. */
	map(generation, base + page, backing, page, 1, rwx, 1);
	seen.consume();
	require_code(seen, 0, 0);
	map(generation, base + page, backing, page, 1, rwx, 3);
	seen.consume();
	require_code(seen, 0, 0);
	require(!moved());
	/* Losing it on a page that cannot hold code publishes nothing. */
	protect(base + page, 1, PROT_READ);
	seen.consume();
	map(generation, base + page, backing, page, 1, PROT_READ, 1);
	seen.consume();
	require_code(seen, 0, 0);

	/* Not guest code, flagged or not: a page that is not code is not made
	 * code by the fact. */
	map(generation, base + 3 * page, backing, 3 * page, 1, rwx, 0);
	seen.consume();
	require_code(seen, base + 3 * page, 1);
	void *plain = nullptr;
	darwin_uml_static_code_page_stamp unused{};
	require(darwin_uml_static_vm_code_page(generation, base + 3 * page,
		&plain, &unused) != DARWIN_UML_STATIC_TRANSLATED);
	require(darwin_uml_static_vm_destroy(generation) == 0);
}

/* Two mappings of one frame that disagree on the fact still name one
 * physical-page record: the stamp and the code history are the frame's, the
 * fact is the mapping's. */
void test_mappings_of_one_frame_that_disagree_share_its_record()
{
	constexpr unsigned long generation = 510;
	constexpr unsigned long base = 0x190'0000;
	ScratchBacking backing{backing_name, 4 * page};
	map(generation, base, backing, page, 1, rwx, 1);
	map(generation, base + 4 * page, backing, page, 1, rwx, 3);
	map(generation, base + 8 * page, backing, page, 1, rx, 3);
	require(darwin_uml_static_vm_activate(generation) == 0);

	std::array<void *, 3> handles{};
	std::array<darwin_uml_static_code_page_stamp, 3> stamps{};
	const std::array<unsigned long, 3> addresses{base, base + 4 * page,
		base + 8 * page};
	for (std::size_t index = 0; index < handles.size(); ++index)
		require(darwin_uml_static_vm_code_page(generation, addresses[index],
			&handles[index], &stamps[index]) == DARWIN_UML_STATIC_TRANSLATED);
	for (std::size_t index = 1; index < handles.size(); ++index) {
		require(handles[index] == handles[0]);
		require(stamps[index].identity == stamps[0].identity &&
			stamps[index].version == stamps[0].version);
	}

	/* One of them leaving does not take the frame's record from the others. */
	unmap(generation, base + 4 * page, 1);
	void *remaining = nullptr;
	darwin_uml_static_code_page_stamp stamp{};
	require(darwin_uml_static_vm_code_page(generation, base, &remaining,
		&stamp) == DARWIN_UML_STATIC_TRANSLATED);
	require(remaining == handles[0] && stamp.identity == stamps[0].identity);
	require(darwin_uml_static_vm_code_page(generation, base + 8 * page,
		&remaining, &stamp) == DARWIN_UML_STATIC_TRANSLATED);
	require(remaining == handles[0] && stamp.identity == stamps[0].identity);
	require(darwin_uml_static_vm_destroy(generation) == 0);
}

/* A page's stamp carries the fact of the mapping it was asked through, not
 * of the frame. A stamp read by handle names the frame and so never carries
 * the fact; the epoch moves at a publication and with it the version. */
void test_a_stamp_carries_the_epoch_and_the_mapping_fact()
{
	constexpr unsigned long generation = 511;
	constexpr unsigned long base = 0x1a0'0000;
	ScratchBacking backing{backing_name, 4 * page};
	map(generation, base, backing, 0, 1, rwx, 3);
	map(generation, base + page, backing, 0, 1, rwx, 1);
	map(generation, base + 2 * page, backing, page, 1, rx, 3);
	require(darwin_uml_static_vm_activate(generation) == 0);

	std::array<void *, 3> handles{};
	std::array<darwin_uml_static_code_page_stamp, 3> stamps{};
	for (std::size_t index = 0; index < handles.size(); ++index)
		require(darwin_uml_static_vm_code_page(generation,
			base + index * page, &handles[index], &stamps[index]) ==
			DARWIN_UML_STATIC_TRANSLATED);
	require((stamps[0].flags & DARWIN_UML_STATIC_STAMP_IMMUTABLE) != 0);
	require((stamps[1].flags & DARWIN_UML_STATIC_STAMP_IMMUTABLE) == 0);
	require((stamps[2].flags & DARWIN_UML_STATIC_STAMP_IMMUTABLE) != 0);
	for (const auto &stamp : stamps)
		require((stamp.flags & DARWIN_UML_STATIC_STAMP_NEVER_SHARE) == 0);
	require(handles[0] == handles[1] && handles[0] != handles[2]);
	require(stamps[0].epoch == stamps[1].epoch);

	/* By handle: the frame's own fields, and not the mapping's fact. */
	darwin_uml_static_code_page_stamp by_handle{};
	require(darwin_uml_static_vm_code_page_stamp(handles[0], &by_handle) == 0);
	require(by_handle.identity == stamps[0].identity &&
		by_handle.version == stamps[0].version &&
		by_handle.epoch == stamps[0].epoch && by_handle.flags == 0);

	/* A publication through the handle moves the version and the epoch of
	 * that frame only. */
	darwin_uml_static_vm_invalidate_code_page(handles[0]);
	require(darwin_uml_static_vm_code_page_stamp(handles[1], &by_handle) == 0);
	require(by_handle.version == stamps[0].version + 1 &&
		by_handle.epoch == stamps[0].epoch + 1);
	require(darwin_uml_static_vm_code_page_stamp(handles[2], &by_handle) == 0);
	require(by_handle.version == stamps[2].version &&
		by_handle.epoch == stamps[2].epoch);

	/* So does a copy into the page that publishes (a ptrace or
	 * /proc/pid/mem store, here as the bridge spells it). */
	const std::uint32_t word = 0xd503'201fU;
	require(darwin_uml_static_vm_copy_from_buffer(base, &word, sizeof word) ==
		0);
	require(darwin_uml_static_vm_code_page_stamp(handles[0], &by_handle) == 0);
	require(by_handle.version == stamps[0].version + 2 &&
		by_handle.epoch == stamps[0].epoch + 2);

	/* Flipping the fact on a mapping changes what a full query says. */
	map(generation, base + page, backing, 0, 1, rwx, 3);
	darwin_uml_static_code_page_stamp flipped{};
	void *again = nullptr;
	require(darwin_uml_static_vm_code_page(generation, base + page, &again,
		&flipped) == DARWIN_UML_STATIC_TRANSLATED);
	require(again == handles[0] &&
		(flipped.flags & DARWIN_UML_STATIC_STAMP_IMMUTABLE) != 0);
	require(darwin_uml_static_vm_destroy(generation) == 0);
}

/* A publication moves the stamp of the frame whatever view of it the
 * publisher has. Another generation maps the frame writable and not as guest
 * code, as a process that writes a file does, and its code synchronization
 * (IC IVAU) and the kernel's write through its address space each move the
 * epoch and the version of the frame an executable mapping holds: a verdict
 * filed for the frame's bytes is answered only under the epoch it was filed
 * under. A frame that nothing maps executable has no record to move, and
 * publishing it leaves the stamp of every other frame where it was. */
void test_a_publication_through_a_view_that_cannot_execute_moves_the_stamp()
{
	constexpr unsigned long reader = 513, writer = 514;
	constexpr unsigned long base = 0x1c0'0000, view = 0x1d0'0000;
	ScratchBacking backing{backing_name, 2 * page};
	map(reader, base, backing, 0, 1, rx, 3);
	map(writer, view, backing, 0, 2, rw, 0);
	require(darwin_uml_static_vm_activate(reader) == 0);
	void *handle = nullptr;
	darwin_uml_static_code_page_stamp before{};
	require(darwin_uml_static_vm_code_page(reader, base, &handle, &before) ==
		DARWIN_UML_STATIC_TRANSLATED);

	require(darwin_uml_static_vm_activate(writer) == 0);
	require(darwin_uml_static_vm_synchronize_code(view) == 0);
	darwin_uml_static_code_page_stamp after{};
	require(darwin_uml_static_vm_code_page_stamp(handle, &after) == 0);
	require(after.identity == before.identity &&
		after.version == before.version + 1 &&
		after.epoch == before.epoch + 1);

	require(darwin_uml_static_vm_invalidate_code_generation(writer, view,
		page) == 0);
	require(darwin_uml_static_vm_code_page_stamp(handle, &after) == 0);
	require(after.version == before.version + 2 &&
		after.epoch == before.epoch + 2);

	/* The second page is mapped by nobody as code: publishing it moves no
	 * stamp, the first page's included, and makes no record for it (the
	 * lookup of a view that cannot execute allocates nothing). */
	uml::memory::testing::reset_allocation_attempt_counts();
	require(darwin_uml_static_vm_activate(writer) == 0);
	require(darwin_uml_static_vm_synchronize_code(view + page) == 0);
	require(darwin_uml_static_vm_invalidate_code_generation(writer,
		view + page, page) == 0);
	require(uml::memory::testing::allocation_attempt_count(
		uml::memory::testing::AllocationSite::records) == 0 &&
		uml::memory::testing::allocation_attempt_count(
		uml::memory::testing::AllocationSite::code_record) == 0,
		"publishing a frame no executable mapping holds made a record");
	require(darwin_uml_static_vm_code_page_stamp(handle, &after) == 0);
	require(after.version == before.version + 2 &&
		after.epoch == before.epoch + 2);
	require(darwin_uml_static_vm_destroy(reader) == 0);
	require(darwin_uml_static_vm_destroy(writer) == 0);
}

/* A kernel write whose target page its address space does not map (the
 * software page table fills at faults) tells every generation but names no
 * frame, so no record is stepped. The epoch of every page moves at once
 * instead, and no version does: a verdict filed under any page's epoch is no
 * longer answered. */
void test_a_kernel_write_to_a_page_nobody_maps_moves_every_epoch()
{
	constexpr unsigned long reader = 515, writer = 516;
	constexpr unsigned long base = 0x1e0'0000, view = 0x1f0'0000;
	ScratchBacking backing{backing_name, 2 * page};
	map(reader, base, backing, 0, 2, rx, 3);
	map(writer, view, backing, 0, 1, rw, 0);
	unmap(writer, view, 1);
	require(darwin_uml_static_vm_activate(reader) == 0);
	std::array<void *, 2> handles{};
	std::array<darwin_uml_static_code_page_stamp, 2> before{}, after{};
	for (std::size_t index = 0; index < handles.size(); ++index)
		require(darwin_uml_static_vm_code_page(reader, base + index * page,
			&handles[index], &before[index]) == DARWIN_UML_STATIC_TRANSLATED);
	Observer seen{reader};

	for (unsigned round = 1; round <= 2; ++round) {
		require(darwin_uml_static_vm_invalidate_code_generation(writer, view,
			page) == 0);
		seen.consume();
		require(seen.code_untracked || !seen.code.empty());
		for (std::size_t index = 0; index < handles.size(); ++index) {
			require(darwin_uml_static_vm_code_page_stamp(handles[index],
				&after[index]) == 0);
			require(after[index].identity == before[index].identity &&
				after[index].version == before[index].version &&
				after[index].epoch != before[index].epoch &&
				(after[index].flags & DARWIN_UML_STATIC_STAMP_NEVER_SHARE) == 0,
				"a publication that names no frame left a stamp where it was");
			before[index] = after[index];
		}
	}
	require(darwin_uml_static_vm_destroy(reader) == 0);
	require(darwin_uml_static_vm_destroy(writer) == 0);
}

/* The kernel's write that names the frame it holds
 * (darwin_uml_vm_invalidate_code_frame) moves that frame's stamp, version and
 * epoch, as a write that names an address does: through the writer's view of
 * the frame whether or not it can execute, and, where the writer maps another
 * frame at the address by now, through the frame's record, which exists where
 * some mapping executes the frame. A frame that nothing maps executable has
 * no record to move, and the write makes none. A write that cannot name its
 * frame (a negative descriptor) moves no record and every epoch. */
void test_a_named_kernel_write_moves_the_stamp_of_its_frame()
{
	namespace testing = uml::memory::testing;
	constexpr unsigned long reader = 521, writer = 522;
	constexpr unsigned long base = 0x200'0000, view = 0x210'0000;
	ScratchBacking backing{backing_name, 2 * page};
	map(reader, base, backing, 0, 1, rx, 3);
	map(writer, view, backing, 0, 2, rw, 0);
	require(darwin_uml_static_vm_activate(reader) == 0);
	void *handle = nullptr;
	darwin_uml_static_code_page_stamp before{}, after{};
	require(darwin_uml_static_vm_code_page(reader, base, &handle, &before) ==
		DARWIN_UML_STATIC_TRANSLATED);

	/* The writer's view of the frame cannot execute. */
	require(darwin_uml_static_vm_invalidate_code_frame(writer, view, 4,
		backing.descriptor(), 0) == 0);
	require(darwin_uml_static_vm_code_page_stamp(handle, &after) == 0);
	require(after.identity == before.identity &&
		after.version == before.version + 1 &&
		after.epoch == before.epoch + 1,
		"a named write through a view that cannot execute left the stamp "
		"of its frame where it was");

	/* The writer maps the other frame at the address by now: the write
	 * names the first, which the writer does not map. */
	unmap(writer, view, 2);
	map(writer, view, backing, page, 1, rw, 0);
	require(darwin_uml_static_vm_invalidate_code_frame(writer, view, 4,
		backing.descriptor(), 0) == 0);
	require(darwin_uml_static_vm_code_page_stamp(handle, &after) == 0);
	require(after.version == before.version + 2 &&
		after.epoch == before.epoch + 2,
		"a named write for a frame the writer no longer maps left its "
		"epoch where it was");

	/* The frame named is the second, which nothing maps as code: no stamp
	 * moves and no record is made. */
	testing::reset_allocation_attempt_counts();
	require(darwin_uml_static_vm_invalidate_code_frame(writer, view, 4,
		backing.descriptor(), page) == 0);
	require(darwin_uml_static_vm_invalidate_code_frame(writer, view + page,
		4, backing.descriptor(), page) == 0);
	require(testing::allocation_attempt_count(
		testing::AllocationSite::records) == 0 &&
		testing::allocation_attempt_count(
		testing::AllocationSite::code_record) == 0,
		"a named write to a frame no executable mapping holds made a record");
	require(darwin_uml_static_vm_code_page_stamp(handle, &after) == 0);
	require(after.version == before.version + 2 &&
		after.epoch == before.epoch + 2,
		"a write to another frame moved the stamp of this one");

	/* A frame Linux cannot name moves the epoch of every page and no
	 * version. */
	require(darwin_uml_static_vm_invalidate_code_frame(writer, view, 4, -1,
		0) == 0);
	require(darwin_uml_static_vm_code_page_stamp(handle, &after) == 0);
	require(after.identity == before.identity &&
		after.version == before.version + 2 &&
		after.epoch != before.epoch + 2 &&
		(after.flags & DARWIN_UML_STATIC_STAMP_NEVER_SHARE) == 0,
		"a write that named no frame left the epochs where they were");
	require(darwin_uml_static_vm_destroy(reader) == 0);
	require(darwin_uml_static_vm_destroy(writer) == 0);
}

/* The count of publications that name no frame rides in the high bits of
 * every reported epoch, in a field of its own. At its limit the field would
 * wrap to the value it had before any such write, so a stamp reports
 * never-share from the very load of the count that reached the limit (not
 * from a flag set after it, which a reader can run ahead of), and the count
 * stops there. The row sets the count near the limit through the test seam. */
void test_the_count_of_unnamed_publications_fails_closed_at_its_limit()
{
	namespace testing = uml::memory::testing;
	constexpr unsigned long reader = 517, writer = 518;
	constexpr unsigned long base = 0x1c0'0000, view = 0x1d0'0000;
	ScratchBacking backing{backing_name, page};
	map(reader, base, backing, 0, 1, rx, 3);
	map(writer, view, backing, 0, 1, rw, 0);
	unmap(writer, view, 1);
	require(darwin_uml_static_vm_activate(reader) == 0);
	void *handle = nullptr;
	darwin_uml_static_code_page_stamp stamp{};
	require(darwin_uml_static_vm_code_page(reader, base, &handle, &stamp) ==
		DARWIN_UML_STATIC_TRANSLATED);
	const auto stamp_now = [&] {
		darwin_uml_static_code_page_stamp now{};
		require(darwin_uml_static_vm_code_page_stamp(handle, &now) == 0);
		return now;
	};
	const auto never_share = [](const darwin_uml_static_code_page_stamp &now) {
		return (now.flags & DARWIN_UML_STATIC_STAMP_NEVER_SHARE) != 0;
	};
	const auto unnamed_write = [&] {
		require(darwin_uml_static_vm_invalidate_code_generation(writer, view,
			page) == 0);
	};

	const auto saved = testing::unnamed_publication_count();
	const auto limit = testing::unnamed_publication_limit();
	testing::clear_sharing_latch();
	testing::set_unnamed_publication_count(limit - 2);
	const auto before = stamp_now();
	require(!never_share(before));

	/* One write short of the limit: the epoch moved, sharing stands. */
	unnamed_write();
	const auto below = stamp_now();
	require(below.epoch != before.epoch && !never_share(below),
		"a write below the limit of the count shared no verdict");
	require(testing::unnamed_publication_count() == limit - 1);

	/* The write that reaches it: never-share, with the latch cleared again,
	 * so that the stamp says it from the count alone. */
	unnamed_write();
	testing::clear_sharing_latch();
	require(never_share(stamp_now()),
		"a stamp at the limit of the count did not report never-share");
	require(testing::unnamed_publication_count() == limit);

	/* The count is where a reader that ran ahead of the latch finds it: at
	 * the limit, with the latch clear, whatever got it there. */
	testing::set_unnamed_publication_count(limit);
	testing::clear_sharing_latch();
	require(never_share(stamp_now()),
		"a stamp read between the count and the latch shared a verdict");

	/* It stops at the limit and stays never-share. */
	for (unsigned round = 0; round < 3; ++round) {
		unnamed_write();
		require(testing::unnamed_publication_count() == limit,
			"the count went past its limit");
		require(never_share(stamp_now()));
	}

	testing::set_unnamed_publication_count(saved);
	testing::clear_sharing_latch();
	require(!never_share(stamp_now()));
	require(darwin_uml_static_vm_destroy(reader) == 0);
	require(darwin_uml_static_vm_destroy(writer) == 0);
}

/* A kernel write into a guest-code page, the bytes a 4 KiB uaccess copies
 * back from the kernel's alias, lands either way. It publishes no code change
 * until code whose fetch is coherent with every store (x86) is about to run:
 * arm64 code sees the write only after its own instruction cache maintenance,
 * which publishes it. From then on it publishes the page and moves its stamp,
 * as a plain copy always does. */
void test_a_kernel_write_publishes_once_x86_code_may_run()
{
	constexpr unsigned long generation = 509;
	constexpr unsigned long base = 0x180'0000;
	ScratchBacking backing{backing_name, page};
	map(generation, base, backing, 0, 1, rwx, 1);
	require(darwin_uml_static_vm_activate(generation) == 0);
	Observer seen{generation};
	void *handle = nullptr;
	darwin_uml_static_code_page_stamp stamp{};
	require(darwin_uml_static_vm_code_page(generation, base, &handle,
		&stamp) == DARWIN_UML_STATIC_TRANSLATED);
	const auto moved = [&] {
		darwin_uml_static_code_page_stamp now{};
		require(darwin_uml_static_vm_code_page_stamp(handle, &now) == 0);
		const bool changed = now.version != stamp.version;
		stamp = now;
		return changed;
	};
	const auto holds = [&](unsigned long address, std::uint32_t expected) {
		void *host = nullptr;
		require(darwin_uml_static_vm_translate(generation, address,
			DARWIN_UML_STATIC_READ, &host) ==
			DARWIN_UML_STATIC_TRANSLATED);
		std::uint32_t value{};
		std::memcpy(&value, host, sizeof value);
		return value == expected;
	};

	const std::uint32_t first = 0xd503'201fU;
	require(darwin_uml_static_vm_copy_kernel_write(base + 8, &first,
		sizeof first) == 0);
	require(holds(base + 8, first));
	seen.consume();
	require_code(seen, 0, 0);
	require(!moved());

	/* A plain copy publishes whatever runs. */
	const std::uint32_t second = 0xd503'3fdfU;
	require(darwin_uml_static_vm_copy_from_buffer(base + 16, &second,
		sizeof second) == 0);
	require(holds(base + 16, second));
	seen.consume();
	require_code(seen, base, 1);
	require(moved());

	darwin_uml_static_vm_require_coherent_kernel_code_writes();
	darwin_uml_static_vm_require_coherent_kernel_code_writes();
	const std::uint32_t third = 0xd65f'03c0U;
#if DARWIN_UML_X86_64_GUEST
	/* The kernel reaches the page through its alias of the backing, which
	 * the host knows: the write names the page's own frame and publishes it
	 * once. */
	void *alias = mmap(nullptr, page, PROT_READ | PROT_WRITE, MAP_SHARED,
		backing.descriptor(), 0);
	require(alias != MAP_FAILED);
	uml::memory::FrameAccounting::note_direct_map(
		alias, page, backing.descriptor(), 0);
	std::memcpy(static_cast<unsigned char *>(alias) + 8, &third, sizeof third);
	require(darwin_uml_static_vm_copy_kernel_write(base + 8,
		static_cast<unsigned char *>(alias) + 8, sizeof third) == 0);
#else
	require(darwin_uml_static_vm_copy_kernel_write(base + 8, &third,
		sizeof third) == 0);
#endif
	require(holds(base + 8, third));
	seen.consume();
	require_code(seen, base, 1);
	require(moved());

#if DARWIN_UML_X86_64_GUEST
	/* A page that holds the frame for a translator hears of the write as its
	 * holder, once, by the bytes written. */
	void *const context =
		darwin_uml_static_vm_execution_context_create(generation);
	require(context != nullptr);
	const auto through_alias = [&](std::uint32_t value) {
		std::memcpy(static_cast<unsigned char *>(alias) + 8, &value,
			sizeof value);
		const auto before = darwin_uml_static_vm_execution_context_sequences(
			context).code_changes;
		require(darwin_uml_static_vm_copy_kernel_write(base + 8,
			static_cast<unsigned char *>(alias) + 8, sizeof value) == 0);
		return darwin_uml_static_vm_execution_context_sequences(
			context).code_changes - before;
	};
	const auto hold = [&](unsigned long address) {
		std::array<darwin_uml_static_frame_location, 4> owed{};
		darwin_uml_static_frame_hold held{};
		const int result = darwin_uml_static_vm_hold_code_frame(nullptr,
			generation, address, owed.data(), owed.size(), &held);
		require(result == DARWIN_UML_STATIC_FRAME_SETTLED ||
			result == DARWIN_UML_STATIC_FRAME_OWED);
	};
	map(generation, base + page, backing, 0, 1, rwx, 1);
	seen.consume();
	/* Held at another address only: that one hears of it there, and the
	 * page written still does. */
	hold(base + page);
	require(through_alias(0xd503'201fU) == 2);
	seen.consume();
	require(seen.code.size() == 2 && seen.code[0].address == base + page + 8 &&
		seen.code[0].length == 4 && seen.code[1].address == base &&
		seen.code[1].length == page);
	hold(base);
	require(through_alias(0xd503'3fdfU) == 2);
	seen.consume();
	require(seen.code.size() == 2);
	for (const auto &range : seen.code)
		require(range.length == 4 && (range.address == base + 8 ||
			range.address == base + page + 8));
	unmap(generation, base + page, 1);
	seen.consume();
	darwin_uml_static_vm_execution_context_destroy(context);

	/* A buffer that is no alias the host knows names no frame, whether or
	 * not the page's own word is present: every translation is read
	 * again. */
	const std::uint32_t fourth = 0xd503'201fU;
	require(darwin_uml_static_vm_copy_kernel_write(base + 8, &fourth,
		sizeof fourth) == 0);
	seen.consume();
	bool everything = seen.code_untracked;
	for (const auto &range : seen.code)
		everything = everything || range.length == 0;
	require(everything, "a write through no alias did not publish everything");
	uml::memory::FrameAccounting::note_direct_unmap(alias, page);
	munmap(alias, page);
#endif
	require(darwin_uml_static_vm_destroy(generation) == 0);
}

/* The history ring on its own: one generation's counter and records, in
 * either form of the record protocol. Where writers take no turns a publisher
 * can be driven one step at a time, and stopped between its reservation and
 * its claim, or between its claim and its seal, while others go on, which no
 * thread timing can promise. `kept` is what every record a publication sealed
 * holds, by sequence. */
class Ring final {
public:
	explicit Ring(bool turns = true)
		: ring_{std::make_unique<uml::memory::CodeChangeRing>()}
	{
		ring_->writers_take_turns = turns;
	}

	/* A whole publication of one range, as the mapping code makes it. */
	std::uint64_t publish(std::uint64_t address, std::uint64_t length)
	{
		const auto sequence = current() + 1;
		const uml::memory::CodeChangeRange range{address, length};
		uml::memory::publish_code_changes(changes_, *ring_, {&range, 1});
		kept_[sequence] = {address, length};
		return sequence;
	}

	/* One publication of several ranges, as a batch makes it. */
	void publish_batch(std::span<const uml::memory::CodeChangeRange> ranges)
	{
		const auto first = current() + 1;
		uml::memory::publish_code_changes(changes_, *ring_, ranges);
		for (std::size_t index = 0; index < ranges.size(); ++index)
			kept_[first + index] = {
				ranges[index].address, ranges[index].length};
	}

	/* The writers' turn, taken by the test itself. */
	void lock_writers() { ring_->lock_writers(); }
	void unlock_writers() { ring_->unlock_writers(); }

	/* A writer stopped after it claimed the record of the next change. */
	void claim_next()
	{
		require(uml::memory::claim_code_change(*ring_, current() + 1));
	}

	[[nodiscard]] std::uint64_t reserve()
	{
		return uml::memory::reserve_code_changes(changes_, 1);
	}

	[[nodiscard]] bool claim(std::uint64_t sequence)
	{
		return uml::memory::claim_code_change(*ring_, sequence);
	}

	void fill(std::uint64_t sequence, std::uint64_t address,
		std::uint64_t length)
	{
		uml::memory::fill_code_change(*ring_, sequence, {address, length});
	}

	void seal(std::uint64_t sequence)
	{
		uml::memory::seal_code_change(*ring_, sequence);
	}

	/* The rest of a publication whose sequence was reserved earlier. */
	[[nodiscard]] bool publish_reserved(std::uint64_t sequence,
		std::uint64_t address, std::uint64_t length)
	{
		return uml::memory::publish_reserved_code_change(
			*ring_, sequence, {address, length});
	}

	/* A record sealed by hand is as kept as a published one. */
	void note(std::uint64_t sequence, std::uint64_t address,
		std::uint64_t length)
	{
		kept_[sequence] = {address, length};
	}

	/* What the record that `sequence` indexes holds. */
	[[nodiscard]] std::uint64_t stamp(std::uint64_t sequence) const
	{
		const auto *record = ring_->record(uml::memory::code_change_index(sequence), false);
		return record ? record->sequence.load(std::memory_order_acquire) : 0;
	}

	[[nodiscard]] Range record(std::uint64_t sequence) const
	{
		const auto &held = *ring_->record(uml::memory::code_change_index(sequence), false);
		return {held.address.load(std::memory_order_relaxed),
			held.length.load(std::memory_order_relaxed)};
	}

	[[nodiscard]] std::uint64_t current() const
	{
		return changes_.load(std::memory_order_acquire);
	}

	/* What a reader that last consumed `after` is told. */
	[[nodiscard]] int since(std::uint64_t after, std::vector<Range> &out) const
	{
		std::vector<uml::memory::CodeChangeRange> ranges(2 * ring_length);
		const auto count = uml::memory::code_changes_since(
			changes_, *ring_, after, ranges.data(), ranges.size(), nullptr);
		out.clear();
		for (int index = 0; index < count; ++index)
			out.push_back({ranges[index].address, ranges[index].length});
		return count;
	}

	/* Every reader within a lap and a bit of the counter is told what
	 * changed, whole and in order, or is told to retire everything: never a
	 * range no publication kept, never another publication's range, and never
	 * nothing about a change it has not seen. A sequence in `lost` kept no
	 * record, so a reader that needs it is told to retire everything. */
	void require_every_reader(std::span<const std::uint64_t> lost = {}) const
	{
		const auto now = current();
		std::vector<Range> told;
		constexpr auto sweep = ring_length + 76;
		for (auto after = now > sweep ? now - sweep : 0; after <= now; ++after) {
			const auto count = since(after, told);
			if (after == now) {
				require(count == 0, "a reader up to date was told a change");
				continue;
			}
			bool needs_lost = false;
			for (const auto sequence : lost)
				needs_lost = needs_lost ||
					(sequence > after && sequence <= now);
			if (needs_lost) {
				require(count == -1,
					"a reader that needed a lost record was not told to "
					"retire everything");
				continue;
			}
			if (count < 0) {
				require(now - after > ring_length,
					"a reader within a lap was told to retire everything");
				continue;
			}
			require(static_cast<std::uint64_t>(count) == now - after,
				"a reader was told the wrong number of changes");
			for (int index = 0; index < count; ++index) {
				const auto found = kept_.find(after + 1 + index);
				require(found != kept_.end(),
					"a reader was told a change nobody kept");
				require(told[index].address == found->second.address &&
					told[index].length == found->second.length,
					"a reader was told another publication's range");
			}
		}
	}

#if DARWIN_UML_X86_64_GUEST
	static constexpr std::uint64_t ring_length = 4096;
#else
	static constexpr std::uint64_t ring_length = 1024;
#endif

private:
	std::atomic_uint64_t changes_{1};
	std::unique_ptr<uml::memory::CodeChangeRing> ring_;
	std::map<std::uint64_t, Range> kept_;
};

constexpr std::uint64_t ring_length = Ring::ring_length;

#if DARWIN_UML_X86_64_GUEST
void test_ring_residency()
{
	const auto host_page = static_cast<std::size_t>(getpagesize());
	const auto resident_bytes = [&](const void *address, std::size_t bytes) {
		const auto start = reinterpret_cast<std::uintptr_t>(address);
		const auto base = start & ~(host_page - 1);
		const auto pages = (start - base + bytes + host_page - 1) / host_page;
		std::vector<char> residency(pages);
		require(mincore(reinterpret_cast<const void *>(base),
			pages * host_page, residency.data()) == 0, "mincore failed");
		return static_cast<std::size_t>(std::count_if(residency.begin(),
			residency.end(), [](char flags) { return (flags & MINCORE_INCORE) != 0; })) *
			host_page;
	};

	uml::memory::DomainHeap heap;
	using EagerRing = std::array<uml::memory::CodeChangeRecord, 4096>;
	const auto before = uml::memory::testing::frame_metadata_bytes();
	const auto eager = uml::memory::make_in_heap<EagerRing>(&heap);
	const auto eager_resident = resident_bytes(eager.get(), sizeof(EagerRing));
	const auto eager_billed = uml::memory::testing::frame_metadata_bytes() - before;
	uml::memory::CodeChangeRing ring;
	const auto range = ring.mapped_bytes_for_testing();
	const auto cold = resident_bytes(range.data(), range.size());
	require(cold == 0, "creating a generation dirtied its code history");
	std::atomic_uint64_t changes{1};
	const auto publish = [&](std::uint64_t address) {
		const uml::memory::CodeChangeRange change{address, page};
		uml::memory::publish_code_changes(changes, ring, {&change, 1});
	};
	publish(0x10000);
	const auto first_write = resident_bytes(range.data(), range.size());
	require(first_write == host_page, "one publication dirtied more than one page");
	/* Up to the floor of the page marks, only records are written. */
	while (changes.load() < uml::memory::CodeChangeRing::marks_floor)
		publish(0x10000 + changes.load() * page);
	const auto records = (changes.load() * sizeof(uml::memory::CodeChangeRecord) /
		host_page + 1) * host_page;
	require(resident_bytes(range.data(), range.size()) <= records,
		"an address space that changes little paid for the page marks");
	for (std::size_t index = 0; index < ring_length; ++index)
		publish(0x10000 + index * page);
	const auto full = resident_bytes(range.data(), range.size());
	const auto new_billed = uml::memory::testing::frame_metadata_bytes() - before - eager_billed;
	require(full == range.size() && new_billed == 0);
	std::printf("Code history resident KiB: eager %zu, cold %zu, first write %zu, full %zu; "
		"frame accounting KiB: eager %zu, lazy %zu\n",
		eager_resident / 1024, cold / 1024, first_write / 1024, full / 1024,
		eager_billed / 1024, new_billed / 1024);
}
#endif
/* A writer's changes are counted when its turn ends, with their records
 * already sealed: a reader meanwhile is told nothing of them, and never to
 * retire everything on their account. */
void test_a_reader_meanwhile_sees_nothing_of_a_publication()
{
	std::atomic_uint64_t changes{1};
	auto ring = std::make_unique<uml::memory::CodeChangeRing>();
	std::array<uml::memory::CodeChangeRange, 4> told{};
	std::uint64_t current = 0;
	const auto since = [&](std::uint64_t after) {
		return uml::memory::code_changes_since(changes, *ring, after,
			told.data(), told.size(), &current);
	};
	{
		uml::memory::CodeChangePublication publication{changes, *ring};
		require(publication.next_sequence() == 2);
		publication.add({0x1000, 0x1000});
		publication.add({0x8000, 0x2000});
		require(changes.load() == 1, "a change was counted early");
		require(since(1) == 0 && current == 1);
	}
	require(since(1) == 2 && current == 3 && told[0].address == 0x1000 &&
		told[1].address == 0x8000 && told[1].length == 0x2000);
}

/* Writers take turns: a second one moves neither the count nor a record until
 * the first has ended its turn. */
void test_a_second_writer_waits_for_the_first()
{
	std::atomic_uint64_t changes{1};
	auto ring = std::make_unique<uml::memory::CodeChangeRing>();
	ring->writers_take_turns = true;
	std::atomic_bool asked{};
	std::atomic_bool published{};
	std::thread second;
	{
		uml::memory::CodeChangePublication publication{changes, *ring};
		publication.add({0x1000, 0x1000});
		second = std::thread{[&] {
			asked.store(true);
			const uml::memory::CodeChangeRange change{0x2000, 0x1000};
			uml::memory::publish_code_changes(changes, *ring, {&change, 1});
			published.store(true);
		}};
		require(uml::testing::waitUntil([&] { return asked.load(); },
			std::chrono::seconds{10}),
			"the second writer never started");
		std::this_thread::sleep_for(std::chrono::milliseconds{20});
		require(!published.load() && changes.load() == 1,
			"a writer did not wait for its turn");
	}
	second.join();
	std::array<uml::memory::CodeChangeRange, 4> told{};
	require(uml::memory::code_changes_since(changes, *ring, 1, told.data(),
		told.size(), nullptr) == 2);
	require(told[0].address == 0x1000 && told[1].address == 0x2000);
}

/* A writer a lap ahead takes the record a reader that far behind still needs:
 * that reader retires everything, and one a single change short of it does
 * not. */
void test_a_record_being_overwritten_retires_only_the_reader_a_lap_behind()
{
	Ring ring;
	for (std::uint64_t index = 0; index < ring_length; ++index)
		(void)ring.publish(0x4000'0000 + index * 0x1000, 0x1000);
	const auto now = ring.current();
	std::vector<Range> told;
	require(ring.since(now - ring_length, told) == static_cast<int>(ring_length));
	ring.claim_next();
	require(ring.stamp(now + 1) == uml::memory::code_change_claimed);
	require(ring.since(now - ring_length, told) == -1,
		"a record being written was handed out");
	require(ring.since(now - ring_length + 1, told) ==
		static_cast<int>(ring_length - 1));
}

/* A reader that keeps up with its writers is told every change, whole and in
 * order, and never to retire everything because a writer was in the middle of
 * one; a publication that has returned is in what it is told next. */
void test_a_reader_that_keeps_up_is_never_told_to_retire_everything()
{
	constexpr std::uint64_t per_publisher = 40000;
	constexpr std::uint64_t publishers = 2;
	std::atomic_uint64_t changes{1};
	auto ring = std::make_unique<uml::memory::CodeChangeRing>();
	ring->writers_take_turns = true;
	std::atomic_uint64_t consumed{1};
	std::array<std::atomic_uint64_t, publishers> returned{};
	const auto deadline =
		std::chrono::steady_clock::now() + std::chrono::seconds{60};

	const auto publisher = [&](std::uint64_t who) {
		for (std::uint64_t index = 0; index < per_publisher; ++index) {
			/* Never far enough ahead to take a record the reader
			 * still needs. */
			while (changes.load() - consumed.load() > ring_length / 2) {
				require(std::chrono::steady_clock::now() < deadline,
					"the reader stopped");
				std::this_thread::yield();
			}
			const uml::memory::CodeChangeRange change{
				(who + 1) << 40 | index * 0x1000, 0x1000};
			uml::memory::publish_code_changes(
				changes, *ring, {&change, 1});
			returned[who].store(index + 1, std::memory_order_release);
		}
	};
	std::thread first{publisher, 0}, second{publisher, 1};

	std::vector<uml::memory::CodeChangeRange> told(ring_length);
	std::array<std::uint64_t, publishers> next{};
	std::uint64_t cursor = 1;
	while (next[0] < per_publisher || next[1] < per_publisher) {
		require(std::chrono::steady_clock::now() < deadline,
			"the writers stopped");
		std::array<std::uint64_t, publishers> finished{};
		for (std::uint64_t who = 0; who < publishers; ++who)
			finished[who] = returned[who].load(std::memory_order_acquire);
		std::uint64_t current = 0;
		const auto count = uml::memory::code_changes_since(changes, *ring,
			cursor, told.data(), told.size(), &current);
		require(count >= 0,
			"a reader that keeps up was told to retire everything");
		for (int index = 0; index < count; ++index) {
			const auto who = (told[index].address >> 40) - 1;
			require(who < publishers && told[index].length == 0x1000 &&
				(told[index].address & ((1ULL << 40) - 1)) ==
					next[who] * 0x1000,
				"a change was lost, repeated or torn");
			++next[who];
		}
		for (std::uint64_t who = 0; who < publishers; ++who)
			require(next[who] >= finished[who],
				"a finished change was not told");
		cursor = current;
		consumed.store(cursor);
	}
	first.join();
	second.join();
}

/* The pages a reader holds, asked against the marks: 1 for a page that may
 * have changed, 0 for one that has not, -1 when the marks cannot say. */
class Marks final {
public:
	Marks() : ring_{std::make_unique<uml::memory::CodeChangeRing>()} {}

	void publish(std::uint64_t address, std::uint64_t length = page)
	{
		const uml::memory::CodeChangeRange change{address, length};
		uml::memory::publish_code_changes(changes_, *ring_, {&change, 1});
	}

	/* Past the floor below which nothing is marked. */
	void pass_the_floor()
	{
		while (current() < uml::memory::CodeChangeRing::marks_floor)
			publish(0x9000'0000);
	}

	[[nodiscard]] std::uint64_t current() const { return changes_.load(); }

	[[nodiscard]] uml::memory::CodeChangeRing &ring() { return *ring_; }
	[[nodiscard]] std::atomic_uint64_t &changes() { return changes_; }

	[[nodiscard]] int changed_since(std::uint64_t after,
		std::span<const std::uint64_t> pages, std::vector<std::uint8_t> &out)
	{
		out.assign(pages.size(), 0xff);
		return uml::memory::code_pages_changed_since(changes_, *ring_, after,
			pages.data(), pages.size(), out.data());
	}

private:
	std::atomic_uint64_t changes_{1};
	std::unique_ptr<uml::memory::CodeChangeRing> ring_;
};

#if DARWIN_UML_X86_64_GUEST
/* A reader further behind than the ring reaches asks which of its pages
 * changed: exactly the changed ones here, where none of them share a mark. */
void test_page_marks_name_what_changed_since_a_sequence()
{
	Marks marks;
	std::vector<std::uint8_t> out;
	const std::array<std::uint64_t, 4> pages{
		0x1000'0000, 0x2000'0000, 0x3000'0000, 0x4000'0000};
	require(marks.changed_since(1, pages, out) == -1,
		"marks answered for changes they never saw");
	marks.pass_the_floor();
	marks.publish(pages[3]);
	const auto early = marks.current();
	marks.publish(pages[0]);
	/* Several pages in one change, unaligned at both ends. */
	marks.publish(pages[1] + 8, 2 * page);
	for (std::uint64_t index = 0; index < 2 * ring_length; ++index)
		marks.publish(0x9000'0000);
	const std::array<std::uint64_t, 6> asked{pages[0], pages[1],
		pages[1] + page, pages[1] + 2 * page, pages[2], pages[3]};
	require(marks.changed_since(early, asked, out) == 4);
	require(out == std::vector<std::uint8_t>({1, 1, 1, 1, 0, 0}));
	require(marks.changed_since(marks.current(), asked, out) == 0);
	require(marks.changed_since(early - 1, asked, out) == 5 && out[5] == 1);
}

/* A change that names every page, or more pages than marks are kept for,
 * ends what the marks can say until the reader is past it. */
void test_page_marks_give_up_on_a_change_of_everything()
{
	const std::array<std::uint64_t, 1> pages{0x1000'0000};
	std::vector<std::uint8_t> out;
	for (const bool whole : {true, false}) {
		Marks marks;
		marks.pass_the_floor();
		const auto before = marks.current();
		if (whole)
			marks.publish(0, 0);
		else
			marks.publish(0x7000'0000,
				uml::memory::CodeChangeRing::widest_marked_change + page);
		require(marks.changed_since(before, pages, out) == -1);
		require(marks.changed_since(marks.current(), pages, out) == 0);
	}
	/* The widest change that is marked page by page. */
	Marks marks;
	marks.pass_the_floor();
	const auto before = marks.current();
	marks.publish(0x1000'0000,
		uml::memory::CodeChangeRing::widest_marked_change);
	require(marks.changed_since(before, pages, out) == 1);
}

/* A change published without a record is still marked. */
void test_an_unrecorded_change_is_marked()
{
	Marks marks;
	marks.pass_the_floor();
	const auto before = marks.current();
	uml::memory::CodeChangePublication{marks.changes(), marks.ring()}
		.add_unrecorded({0x1000'0000, page});
	std::array<uml::memory::CodeChangeRange, 2> told{};
	require(uml::memory::code_changes_since(marks.changes(), marks.ring(),
		before, told.data(), told.size(), nullptr) == -1);
	const std::array<std::uint64_t, 2> pages{0x1000'0000, 0x2000'0000};
	std::vector<std::uint8_t> out;
	require(marks.changed_since(before, pages, out) == 1 && out[0] == 1);
}

/* The first marked change is the one after marks_floor: a reader one short of
 * the floor has not seen a change that has no mark, and is not answered. */
void test_page_marks_begin_past_the_floor()
{
	constexpr auto floor = uml::memory::CodeChangeRing::marks_floor;
	Marks marks;
	std::vector<std::uint8_t> out;
	const std::array<std::uint64_t, 1> pages{0x1000'0000};
	while (marks.current() < floor - 1)
		marks.publish(0x9000'0000);
	marks.publish(pages[0]);
	require(marks.current() == floor);
	require(marks.changed_since(floor - 1, pages, out) == -1,
		"marks answered for a change that has none");
	require(marks.changed_since(floor, pages, out) == 0);
	marks.publish(pages[0]);
	require(marks.changed_since(floor, pages, out) == 1);
}

/* A reader asks which pages changed while writers publish: a page whose change
 * it has seen counted, after its cursor, is marked. */
void test_page_marks_answer_while_writers_publish()
{
	constexpr std::size_t writers = 3;
	constexpr std::size_t changes_each = 4000;
	Marks marks;
	marks.pass_the_floor();
	std::array<std::uint64_t, 64> pages{};
	std::array<std::atomic_uint64_t, 64> last{};
	for (std::size_t index = 0; index < pages.size(); ++index)
		pages[index] = 0x4000'0000 + index * 0x100'0000;
	std::atomic_size_t running{writers};
	std::vector<std::thread> threads;
	for (std::size_t writer = 0; writer < writers; ++writer)
		threads.emplace_back([&, writer] {
			for (std::size_t change = 0; change < changes_each; ++change) {
				const auto index = (writer * 21 + change) % pages.size();
				std::uint64_t sequence = 0;
				{
					uml::memory::CodeChangePublication publication{
						marks.changes(), marks.ring()};
					sequence = publication.next_sequence();
					publication.add({pages[index], page});
				}
				/* Noted once the change is counted. */
				auto noted = last[index].load();
				while (noted < sequence &&
				       !last[index].compare_exchange_weak(noted, sequence)) {
				}
			}
			--running;
		});
	std::vector<std::uint8_t> out;
	std::uint64_t cursor = marks.current();
	std::uint64_t asked = 0;
	for (bool more = true; more;) {
		more = running.load() != 0;
		std::array<std::uint64_t, 64> noted{};
		for (std::size_t index = 0; index < pages.size(); ++index)
			noted[index] = last[index].load(std::memory_order_acquire);
		const auto now = marks.changes().load(std::memory_order_acquire);
		require(marks.changed_since(cursor, pages, out) >= 0);
		for (std::size_t index = 0; index < pages.size(); ++index)
			if (noted[index] > cursor && noted[index] <= now) {
				require(out[index] == 1,
					"a change the reader saw counted was not marked");
				++asked;
			}
		cursor = now;
	}
	for (auto &thread : threads)
		thread.join();
	require(asked != 0);
}

/* No page that changed is ever left unmarked, whatever shares its mark: the
 * pages lie anywhere in the address space, so some do share one. */
void test_page_marks_never_lose_a_change()
{
	Marks marks;
	marks.pass_the_floor();
	std::map<std::uint64_t, std::uint64_t> last;
	std::uint64_t random = 0x2545'f491'4f6c'dd1dULL;
	const auto draw = [&](std::uint64_t below) {
		random ^= random << 13;
		random ^= random >> 7;
		random ^= random << 17;
		return random % below;
	};
	std::vector<std::uint64_t> pages;
	for (std::uint64_t index = 0; index < 4000; ++index)
		pages.push_back((1 + draw(1ULL << 34)) * page);
	std::vector<std::uint64_t> sequences{marks.current()};
	std::vector<std::uint8_t> out;
	std::uint64_t unchanged = 0;
	std::uint64_t unchanged_marked = 0;
	for (int round = 0; round < 40; ++round) {
		for (int change = 0; change < 500; ++change) {
			/* A guest that writes code writes some pages often. */
			const auto address = pages[draw(1200)];
			const auto length = (1 + draw(3)) * page;
			marks.publish(address, length);
			for (std::uint64_t at = 0; at < length; at += page)
				last[address + at] = marks.current();
		}
		sequences.push_back(marks.current());
		const auto after = sequences[sequences.size() - 2 - draw(
			std::min<std::uint64_t>(sequences.size() - 1, 8))];
		require(marks.changed_since(after, pages, out) >= 0);
		for (std::size_t index = 0; index < pages.size(); ++index) {
			const auto found = last.find(pages[index]);
			if (found != last.end() && found->second > after) {
				require(out[index] == 1, "a changed page was not marked");
			} else {
				++unchanged;
				unchanged_marked += out[index];
			}
		}
	}
	std::printf("Page marks: %llu of %llu unchanged pages marked\n",
		static_cast<unsigned long long>(unchanged_marked),
		static_cast<unsigned long long>(unchanged));
	require(unchanged_marked != 0 && unchanged_marked * 2 < unchanged);
}
#endif

/* A publication on a thread that is already publishing cannot wait for its
 * own turn: it counts its change without one, and from then on the ring tells
 * no reader what changed. */
void test_a_publication_within_a_publication_loses_the_history()
{
	std::atomic_uint64_t changes{1};
	auto ring = std::make_unique<uml::memory::CodeChangeRing>();
	ring->writers_take_turns = true;
	const uml::memory::CodeChangeRange first{0x1000'0000, page};
	const uml::memory::CodeChangeRange inner{0x2000'0000, page};
	std::array<uml::memory::CodeChangeRange, 8> told{};
	const auto since = [&](std::uint64_t sequence) {
		return uml::memory::code_changes_since(changes, *ring, sequence,
			told.data(), told.size(), nullptr);
	};
	{
		uml::memory::CodeChangePublication publication{changes, *ring};
		publication.add(first);
		/* As a handler on this thread would, on the same ring. */
		uml::memory::publish_code_changes(changes, *ring, {&inner, 1});
		require(changes.load() == 2);
		require(since(1) == -1, "a reader was told ranges past a lost one");
		publication.add(first);
	}
	/* The interrupted turn's changes are counted after it, not instead. */
	require(changes.load() == 4);
	for (std::uint64_t seen = 1; seen < 4; ++seen)
		require(since(seen) == -1);
	require(since(4) == 0);
	/* The thread takes the turn again, and the history stays lost. */
	require(!uml::memory::publishing_code_change.load(
		std::memory_order_relaxed));
	uml::memory::publish_code_changes(changes, *ring, {&first, 1});
	require(changes.load() == 5 && since(4) == -1);
	/* The turn was given up: another thread gets it. */
	std::thread{[&] {
		uml::memory::publish_code_changes(changes, *ring, {&first, 1});
	}}.join();
	require(changes.load() == 6);
#if DARWIN_UML_X86_64_GUEST
	std::uint8_t changed{};
	const std::uint64_t asked = first.address;
	require(uml::memory::code_pages_changed_since(changes, *ring,
		uml::memory::CodeChangeRing::capacity, &asked, 1, &changed) == -1,
		"marks answered for a history that was lost");
#endif
}

constexpr std::uint64_t poison = 0xdead'0000;

/* Without turns, a publisher that was reserved a lap before a newer one cannot
 * overwrite the newer record, and cannot make its own fields readable under
 * the newer stamp. It reserves and is stopped; a whole lap of others publish,
 * the last of them into the record it is about to write. When it goes on it
 * finds a newer stamp and keeps nothing, so readers see the newer record, and
 * the reader that needed its own change is a lap behind and is told to retire
 * everything. */
void test_a_late_publisher_cannot_overwrite_a_newer_record()
{
	Ring ring{false};
	const auto late = ring.reserve();
	for (std::uint64_t index = 1; index <= ring_length; ++index)
		(void)ring.publish(0x4000'0000 + index * 0x1000, 0x1000);
	const auto newer = late + ring_length;
	require(ring.current() == newer && ring.stamp(newer) == newer);
	const auto kept = ring.record(newer);

	require(!ring.publish_reserved(late, poison, poison));
	require(ring.stamp(newer) == newer,
		"a late publisher moved the stamp of a newer record");
	require(ring.record(newer).address == kept.address &&
		ring.record(newer).length == kept.length,
		"a late publisher overwrote a newer record");

	std::vector<Range> told;
	require(ring.since(newer - 1, told) == 1 && told.size() == 1 &&
		told[0].address == kept.address && told[0].length == kept.length);
	require(ring.since(late - 1, told) == -1);
	const std::uint64_t lost[] = {late};
	ring.require_every_reader(lost);
}

/* A publisher that holds a record and is stopped (preempted between its claim
 * and its fields) keeps it: a newer publisher of the same record loses without
 * waiting for it and writes nothing, so the fields the holder writes when it
 * goes on are never read under the newer stamp. Every reader that needs the
 * newer record is told to retire everything, whether the holder is still
 * stopped, has written its fields, or has sealed them, and the publisher of
 * the lap after finds the record sealed and older, and keeps its own. */
void test_a_publisher_that_holds_a_record_is_neither_overwritten_nor_waited_for()
{
	Ring ring{false};
	const auto held = ring.reserve();
	require(ring.claim(held));
	require(ring.stamp(held) == uml::memory::code_change_claimed);
	require(!ring.claim(held), "a record was claimed twice");

	for (std::uint64_t index = 1; index < ring_length; ++index)
		(void)ring.publish(0x4000'0000 + index * 0x1000, 0x1000);
	const auto newer = ring.reserve();
	require(newer == held + ring_length);
	require(!ring.publish_reserved(newer, 0x4100'0000, 0x1000),
		"a newer publisher took a record another holds");
	require(ring.stamp(held) == uml::memory::code_change_claimed,
		"a newer publisher moved the stamp of a record another holds");

	std::vector<Range> told;
	const std::uint64_t lost[] = {held, newer};
	require(ring.since(newer - 1, told) == -1);
	ring.require_every_reader(lost);

	/* The holder goes on: its fields are its own, and no reader takes them
	 * for the newer record. */
	ring.fill(held, 0x5000'0000, 0x1000);
	require(ring.since(newer - 1, told) == -1,
		"a holder's fields were read as a newer record");
	ring.require_every_reader(lost);
	ring.seal(held);
	ring.note(held, 0x5000'0000, 0x1000);
	require(ring.stamp(held) == held);
	require(ring.since(newer - 1, told) == -1,
		"a reader that needed a lost record was told nothing");
	const std::uint64_t still_lost[] = {newer};
	ring.require_every_reader(still_lost);

	const auto lap = held + 2 * ring_length;
	while (ring.current() + 1 < lap)
		(void)ring.publish(0x6000'0000 + ring.current() * 0x1000, 0x1000);
	require(ring.publish(0x7000'0000, 0x2000) == lap && ring.stamp(lap) == lap);
	require(ring.since(lap - 1, told) == 1 && told.size() == 1 &&
		told[0].address == 0x7000'0000 && told[0].length == 0x2000);
	ring.require_every_reader(still_lost);
}

/* Without turns a publication asks for no lock, so a guest's compiler pays
 * nothing for one: it goes through while the writers' lock is held, here by
 * its own thread, where asking for the lock would end the process. */
void test_a_publication_without_turns_asks_for_no_lock()
{
	Ring ring{false};
	const auto before = ring.current();
	ring.lock_writers();
	(void)ring.publish(0x4000'0000, 0x1000);
	ring.unlock_writers();
	std::vector<Range> told;
	require(ring.since(before, told) == 1);
}

/* Publications are read back in order across the end of the ring, and a
 * record never written is claimed from its zero. */
void test_publications_are_read_back_across_the_ring(bool turns)
{
	Ring ring{turns};
	std::vector<Range> told;
	require(ring.since(ring.current(), told) == 0);
	for (std::uint64_t index = 0; index < 3 * ring_length + 5; ++index)
		(void)ring.publish(0x4000'0000 + index * 0x1000, ring.current() + 1);
	ring.require_every_reader();
	const auto now = ring.current();
	require(ring.since(now - ring_length, told) == static_cast<int>(ring_length));
	require(told.front().length == now - ring_length + 1 &&
		told.back().length == now);
	require(ring.since(now - ring_length - 1, told) == -1);
}

/* One publisher's batch can be wider than the ring. It is the newer writer of
 * its own first records, so it wins each claim and what is kept is its last
 * lap; a reader that needs the part it overwrote is told to retire
 * everything. */
void test_a_batch_wider_than_the_ring_keeps_its_last_lap(bool turns)
{
	Ring ring{turns};
	(void)ring.publish(0x3000'0000, 0x1000);
	std::vector<uml::memory::CodeChangeRange> batch;
	for (std::uint64_t index = 0; index < ring_length + 476; ++index)
		batch.push_back({0x4000'0000 + index * 0x1000, index + 1});
	ring.publish_batch(batch);
	const auto now = ring.current();
	std::vector<Range> told;
	require(ring.since(now - ring_length, told) == static_cast<int>(ring_length));
	require(told.front().length == 477 && told.back().length == batch.size());
	require(ring.since(now - ring_length - 1, told) == -1);
	ring.require_every_reader();
}

/* The pair the publisher of `sequence` seals. It names its sequence, so a copy
 * that mixes two records, or takes another sequence's, names no sequence. */
constexpr uml::memory::CodeChangeRange sealed_by(std::uint64_t sequence)
{
	return {0x4000'0000'0000ULL + sequence * 0x1000, sequence * 3 + 1};
}

/* Two publishers and one reader lap the ring, as vCPUs and an engine do. A
 * reader copies a record's fields while the writer of the next lap stores
 * them, and what it accepts is a pair a writer sealed for that very sequence
 * (the stamp read after the copy rejects every other copy). The fields are
 * atomics, so the rejected copy is no data race either: a sanitizer sees the
 * overlap, which this row is run under (the tsan label). Its length is fixed
 * counts of publications and reads, and it waits for nothing but the start. */
void test_publishers_and_a_reader_lapping_the_ring_accept_only_sealed_pairs(
	bool turns)
{
	constexpr std::uint64_t per_publisher = 20000;
	constexpr std::uint64_t reads_at_least = 64;
	std::atomic_uint64_t changes{1};
	auto ring = std::make_unique<uml::memory::CodeChangeRing>();
	ring->writers_take_turns = turns;
	std::atomic_bool go{};
	std::atomic_int finished{};
	std::atomic_uint64_t wrong{};

	const auto started = [&] { return go.load(std::memory_order_acquire); };
	const auto bound = std::chrono::seconds{10};
	const auto publisher = [&] {
		require(uml::testing::waitUntil(started, bound,
			std::chrono::steady_clock::duration::zero()),
			"the publishers were never started");
		for (std::uint64_t index = 0; index < per_publisher; ++index) {
			if (turns) {
				uml::memory::CodeChangePublication publication{
					changes, *ring};
				publication.add(
					sealed_by(publication.next_sequence()));
				continue;
			}
			const auto sequence =
				uml::memory::reserve_code_changes(changes, 1);
			(void)uml::memory::publish_reserved_code_change(
				*ring, sequence, sealed_by(sequence));
		}
		finished.fetch_add(1, std::memory_order_release);
	};
	std::thread first{publisher}, second{publisher};
	std::thread reader{[&] {
		require(uml::testing::waitUntil(started, bound,
			std::chrono::steady_clock::duration::zero()),
			"the reader was never started");
		std::vector<uml::memory::CodeChangeRange> told(2 * ring_length);
		for (std::uint64_t round = 0;
		     finished.load(std::memory_order_acquire) < 2 ||
		     round < reads_at_least; ++round) {
			/* Most of a lap behind: the oldest records are the ones the
			 * next lap's publisher is about to take. Now and then a few
			 * behind, the newest. */
			const auto head = changes.load(std::memory_order_acquire);
			const auto behind = round % 4 == 3 ? 1 + round % 7
				: ring_length - 24 + round % 24;
			const auto after = head > behind ? head - behind : 0;
			std::uint64_t current = 0;
			const auto count = uml::memory::code_changes_since(changes, *ring,
				after, told.data(), told.size(), &current);
			if (count < 0)
				continue;
			if (static_cast<std::uint64_t>(count) !=
			    (current > after ? current - after : 0))
				wrong.fetch_add(1, std::memory_order_relaxed);
			for (int index = 0; index < count; ++index) {
				const auto expected = sealed_by(after + 1 + index);
				if (told[index].address != expected.address ||
				    told[index].length != expected.length)
					wrong.fetch_add(1, std::memory_order_relaxed);
			}
		}
	}};
	go.store(true, std::memory_order_release);
	first.join();
	second.join();
	reader.join();
	require(wrong.load() == 0,
		"a reader accepted a pair no publisher sealed for its sequence");

	/* The ring is quiet: the newest record is nobody's to lose, and is the
	 * pair its publisher sealed. */
	const auto now = changes.load();
	require(now == 1 + 2 * per_publisher);
	uml::memory::CodeChangeRange last[2]{};
	std::uint64_t seen = 0;
	require(uml::memory::code_changes_since(changes, *ring, now - 1, last, 2,
		&seen) == 1 && seen == now);
	require(last[0].address == sealed_by(now).address &&
		last[0].length == sealed_by(now).length);
}

} // namespace

int main()
{
#if DARWIN_UML_X86_64_GUEST
	test_ring_residency();
#endif
	test_a_protection_change_that_keeps_execute_and_bytes_changes_no_code();
	test_losing_execute_publishes_the_pages_that_lose_it();
	test_remapping_an_executable_page_publishes_it();
	test_mapping_and_unmapping_pages();
	test_unmapping_a_sparse_user_range_costs_by_the_pages_mapped();
	test_a_batch_publishes_what_it_changes();
#if DARWIN_UML_X86_64_GUEST
	test_a_wide_batch_marks_its_pages();
#endif
	test_a_flush_publishes_the_whole_address_space();
	test_discarding_a_stale_page_publishes_it();
	test_a_published_page_moves_its_stamp();
	test_the_immutable_fact_replaces_a_mapping_without_a_code_change();
	test_mappings_of_one_frame_that_disagree_share_its_record();
	test_a_stamp_carries_the_epoch_and_the_mapping_fact();
	test_a_publication_through_a_view_that_cannot_execute_moves_the_stamp();
	test_a_kernel_write_to_a_page_nobody_maps_moves_every_epoch();
	test_a_named_kernel_write_moves_the_stamp_of_its_frame();
	test_the_count_of_unnamed_publications_fails_closed_at_its_limit();
	test_a_kernel_write_publishes_once_x86_code_may_run();
	test_a_reader_meanwhile_sees_nothing_of_a_publication();
	test_a_second_writer_waits_for_the_first();
	test_a_record_being_overwritten_retires_only_the_reader_a_lap_behind();
	test_a_reader_that_keeps_up_is_never_told_to_retire_everything();
#if DARWIN_UML_X86_64_GUEST
	test_page_marks_name_what_changed_since_a_sequence();
	test_page_marks_give_up_on_a_change_of_everything();
	test_an_unrecorded_change_is_marked();
	test_page_marks_never_lose_a_change();
	test_page_marks_begin_past_the_floor();
	test_page_marks_answer_while_writers_publish();
#endif
	test_a_publication_within_a_publication_loses_the_history();
	test_a_publication_without_turns_asks_for_no_lock();
	test_a_late_publisher_cannot_overwrite_a_newer_record();
	test_a_publisher_that_holds_a_record_is_neither_overwritten_nor_waited_for();
	for (const bool turns : {true, false}) {
		test_publications_are_read_back_across_the_ring(turns);
		test_a_batch_wider_than_the_ring_keeps_its_last_lap(turns);
		test_publishers_and_a_reader_lapping_the_ring_accept_only_sealed_pairs(
			turns);
	}
	/* Every generation of every row is gone: no record counts a mapping. */
	require(uml::memory::testing::audit_executable_counts() == 0);
	require(uml::memory::testing::count_anomalies() == 0);
	std::puts("Static MMU code change tests passed");
	return 0;
}
