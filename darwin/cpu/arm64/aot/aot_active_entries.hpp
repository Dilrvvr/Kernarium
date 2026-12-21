// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/* The runtime's table of active entries (aot_runtime.cpp): its slots, the
 * lease of a slot by a table of the runtime that enters, and the handler's
 * choice of the slot a fault belongs to. Header-only, so that a test runs the
 * same code on tables it makes. */
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace uml::cpu::arm64::aot {

/* One slot, with the 128 bytes of a cache line of the host to itself, so that
 * carriers do not share one. `frame` is the address of the frame of the entry
 * while it runs and 0 between entries; the handler sets its low bit
 * (entrant_caught) when it redirected the unit's exit for a trap. `cpu` is the
 * CpuState the entry runs, and `owner` the table that leased the slot, 0 while
 * the slot is free. */
struct alignas(128) Entrant final {
	std::atomic<std::uintptr_t> frame{0};
	std::atomic<const void *> cpu{nullptr};
	std::atomic<std::uintptr_t> owner{0};
};
static_assert(std::atomic<const void *>::is_always_lock_free);
static_assert(std::atomic<std::uintptr_t>::is_always_lock_free);
static_assert(sizeof(Entrant) == 128);

inline constexpr std::uintptr_t entrant_caught = 1;
/* The unit's frame (the 0x110 bytes ENTER pushes, 0x120 when it counts) lies
 * below the frame of the entry's own function, this far at least and this far
 * at most: the entry's locals and the registers it saves. */
inline constexpr std::uintptr_t entry_frame_least = 0x110;
inline constexpr std::uintptr_t entry_frame_reach = 0x800;

/* The entry that a fault with the stack pointer `sp` belongs to: of the slots
 * whose frame lies above `sp` within the unit's reach, and whose CpuState is
 * the one the stack names, the one with the nearest frame (an entry made from
 * a handler on the stack of another has the outer one's frame above its
 * own). Its slot, and any other that holds the same frame, is marked caught
 * for the entry to find, and the answer is whether there was one.
 * `read_cpu()` reads the CpuState the stack names, once, and only once a slot
 * has a frame in reach: the stack is an entry's only then. */
template <class ReadCpu>
[[nodiscard]] bool mark_entry_at(Entrant *slots, std::size_t count,
	std::uintptr_t sp, ReadCpu &&read_cpu) noexcept
{
	std::uintptr_t nearest = 0;
	const void *named = nullptr;
	bool read = false;
	for (std::size_t index = 0; index < count; ++index) {
		auto &slot = slots[index];
		const auto frame =
			slot.frame.load(std::memory_order_acquire) & ~entrant_caught;
		if (frame == 0 || sp >= frame || frame - sp < entry_frame_least ||
		    frame - sp > entry_frame_reach)
			continue;
		if (!read) {
			named = read_cpu();
			read = true;
		}
		if (named != slot.cpu.load(std::memory_order_relaxed))
			continue;
		if (nearest == 0 || frame < nearest)
			nearest = frame;
	}
	if (nearest == 0)
		return false;
	for (std::size_t index = 0; index < count; ++index)
		if ((slots[index].frame.load(std::memory_order_relaxed) &
			    ~entrant_caught) == nearest)
			slots[index].frame.fetch_or(entrant_caught,
				std::memory_order_relaxed);
	return true;
}

/* What a table that enters keeps of its slot: the slot it leased (-1 before
 * it has one), and the number of slot returns it last saw when it found none
 * free. */
struct EntrantLease final {
	std::int16_t slot{-1};
	std::uint32_t refused_at{0};
};

/* The slots, 2^Bits of them. A table that enters (one CrossTable, which one
 * executor owns and one thread uses at a time, the pool that lends an executor
 * ordering the hand-over) leases a slot at its first entry and keeps it until
 * it releases it; only that thread writes the slot, with plain stores. */
template <unsigned Bits>
class EntrantTable final {
public:
	static constexpr std::size_t size = std::size_t{1} << Bits;
	static_assert(size <= 4096);

	constexpr EntrantTable() = default;

	/* The slot for an entry of the table that holds `lease` (and is `self`)
	 * that runs `cpu` in the frame `frame`, held until give_back(): null
	 * where the table has no slot free, or is in an entry already. */
	[[nodiscard]] Entrant *hold(EntrantLease &lease, const void *self,
		const void *cpu, std::uintptr_t frame) noexcept
	{
		Entrant *const slot =
			lease.slot >= 0 ? &slots_[lease.slot] : leased(lease, self);
		if (slot == nullptr || slot->frame.load(std::memory_order_relaxed) != 0)
			[[unlikely]]
			return nullptr;
		slot->cpu.store(cpu, std::memory_order_relaxed);
		slot->frame.store(frame, std::memory_order_relaxed);
		return slot;
	}

	/* The entry has returned: the slot holds no frame. Whether the handler
	 * marked the entry for a trap. */
	[[nodiscard]] static bool give_back(Entrant &slot) noexcept
	{
		const auto word = slot.frame.load(std::memory_order_relaxed);
		slot.frame.store(0, std::memory_order_relaxed);
		return (word & entrant_caught) != 0;
	}

	/* The table is gone: its slot is free for another, whatever frame a jump
	 * out of an entry left in it. */
	void release(EntrantLease &lease) noexcept
	{
		if (lease.slot < 0)
			return;
		auto &slot = slots_[lease.slot];
		slot.frame.store(0, std::memory_order_relaxed);
		slot.cpu.store(nullptr, std::memory_order_relaxed);
		slot.owner.store(0, std::memory_order_release);
		returns_.fetch_add(1, std::memory_order_release);
		lease.slot = -1;
	}

	/* The handler's: see mark_entry_at(). */
	template <class ReadCpu>
	[[nodiscard]] bool mark(std::uintptr_t sp, ReadCpu &&read_cpu) noexcept
	{
		return mark_entry_at(slots_, size, sp,
			static_cast<ReadCpu &&>(read_cpu));
	}

	[[nodiscard]] Entrant &operator[](std::size_t index) noexcept
	{
		return slots_[index];
	}

private:
	[[nodiscard]] static std::size_t home(const void *self) noexcept
	{
		return static_cast<std::size_t>(
			(reinterpret_cast<std::uintptr_t>(self) >> 4) *
				0x9e37'79b9'7f4a'7c15ULL >> (64 - Bits));
	}

	/* The table's first entry: the free slot at or after the one it hashes
	 * to, or null where none is. A table that found none asks again only
	 * once a slot has been given back. */
	[[nodiscard, gnu::noinline]] Entrant *leased(EntrantLease &lease,
		const void *self) noexcept
	{
		const auto returns = returns_.load(std::memory_order_acquire);
		if (lease.refused_at == returns)
			return nullptr;
		auto index = home(self);
		for (std::size_t probe = 0; probe < size; ++probe) {
			auto &slot = slots_[index];
			std::uintptr_t free = 0;
			if (slot.owner.load(std::memory_order_relaxed) == 0 &&
			    slot.owner.compare_exchange_strong(free,
				    reinterpret_cast<std::uintptr_t>(self),
				    std::memory_order_acquire, std::memory_order_relaxed)) {
				lease.slot = static_cast<std::int16_t>(index);
				return &slot;
			}
			index = (index + 1) % size;
		}
		lease.refused_at = returns;
		return nullptr;
	}

	Entrant slots_[size]{};
	/* How many times a slot has been given back, and one more: never 0,
	 * which is what a lease that has not looked holds. */
	std::atomic<std::uint32_t> returns_{1};
};

} // namespace uml::cpu::arm64::aot
