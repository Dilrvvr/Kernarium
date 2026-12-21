// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/aot_selection.hpp"
#include "cpu/arm64/aot/aot_active_entries.hpp"
#include "cpu/arm64/cpu_state.hpp"
#include "memory/static_guest_memory.hpp"
#include "memory/tlb.hpp"
#include "platform/host_capabilities.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <type_traits>

/* Ahead-of-time native code for the Android image's own arm64 libraries
 * (docs/architecture.md, "Ahead-of-time code"). The framework holds one
 * generated blob (tools/aot/rewrite.py): the entry routine, one unit of
 * rewritten code per library with its entry table and page digests. This
 * header is the whole boundary the gadget executor sees. Counters, reports
 * and test switches are in aot_diagnostics.hpp and exist only in builds that
 * set UML_AOT_DIAGNOSTICS. */
namespace uml::cpu::arm64::aot {

/* Whether AOT code may be entered. Decided by the select() of each run, before
 * its first executor, which reads the answer once when it is made; a process
 * whose launch selected nothing has it off (a diagnostics build, which tests
 * drive without a launch, takes the environment's answer: on unless
 * DARWIN_UML_AOT=0). Always off when the framework's blob is not valid. */
[[nodiscard]] bool enabled() noexcept;

/* The release the framework's blob was made from, as its header names it
 * (the ID points into the blob); empty when the blob is not valid. */
[[nodiscard]] std::optional<::uml::cpu::AotRelease> embedded_release() noexcept;

/* Whether `blob` (`size` bytes) has the layout the runtime reads: the library
 * records, the units and the page-digest hash in order and inside the blob,
 * every library's entry table and stored page hashes inside its unit, and a
 * hash that names only libraries and pages the blob holds and keeps a slot
 * empty. The runtime admits its directory once, and only for a blob that has
 * it. What the entry tables themselves name is checked with the artifact
 * (tools/aot/release_artifact.py), which reads all of them: a pass over them
 * at every start would read the whole table region. */
[[nodiscard]] bool blob_layout_is_sound(const std::uint8_t *blob,
	std::size_t size) noexcept;

/* The six I8MM encodings (SUDOT and USDOT by element, USDOT, SMMLA, UMMLA and
 * USMMLA) that rewritten code runs as the host's own word, where the unit was
 * built to (tools/aot/rewrite.py: I8MM_FORMS). */
[[nodiscard]] bool is_native_i8mm_word(std::uint32_t word) noexcept;

/* Where rewritten code is when the host takes an illegal instruction
 * `host_offset` bytes into `blob`: the word there is the one a unit runs as
 * a guest instruction's own, the first it holds for it after what pays for the
 * instruction (the charge, and the count where the layout counts), and
 * `guest_offset` is that instruction's offset in its library (the PC less the
 * load bias). `unit_offset` is where the unit begins, and the exit it leaves
 * an instruction to the engine by is 16 bytes in. False for any other offset.
 * The function reads only `blob`, inside `size`, and calls nothing: it runs
 * in a signal handler. */
struct NativeSite final {
	std::uint64_t guest_offset;
	std::uint32_t unit_offset;
	std::uint32_t library;
};
[[nodiscard]] bool native_site(const std::uint8_t *blob, std::size_t size,
	std::size_t host_offset, NativeSite &site) noexcept;

/* Admission for both engines. Both formats require host FEAT_DotProd.
 * The format with native SHA-512 also requires host FEAT_SHA512. */
[[nodiscard]] bool host_runs_blob(const std::uint8_t *blob, std::size_t size,
	const ::uml::platform::HostCapabilities &host) noexcept;

/* A launch's own word (--aot=) and the release it boots (null for a guest
 * that is not an Android release). The blob runs only with the release it
 * was made from: `automatic` is on (unless DARWIN_UML_AOT=0) only for that
 * release, and `on` fails for any other release or none. The decision is made
 * before any executor, so a launch the blob does not fit allocates nothing
 * of it. A run that starts again in the process (a guest restart) decides
 * again: a release the blob no longer fits is off, and a session that ran
 * without the component does not turn it on, so `automatic` runs on the
 * engine. False when it cannot be kept: `on` for a framework whose blob is not
 * valid, for a release it does not fit, or in a session that already runs
 * without it.
 *
 * Each call writes one line to stderr, so that a blob that is present and not
 * entered says so: "Darwin AOT: entered release <ID> (blob <n> bytes, <n>
 * libraries)", or "Darwin AOT: not entered: <reason>" (turned off by the
 * launch setting or the environment; the blob not valid; no release stated;
 * the release ID, the manifest digest or the system digest differs, the digests
 * to 12 hex digits; the session already runs without it). `forced_off` is the
 * launch's own reason for passing `off` where the person did not. The line
 * carries the release's public values only, no path. */
[[nodiscard]] bool select(::uml::cpu::AotSelection selection,
	const ::uml::cpu::AotRelease *release,
	std::string_view forced_off = {}) noexcept;

/* The end of a session: Android's clean power-off, whose guest was released to
 * the process, so that no executor of it exists. The next session's select()
 * chooses again, which a start without the component would otherwise forbid
 * for the rest of the process (the loader reuses it). A restart inside a
 * session is no end and keeps what its session chose. Nothing about a release
 * is remembered: select() validates it at every boot. */
void end_session() noexcept;

/* The session's choice as it stands, and putting it back: a start that took
 * the choice and then failed before its guest ran leaves the process as it
 * was. The value means nothing but to restore_choice(). */
[[nodiscard]] int choice() noexcept;
void restore_choice(int choice) noexcept;

/* What the component keeps in memory, which a JIT run charges to its cache
 * budget (arm64/jit/jit_cache_geometry.hpp). The tables of a binder are one
 * mapping of fresh pages: its instances, the heads of the index's hash chains
 * and its page slots, each from pages of its own, then the ring that holds
 * the page states of its instances. All zero bytes is the empty state of each
 * part, so the host backs only the pages a binder has used. */
inline constexpr std::size_t host_page_bytes = 16384;
inline constexpr std::size_t instance_record_bytes = 48;
inline constexpr std::size_t page_slot_record_bytes = 32;
/* Instances are found by hash chains over this many buckets. */
[[nodiscard]] constexpr std::size_t index_bucket_count(
	std::size_t instances) noexcept
{
	return 2 * instances;
}
/* The page states cached by (page, address space): 8 per instance, at least
 * 2048. */
[[nodiscard]] constexpr std::size_t page_slot_count(
	std::size_t instances) noexcept
{
	return instances * 8 > 2048 ? instances * 8 : 2048;
}
struct BinderTables final {
	std::size_t instances, heads, slots, ring, total;
};
/* The bytes of a binder that holds `instances` instances and whose ring of
 * page states is `ring_bytes` long, each part in whole host pages. */
[[nodiscard]] constexpr BinderTables binder_tables(std::size_t instances,
	std::size_t ring_bytes) noexcept
{
	const auto whole = [](std::size_t bytes) noexcept {
		return (bytes + host_page_bytes - 1) & ~(host_page_bytes - 1);
	};
	BinderTables tables{};
	tables.instances = whole(instances * instance_record_bytes);
	tables.heads = whole(index_bucket_count(instances) *
		sizeof(std::uint16_t));
	tables.slots = whole(page_slot_count(instances) * page_slot_record_bytes);
	tables.ring = whole(ring_bytes);
	tables.total = tables.instances + tables.heads + tables.slots +
		tables.ring;
	return tables;
}
/* What one executor's entry loop holds besides its binder's tables: the
 * binder object and the table of short entries (aot_entry_loop.hpp holds the
 * loop's state to it). */
inline constexpr std::size_t entry_state_allowance = 80U * 1024U;
/* What one more executor that enters rewritten code holds (its binder's
 * tables for the capacity and ring this build was made with, and its entry
 * loop's state), and what the process holds once (the verdict table the
 * address spaces share). A build's figures, whatever a run selects. */
struct Footprint final {
	std::size_t per_executor, process;
};
[[nodiscard]] Footprint footprint() noexcept;

/* Why an entry was refused, for the diagnostics build's counters. */
enum class Refusal : unsigned {
	tbi_disabled,
	sp_misaligned,
	exclusive_monitor,
	fp_environment,
	short_entry,
	/* The executor or the runtime could not take the entry: the JIT's stores
	 * are tracked while any vCPU holds a reservation, which rewritten code
	 * cannot do; and a host that answers an illegal instruction in rewritten
	 * code enters only with a free slot for the entry (enter()). */
	store_tracking,
	count,
};
void note_refusal(Refusal reason) noexcept;
/* Where a diagnostics build's test hook runs: after the dispatcher read the
 * address space's sequences, before anything is looked up (nothing in a
 * production build). */
void note_run_start() noexcept;
/* A number that changes when a diagnostics build's tests switch the
 * component on or off: the engine forgets what it learned about instructions
 * that faulted and about short entries (always 0 in a production build). */
[[nodiscard]] std::uint64_t learning_epoch() noexcept;
/* Bracket the engine's execution of one instruction rewritten code left to
 * it (counted and timed in a diagnostics build only). */
[[nodiscard]] std::uint64_t step_begin() noexcept;
void step_end(std::uint64_t began) noexcept;

/* Why AOT code returned; the first four numbers are the generator's. */
enum class Reason : std::uint64_t {
	budget = 0,
	branch = 1,
	step = 2,
	/* A system call: the PC is the next instruction. */
	svc = 3,
	/* The host took an illegal instruction at a guest instruction it runs as
	 * its own word (an I8MM form, on a host without FEAT_I8MM): the PC is that
	 * instruction, which did not run. It is the guest's illegal instruction,
	 * and the engine must not run it: its own gadgets carry the forms out. */
	illegal = 4,
};

/* `retired` is the budget the entry used up. In the product layout charge
 * points pay for the run that follows them in advance, so it is not a count
 * of instructions (a single RET reports 33); a build rewritten with
 * UML_AOT_COUNT_RETIRED reports the exact count. */
struct EnterResult final {
	Reason reason;
	std::uint64_t retired;
};

/* One guest instruction the rewritten code can be entered at. `pages` is
 * the state of the text pages of the instance it is in: byte p is 1 once
 * text page p matched its stored hash (rewritten code reads it
 * where it leaves a page; the binder alone writes it, between entries). */
struct Hit final {
	const void *native{};
	std::uint64_t bias{};
	std::uint32_t instance{};
	std::uint32_t library{};
	const std::uint8_t *pages{};
};

/* A library instance rewritten code may branch to. The thunk generated for
 * a cross-library branch reads `bias` and `pages` (tools/aot/rewrite.py:
 * CROSS_BIAS, CROSS_PAGES). */
struct CrossEntry final {
	std::uint64_t low;
	std::uint64_t high;
	std::uint64_t bias;
	const std::uint8_t *pages;
	std::uint32_t library;
	std::uint32_t reserved;
};
static_assert(offsetof(CrossEntry, bias) == 16 &&
	offsetof(CrossEntry, pages) == 24);

/* The answer of a cross-library lookup: the native code of a guest address
 * in another library instance, and that instance's entry. */
struct Target final {
	const void *native;
	const CrossEntry *entry;
};

/* What rewritten code asks the host for, and the libraries it may branch to
 * without leaving: the instances of the entered address space. The first
 * four members are called by the generated refill, lookup, MOPS and
 * page-crossing thunks (tools/aot/rewrite.py: XTAB_*); `count` and
 * `entries` follow, and everything after `entries` is the host's alone.
 *
 * One table belongs to one binder and so to one executor, and one thread uses
 * that executor at a time: it rebuilds the table (Binder::cross) and the
 * rewritten code it runs reads it, never at the same time. An executor
 * returned to a pool may be borrowed by another thread with its hint
 * intact; the pool's release and claim order that hand-over, and a hint is
 * only a guess that find() verifies. */
struct CrossTable final {
	/* The instances of one address space the table holds; one more is left
	 * to the engine. The hint names an entry in a byte. */
	static constexpr std::size_t capacity = 128;
	static_assert(capacity < 255);
	/* A lookup's guess is kept per 2^hint_shift bytes of address, folded to
	 * 2^hint_bits slots. */
	static constexpr unsigned hint_shift = 18;
	static constexpr unsigned hint_bits = 9;
	static constexpr std::size_t hint_slots = std::size_t{1} << hint_bits;
	[[nodiscard]] static constexpr std::size_t hint_slot(
		std::uint64_t address) noexcept
	{
		return static_cast<std::size_t>((address >> hint_shift) ^
			(address >> (hint_shift + hint_bits))) & (hint_slots - 1);
	}
	using Entry = CrossEntry;
	/* Fill the TLB entry of an access: `address` is the address the probe
	 * formed (the last byte of an access of more than one byte) and `code`
	 * is 0 or 1 (read or write) | bytes << 8. Answers whether the entry now
	 * holds the page and the access fits in it. */
	std::uint64_t (*refill)(void *tlb, std::uint64_t address,
		std::uint64_t code) noexcept;
	Target (*lookup)(const CrossTable *table, std::uint64_t address) noexcept;
	/* The epilogue of a memory copy or set (FEAT_MOPS) when the thunk's own
	 * fast path does not apply. `registers` holds the destination, count and
	 * source (the fill value of a set) and the flags, in that order; the
	 * three are updated as the engine's epilogue does. `kind` is 0 for CPYF,
	 * 1 for CPY and 2 for SET. Answers 1 when the epilogue completed, 0 when
	 * it stopped at a fault (the registers are committed to the region the
	 * fault is in) and 2 when the registers cannot have come from the
	 * prologue. */
	std::uint64_t (*mops)(CpuState *cpu, ::uml::memory::Tlb *tlb,
		std::uint64_t *registers, std::uint64_t kind) noexcept;
	/* A load or store of general or vector registers that crosses a page
	 * (the refill answered 2): performed from the frames the refill thunk
	 * saved, so that the code goes on at the next instruction. `address`
	 * and `code` are the refill's, `pc` the guest address of the
	 * instruction and `extra` the block the thunk pushed
	 * (aot_cross_access.hpp). Answers 1 when the access and its register
	 * writes are done and 0 when nothing changed and the engine must run the
	 * instruction. */
	std::uint64_t (*cross)(void *tlb, std::uint64_t address,
		std::uint64_t code, std::uint64_t pc,
		std::uint64_t *extra) noexcept;
	std::uint64_t count{};
	std::array<Entry, capacity> entries{};

	/* The host's lookup of the entry that holds `address`. Both answer the
	 * first entry of the table whose [low, high) holds it, or null. */
	[[nodiscard]] const Entry *find(std::uint64_t address) const noexcept;
	/* The scan over every entry in order: what find() must equal, and what
	 * it does for a table it cannot index. */
	[[nodiscard]] const Entry *find_by_scan(
		std::uint64_t address) const noexcept;
	/* Make `entries`[0, `count`), written in any order, the table: sort them
	 * by their low addresses and decide whether find() may index them. Call
	 * after every change to them. */
	void seal() noexcept;

	/* Set by seal(): the entries are not empty and none overlaps the next,
	 * so at most one holds any address (the first one then is that one) and
	 * the nearest entry at or below an address is the only one that can. */
	bool indexed{};
	/* A guess for each slot of the address: the entry that last held an
	 * address of it. Only a guess: find() uses one only when it is below
	 * `count` and its entry holds the address, so that what an older table
	 * left in a slot cannot change an answer, and it learns a slot only
	 * from the answer of the search that found it. */
	mutable std::array<std::uint8_t, hint_slots> hint{};

	/* The slot of the runtime's table of active entries that this table
	 * leased at its first entry on a host that answers an illegal
	 * instruction (aot_active_entries.hpp). A table that has entered is not
	 * copied; the binder gives the slot back as it is destroyed. */
	mutable EntrantLease entrant{};
};
static_assert(std::is_standard_layout_v<CrossTable>);
/* The generated thunks read the first four members, and the entry the host
 * answers with, by these offsets (tools/aot/rewrite.py). */
static_assert(offsetof(CrossTable, refill) == 0 &&
	offsetof(CrossTable, lookup) == 8 && offsetof(CrossTable, mops) == 16 &&
	offsetof(CrossTable, cross) == 24);

/* What the table's `lookup` answers when it scans every entry, the answer it
 * must give whatever the hint holds (a diagnostics build only, for tests). */
[[nodiscard]] Target lookup_by_scan(const CrossTable *table,
	std::uint64_t address) noexcept;

/* The libraries an address space has mapped, identified by the digest of
 * their code pages. Each text page is hashed (SHA-256) and the hash compared
 * with the one stored for the page before any rewritten instruction of it
 * runs (when find() is asked for an entry in it, and when rewritten code
 * leaves another page for it: it tests the page's state byte), and again
 * after the address space's code-change history names it. An instance with a
 * page whose hash differs is never entered again in that address space
 * generation; a page that cannot be read yet is tried again later. One
 * binder belongs to one executor thread. */
class Binder final {
public:
	/* How many instances the binder holds before it replaces the oldest, and
	 * how many bytes its page states may take (0: this build's). The states
	 * of every instance live in a ring of that size, so the page states
	 * never exceed it whatever the capacity; a ring shorter than the
	 * largest library leaves the binder without tables. */
	struct Limits final {
		std::size_t instances{};
		std::size_t ring_bytes{};
	};
	Binder() noexcept;
	explicit Binder(Limits limits) noexcept;
	~Binder();
	Binder(const Binder &) = delete;
	Binder &operator=(const Binder &) = delete;

	/* The AOT entry for `pc`, or an empty Hit. `context` is the executor's
	 * execution context (it names the code-change history); `code_changes`
	 * is the sequence the dispatcher read. */
	[[nodiscard]] Hit find(::uml::memory::StaticGuestMemory &memory,
		void *context, unsigned long generation, std::uint64_t code_changes,
		std::uint64_t pc) noexcept;
	/* The entry for `pc` in an instance find() returned, or an empty Hit. */
	[[nodiscard]] Hit entry(std::uint32_t instance,
		std::uint64_t pc) const noexcept;
	/* The instances rewritten code may branch to: those usable in
	 * `generation`, current as of the sequence find() was given (call it
	 * after find()). */
	[[nodiscard]] const CrossTable &cross(unsigned long generation,
		std::uint64_t code_changes) noexcept;
	/* The library and offset a guest address belongs to, for reports. */
	[[nodiscard]] bool locate(unsigned long generation, std::uint64_t address,
		std::uint32_t &library, std::uint64_t &offset) const noexcept;
	/* A diagnostics build's measure of the tables (instances, index and page
	 * slots): their size, and how much of it the host holds in memory. */
	[[nodiscard]] std::size_t tables_bytes() const noexcept;
	[[nodiscard]] std::size_t tables_resident_bytes() const noexcept;
	/* Whether the binder has its tables (a host that refuses the mapping, or
	 * a ring shorter than the largest library, leaves it without), and the
	 * page states it holds: the bytes of the instances in use, and the
	 * ring they are in. For tests of the ring's bound. */
	[[nodiscard]] bool has_tables() const noexcept
	{
		return tables_ != nullptr;
	}
	[[nodiscard]] std::size_t instances_in_use() const noexcept;
	[[nodiscard]] std::size_t page_state_bytes() const noexcept;
	[[nodiscard]] std::size_t ring_capacity() const noexcept
	{
		return ring_bytes_;
	}
	/* Make (or find) the instance of `library` at `bias` in `generation`
	 * without reading any page, and whether it is held after: the page
	 * states then are zero. For tests that fill the binder. */
	[[nodiscard]] bool bind_for_test(unsigned long generation,
		std::uint32_t library, std::uint64_t bias) noexcept;
	[[nodiscard]] bool holds_for_test(unsigned long generation,
		std::uint32_t library, std::uint64_t bias) noexcept;
	/* The library of the blob with the most text pages, and how many. */
	[[nodiscard]] static std::uint32_t largest_library_for_test() noexcept;
	[[nodiscard]] static std::size_t library_pages_for_test(
		std::uint32_t library) noexcept;

private:
	/* A library of an address space at a load bias. A place that has never
	 * held one is all zero bytes. */
	struct Instance final {
		unsigned long generation;
		std::uint64_t bias;
		std::uint64_t state_changes;
		/* `page_count` bytes, one per text page, in the binder's ring: 1 =
		 * its mapping carried the kernel's immutable fact, it matched its
		 * stored hash and no code change names it since (a mapping that
		 * loses the fact is one); as of `state_changes`. Rewritten code
		 * reads them. */
		std::uint8_t *pages;
		std::uint32_t library;
		std::uint32_t page_count;
		/* The next instance of the same hash bucket, plus one (0: none). */
		std::uint16_t chain;
		bool poisoned;
		bool used;
	};
	static_assert(std::is_trivial_v<Instance> && sizeof(Instance) == 48);
	/* What is known of a text page of an address space: the instance it is
	 * in and the code-change sequence that was current when it was bound. A
	 * slot of all zero bytes is empty. */
	struct PageSlot final {
		/* The page's address with bit 0 set. */
		std::uint64_t page{};
		std::uint64_t stamp{};
		/* An unreadable page, or a page of a mapping without the kernel's
		 * immutable fact, is not tried again before this many lookups. */
		std::uint64_t retry_at{};
		/* The low 32 bits of the address space's generation. A kernel
		 * generation is a 32-bit counter (memory/mmu/code_holders.hpp);
		 * the instance a slot names holds, and is checked for, the whole
		 * value. */
		std::uint32_t generation{};
		/* The instance the page is in, or -1: not in a library. */
		std::int16_t instance{-1};
		/* The wait before a retry doubles from 64 lookups to 65536: 0 is
		 * none, n is 64 << (n - 1). */
		std::uint8_t backoff{};
		/* The retry waits for a mapping that lacks the fact. */
		bool mutable_page{};
	};
	static_assert(sizeof(PageSlot) == 32);

	/* resolve() answers an instance index, none (not a library page, or a
	 * poisoned instance: remembered), or not_ready (do not remember). */
	static constexpr std::int32_t none = -1;
	static constexpr std::int32_t not_ready = -2;
	/* `mutable_page`: the mapping does not carry the kernel's immutable fact,
	 * so nothing says the bytes stay what they were hashed as. */
	enum class Verdict { match, unreadable, mutable_page, mismatch };
	[[nodiscard]] std::int32_t resolve(
		::uml::memory::StaticGuestMemory &memory, void *context,
		unsigned long generation, std::uint64_t code_changes,
		std::uint64_t page) noexcept;
	/* Bring the page states of every instance of `generation` up to
	 * `code_changes`: pages the code-change history names since an
	 * instance's last sequence are cleared. */
	void sync(void *context, unsigned long generation,
		std::uint64_t code_changes) noexcept;
	/* Hash text page `index` of the instance and compare it with the stored
	 * hash. */
	[[nodiscard]] Verdict verify_page(
		::uml::memory::StaticGuestMemory &memory, void *context,
		Instance &instance, std::uint64_t index) noexcept;
	/* Whether a code change after `sequence` touches [low, high). */
	[[nodiscard]] static bool changed_since(void *context,
		std::uint64_t sequence, std::uint64_t low, std::uint64_t high,
		std::uint64_t &current) noexcept;

	[[nodiscard]] std::size_t bucket_of(unsigned long generation,
		std::uint32_t library, std::uint64_t bias) const noexcept;
	/* The page states of a new instance of `pages` pages: the next bytes of
	 * the ring (from its start when they would pass its end), zeroed, after
	 * every instance whose states they overlap and the place the next
	 * instance takes were retired. The ring and the places age together,
	 * first in, first out. Null when the ring cannot hold the states. */
	[[nodiscard]] std::uint8_t *take_page_states(std::size_t pages,
		std::size_t place, std::size_t &freed, bool &evicted) noexcept;
	/* The instance of `library` at `bias`, made if it was not (null: the
	 * ring cannot hold its page states). */
	[[nodiscard]] Instance *bind_instance(unsigned long generation,
		std::uint32_t library, std::uint64_t bias,
		std::uint64_t code_changes) noexcept;
	[[nodiscard]] Instance *find_instance(unsigned long generation,
		std::uint32_t library, std::uint64_t bias) noexcept;
	void unlink_instance(std::size_t index) noexcept;
	void link_instance(std::size_t index) noexcept;
	/* The tables are one mapping of fresh pages: the instances, the heads of
	 * the index's hash chains (an instance's place plus one; 0: none) and
	 * the page slots, each from pages of its own. All zero bytes is the
	 * empty state of each, so the host backs the pages a binder has used
	 * and no more, and the capacity costs memory only as it is reached. A
	 * mapping the host refuses leaves the binder without tables: it finds
	 * nothing and the engine runs everything. */
	void *tables_{};
	std::size_t tables_size_{};
	Instance *instances_{};
	std::uint16_t *heads_{};
	PageSlot *pages_{};
	/* The page states of the instances: `ring_bytes_` bytes at the end of
	 * the tables, and where the next instance's states start. */
	std::uint8_t *ring_{};
	std::size_t ring_bytes_{};
	std::size_t ring_head_{};
	/* How many instances the binder holds, and the sizes derived from it. */
	std::size_t capacity_{};
	std::size_t index_buckets_{};
	std::size_t page_slots_{};
	/* Places [0, used_) of `instances_` have held an instance: the ones
	 * that are searched. */
	std::size_t used_{};
	/* The place the next instance takes, first in, first out. */
	std::size_t next_instance_{};
	std::uint64_t ticks_{};
	/* The last (generation, sequence) sync() brought the instances to. */
	unsigned long sync_generation_{};
	std::uint64_t sync_changes_{};
	/* The last code-change sequence find() was given (a diagnostics build
	 * counts how often it moves). The layout is the same in both
	 * compilations of the runtime, which share the executor's object. */
	[[maybe_unused]] std::uint64_t last_changes_{};
	/* Moves whenever the set of usable instances changes. */
	std::uint64_t epoch_{1};
	/* The instances of one address space (at most a library each, a few more
	 * where a library is mapped twice): one the table has no room for is
	 * left to the engine, never written past it. */
	CrossTable cross_{};
	unsigned long cross_generation_{};
	std::uint64_t cross_epoch_{};
	std::uint64_t cross_changes_{};
};

/* Run rewritten code from `hit` until it leaves. `budget` bounds the
 * instructions it may retire before it returns. The guest registers, vectors
 * and flags are committed in `cpu` on every return.
 *
 * A host without FEAT_I8MM takes an illegal instruction at an I8MM form the
 * unit carries as its own word. The runtime answers that one fault, a
 * synchronous trap of an undefined instruction on the thread that took it and
 * nowhere else: it returns Reason::illegal with the PC at the guest
 * instruction and everything else as it was before it. Any other SIGILL goes
 * on to the disposition it had before the first entry of the boot, and a host
 * that has the extension neither installs the handler nor keeps any state of
 * an entry.
 *
 * A host that answers the fault enters only while the handler stands and
 * the table has a slot in the runtime's table of active entries: a table
 * leases one slot at its first entry and keeps it until its binder is
 * destroyed (at most 256 slots, where a guest has at most 64 vCPUs, one
 * executor each). Otherwise, and while another entry of the same table is
 * running, the call returns nothing and the engine runs the code itself.
 * The function is never inlined: the handler finds the entry's frame at a
 * distance from the frame of this function. */
[[nodiscard, gnu::noinline]] std::optional<EnterResult> enter(CpuState &cpu,
	::uml::memory::Tlb &tlb, const Hit &hit, std::uint64_t budget,
	const CrossTable &table) noexcept;

} // namespace uml::cpu::arm64::aot
