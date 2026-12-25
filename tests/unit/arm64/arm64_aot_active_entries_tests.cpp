// SPDX-License-Identifier: GPL-2.0-or-later
/* The runtime's table of active entries (cpu/arm64/aot/aot_active_entries.hpp)
 * on slots the test makes.
 *
 * The lease: a table leases one slot at its first entry and keeps it, its
 * entries hold it one at a time (an entry in an entry of the table is not
 * made, and the one that runs is not touched), each of several tables has a
 * slot of its own, a table that finds none free is refused until a slot is
 * given back, and a slot given back holds no frame, whatever a jump out of an
 * entry left in it.
 *
 * The handler's choice: only a frame within the unit's reach above the stack
 * pointer is read through the stack, the entry is the one whose CpuState the
 * stack names, and of several frames the nearest is marked and no outer
 * one. */
#include "cpu/arm64/aot/aot_active_entries.hpp"
#include "require.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <thread>
#include <vector>

namespace {

using ::uml::testing::require;
namespace aot = ::uml::cpu::arm64::aot;

constexpr std::uintptr_t least = aot::entry_frame_least;
constexpr std::uintptr_t reach = aot::entry_frame_reach;
constexpr std::uintptr_t sp = 0x7000'1000;
int first_cpu = 0;
int second_cpu = 0;

void hold(aot::Entrant &slot, std::uintptr_t frame, const void *cpu)
{
	slot.cpu.store(cpu);
	slot.frame.store(frame);
}

[[nodiscard]] bool caught(const aot::Entrant &slot)
{
	return (slot.frame.load() & aot::entrant_caught) != 0;
}

/* What the handler does with a slot table: the answer, and how many times it
 * read the stack. */
struct Marked final {
	bool found;
	unsigned reads;
};

template <std::size_t Count>
[[nodiscard]] Marked mark(std::array<aot::Entrant, Count> &slots,
	std::uintptr_t stack_pointer, const void *named)
{
	Marked marked{false, 0};
	marked.found = aot::mark_entry_at(slots.data(), slots.size(),
		stack_pointer, [&] {
			++marked.reads;
			return named;
		});
	return marked;
}

/* A frame is the entry's only within the unit's reach above the stack
 * pointer, and the stack is not read for any other. */
void only_a_frame_in_reach_is_read()
{
	struct Case final {
		std::uintptr_t frame;
		bool in_reach;
	};
	const Case cases[] = {
		{sp + least, true}, {sp + least + 16, true}, {sp + reach, true},
		{sp + reach + 16, false}, {sp + least - 16, false},
		{sp + 16, false}, {sp, false}, {sp - 16, false}, {0, false},
		{sp + 0x4000, false},
	};
	for (const auto &item : cases) {
		std::array<aot::Entrant, 3> slots;
		hold(slots[1], item.frame, &first_cpu);
		const auto marked = mark(slots, sp, &first_cpu);
		require(marked.found == item.in_reach, "the reach of the frame");
		require(marked.reads == (item.in_reach ? 1U : 0U),
			"the stack is read only for a frame in reach");
		require(caught(slots[1]) == item.in_reach);
		require(!caught(slots[0]) && !caught(slots[2]));
	}
}

/* The stack names the CpuState the entry runs: a slot of another is not it. */
void the_cpu_state_must_be_the_entrys()
{
	std::array<aot::Entrant, 4> slots;
	hold(slots[2], sp + 0x300, &first_cpu);
	const auto marked = mark(slots, sp, &second_cpu);
	require(!marked.found && marked.reads == 1);
	require(!caught(slots[2]));
	/* A slot of another CpuState does not hide the entry's. */
	hold(slots[0], sp + 0x200, &second_cpu);
	require(mark(slots, sp, &first_cpu).found);
	require(caught(slots[2]) && !caught(slots[0]));
}

/* An entry made from a handler on the stack of another, with the same
 * CpuState, has the outer one's frame above its own, both within reach of a
 * fault in the inner: the inner is the entry, and the outer is not marked,
 * whatever the order of the slots. */
void a_nested_entry_marks_the_nearest_frame_only()
{
	for (unsigned order = 0; order < 2; ++order) {
		std::array<aot::Entrant, 4> slots;
		const std::size_t outer = order == 0 ? 1 : 3;
		const std::size_t inner = order == 0 ? 3 : 1;
		hold(slots[outer], sp + 0x700, &first_cpu);
		hold(slots[inner], sp + 0x200, &first_cpu);
		const auto marked = mark(slots, sp, &first_cpu);
		require(marked.found && marked.reads == 1);
		require(caught(slots[inner]), "the inner entry is marked");
		require(!caught(slots[outer]), "the outer entry is never marked");
		/* The fault of the outer entry, after the inner has returned. */
		slots[inner].frame.store(0);
		slots[outer].frame.store(sp + 0x700);
		require(mark(slots, sp + 0x600 - 0x110, &first_cpu).found);
		require(caught(slots[outer]));
	}
	/* The nearest frame that is a frame of another CpuState is no entry of
	 * this one, and the outer is. */
	std::array<aot::Entrant, 3> slots;
	hold(slots[0], sp + 0x700, &first_cpu);
	hold(slots[1], sp + 0x200, &second_cpu);
	require(mark(slots, sp, &first_cpu).found);
	require(caught(slots[0]) && !caught(slots[1]));
}

/* Two slots that hold the same frame (one left held by a jump out of an
 * entry): the entry's own is marked, and so is the other. */
void slots_with_the_same_frame_are_marked_together()
{
	std::array<aot::Entrant, 3> slots;
	hold(slots[0], sp + 0x400, &first_cpu);
	hold(slots[2], sp + 0x400, &first_cpu);
	require(mark(slots, sp, &first_cpu).found);
	require(caught(slots[0]) && caught(slots[2]) && !caught(slots[1]));
}

/* A slot already marked is still the entry's (a second fault of it), and a
 * mark does not change which frame is nearest. */
void a_marked_slot_is_still_the_entrys()
{
	std::array<aot::Entrant, 2> slots;
	hold(slots[0], (sp + 0x400) | aot::entrant_caught, &first_cpu);
	hold(slots[1], sp + 0x600, &first_cpu);
	require(mark(slots, sp, &first_cpu).found);
	require(caught(slots[0]) && !caught(slots[1]));
	require(mark(slots, sp, &first_cpu).found);
	require((slots[0].frame.load() & ~aot::entrant_caught) == sp + 0x400);
}

/* A table that holds nothing is nobody's. */
void an_empty_table_is_nobodys()
{
	std::array<aot::Entrant, 8> slots;
	const auto marked = mark(slots, sp, &first_cpu);
	require(!marked.found && marked.reads == 0);
}

/* ---- The lease. ---- */

using Table = aot::EntrantTable<2>; /* four slots */

struct Owner final {
	aot::EntrantLease lease;
	char self; /* what the table that holds it is */
};

/* One slot for each table, kept from the first entry to the last: the slot
 * does not change, and an entry takes it and gives it back. */
void a_table_keeps_the_slot_it_leased()
{
	Table table;
	Owner owner{};
	require(owner.lease.slot < 0);
	auto *first = table.hold(owner.lease, &owner, &first_cpu, 0x7000'0100);
	require(first != nullptr && owner.lease.slot >= 0);
	require(first->frame.load() == 0x7000'0100 &&
		first->cpu.load() == &first_cpu);
	require(first->owner.load() == reinterpret_cast<std::uintptr_t>(&owner));
	require(!Table::give_back(*first));
	require(first->frame.load() == 0, "the slot holds no frame between entries");
	for (unsigned entry = 0; entry < 20; ++entry) {
		auto *again = table.hold(owner.lease, &owner, &second_cpu,
			0x7000'0200 + 16 * entry);
		require(again == first, "the table's slot changed");
		require(again->cpu.load() == &second_cpu);
		require(!Table::give_back(*again));
	}
}

/* An entry in an entry of the table is not made, and the entry that runs keeps
 * its frame and its CpuState and is still answered. */
void an_entry_in_an_entry_of_its_table_is_not_made()
{
	Table table;
	Owner owner{};
	auto *outer = table.hold(owner.lease, &owner, &first_cpu, 0x7000'0400);
	require(outer != nullptr);
	require(table.hold(owner.lease, &owner, &second_cpu, 0x7000'0300) ==
		nullptr, "an entry was made in an entry of its table");
	require(outer->frame.load() == 0x7000'0400 &&
		outer->cpu.load() == &first_cpu, "the entry that runs was touched");
	/* The fault in the outer entry is its own. */
	require(table.mark(0x7000'0400 - 0x200, [] { return &first_cpu; }));
	require(Table::give_back(*outer), "the outer entry was not answered");
	require(table.hold(owner.lease, &owner, &second_cpu, 0x7000'0300) == outer);
}

/* Each table has a slot of its own; the table that finds none free is refused,
 * and asks again only once a slot is given back. */
void tables_have_slots_of_their_own_until_there_are_none()
{
	Table table;
	std::array<Owner, 5> owners{};
	std::array<aot::Entrant *, 5> held{};
	for (unsigned index = 0; index < 4; ++index) {
		held[index] = table.hold(owners[index].lease, &owners[index],
			&first_cpu, 0x7000'1000 + 16 * index);
		require(held[index] != nullptr, "a table found no slot");
		for (unsigned other = 0; other < index; ++other)
			require(held[other] != held[index],
				"two tables were given one slot");
	}
	/* Not one of the four is entered twice, and a fifth finds none. */
	for (unsigned attempt = 0; attempt < 3; ++attempt)
		require(table.hold(owners[4].lease, &owners[4], &first_cpu,
				0x7000'2000) == nullptr,
			"a table was given a slot there is none of");
	require(owners[4].lease.slot < 0);
	/* The entries return; the slots are still leased. */
	for (unsigned index = 0; index < 4; ++index)
		require(!Table::give_back(*held[index]));
	require(table.hold(owners[4].lease, &owners[4], &first_cpu, 0x7000'2000) ==
		nullptr, "a slot that is leased was given to another table");
	/* One table's slot is given back: the fifth has it. */
	const auto freed = owners[2].lease.slot;
	table.release(owners[2].lease);
	require(owners[2].lease.slot < 0);
	auto *taken = table.hold(owners[4].lease, &owners[4], &first_cpu, 0x7000'2000);
	require(taken == held[2] && owners[4].lease.slot == freed,
		"a slot that was given back was not leased again");
	require(taken->owner.load() == reinterpret_cast<std::uintptr_t>(&owners[4]));
	/* The table that gave its slot back leases a slot when there is one. */
	require(table.hold(owners[2].lease, &owners[2], &first_cpu, 0x7000'3000) ==
		nullptr);
	table.release(owners[0].lease);
	require(table.hold(owners[2].lease, &owners[2], &first_cpu, 0x7000'3000) ==
		held[0]);
}

/* A jump out of an entry leaves its frame in the slot; the table that gave
 * the slot back leaves none, for the next table to find. */
void a_slot_given_back_holds_no_frame()
{
	Table table;
	std::array<Owner, 4> owners{};
	for (auto &owner : owners)
		require(table.hold(owner.lease, &owner, &first_cpu, 0x7000'4000) !=
			nullptr, "a table found no slot");
	/* The entries are left held (a jump out of them): none is entered. */
	for (auto &owner : owners)
		require(table.hold(owner.lease, &owner, &first_cpu, 0x7000'4100) ==
			nullptr);
	for (auto &owner : owners)
		table.release(owner.lease);
	for (std::size_t index = 0; index < Table::size; ++index) {
		require(table[index].frame.load() == 0 &&
			table[index].cpu.load() == nullptr &&
			table[index].owner.load() == 0,
			"a slot given back was not cleared");
	}
	/* Four tables again, in four slots, each entered. */
	std::array<Owner, 4> next{};
	for (auto &owner : next)
		require(table.hold(owner.lease, &owner, &second_cpu, 0x7000'5000) !=
			nullptr, "a slot that was given back was not entered");
}

/* A table that was never entered gives nothing back. */
void a_table_that_never_entered_releases_nothing()
{
	Table table;
	Owner leased{}, idle{};
	auto *slot = table.hold(leased.lease, &leased, &first_cpu, 0x7000'6000);
	require(slot != nullptr);
	table.release(idle.lease);
	require(slot->owner.load() == reinterpret_cast<std::uintptr_t>(&leased) &&
		slot->frame.load() == 0x7000'6000);
}

/* Threads that lease, enter and release in turn, more of them than slots: a
 * slot is never in two entries at once, and a table that is refused is refused
 * only while no slot is free. */
void threads_never_share_a_slot()
{
	static Table table;
	static std::array<std::atomic<unsigned>, Table::size> inside;
	std::atomic<unsigned> shared{0}, refused{0}, entered{0};
	std::vector<std::thread> threads;
	for (unsigned index = 0; index < 8; ++index)
		threads.emplace_back([&] {
			Owner owner{};
			for (unsigned round = 0; round < 20'000; ++round) {
				for (unsigned entry = 0; entry < 3; ++entry) {
					auto *slot = table.hold(owner.lease, &owner,
						&first_cpu, 0x7000'7000);
					if (slot == nullptr) {
						refused.fetch_add(1);
						break;
					}
					const auto at = static_cast<std::size_t>(
						slot - &table[0]);
					if (inside[at].fetch_add(1) != 0)
						shared.fetch_add(1);
					entered.fetch_add(1);
					inside[at].fetch_sub(1);
					(void)Table::give_back(*slot);
				}
				table.release(owner.lease);
			}
		});
	for (auto &thread : threads)
		thread.join();
	require(shared.load() == 0, "a slot was in two entries at once");
	require(entered.load() > 0);
}

} // namespace

int main()
{
	only_a_frame_in_reach_is_read();
	the_cpu_state_must_be_the_entrys();
	a_nested_entry_marks_the_nearest_frame_only();
	slots_with_the_same_frame_are_marked_together();
	a_marked_slot_is_still_the_entrys();
	an_empty_table_is_nobodys();
	a_table_keeps_the_slot_it_leased();
	an_entry_in_an_entry_of_its_table_is_not_made();
	tables_have_slots_of_their_own_until_there_are_none();
	a_slot_given_back_holds_no_frame();
	a_table_that_never_entered_releases_nothing();
	threads_never_share_a_slot();
	return 0;
}
