// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/*
 * The shadows of a measurement build's table of indirect targets
 * (v2_indirect.hpp): what other tables would have served of the probes the
 * real one missed. Compiled only with UML_JIT_MEASUREMENT.
 *
 * A shadow is fed the dispatcher's own events: every miss it trained, every
 * retirement of units and every clearing of the table. The hits need not be
 * fed. A table that maps each target to the sets the real one does (the same
 * entry, or a part of it) holds, for a target the real table still holds, that
 * target too: a target leaves the real table only when a training in its entry
 * replaces it, a retirement clears it, or the table is cleared, and each of
 * those leaves a shadow of such a table in the same way (a training that does
 * not replace the entry's target in the real table cannot be a hit's, since the
 * hit's target is the one in the entry). So the real table's hits and the
 * shadow's agree where the real one hits, and the shadow serves, of the real
 * one's misses, the ones it still holds. The replica of the real table that
 * the shadow keeps is compared with it at each miss, which is what would show
 * an event that the shadow missed.
 */

#if UML_JIT_MEASUREMENT

#include "cpu/arm64/jit/v2/v2_abi.hpp"
#include "cpu/arm64/jit/v2/v2_patch_table.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <unordered_map>

namespace uml::cpu::arm64::jit::v2 {

class ProbeShadow final {
public:
	/* What each shadow held of the missed target before the training. */
	struct Verdict final {
		/* Two ways per set (the sets of the real table), a way chosen empty
		 * first and in turn after it. */
		bool two_way{};
		/* One way, twice the entries. */
		bool wide{};
		/* A table that forgets only what a retirement or a clearing makes it
		 * forget (no capacity). */
		bool any{};
		/* The replica of the real table did not hold what the real one did. */
		bool desync{};
		/* The owner of the entry the real table's training replaced. */
		UnitId prior_owner{};
	};

	/* A trained miss of `target` under `tag_bits`, owned by `owner`, which found
	 * `real_key_before` in the real table's entry; trains every shadow. A new
	 * key allocates in the unbounded one: a failure is the caller's to catch,
	 * where the engine's own error boundary is. */
	[[nodiscard]] Verdict miss(std::uint64_t target, std::uint64_t tag_bits,
				   UnitId owner, std::uint64_t real_key_before)
	{
		const auto key = target | tag_bits;
		const auto set = indirect_index_of(target);
		Verdict verdict;
		verdict.desync = replica_[set].key != real_key_before;
		verdict.prior_owner = replica_[set].owner;
		verdict.any = every_.find(key) != every_.end();
		verdict.wide = wide_[wide_index(target)].key == key;
		auto *ways = &two_[2U * set];
		const auto held = ways[0].key == key ? 0 : ways[1].key == key ? 1 : -1;
		verdict.two_way = held >= 0;

		replica_[set] = {key, owner};
		every_[key] = owner;
		wide_[wide_index(target)] = {key, owner};
		if (held >= 0) {
			ways[held].owner = owner;
		} else {
			unsigned way;
			if (ways[0].key == 0)
				way = 0;
			else if (ways[1].key == 0)
				way = 1;
			else {
				way = toggle_[set];
				toggle_[set] = static_cast<std::uint8_t>(way ^ 1U);
			}
			ways[way] = {key, owner};
		}
		return verdict;
	}

	/* Forgets what units `dead` names (a retirement). */
	template <typename Dead>
	void retire(Dead &&dead) noexcept
	{
		const auto sweep = [&](Entry &entry) noexcept {
			if (entry.key != 0 && dead(entry.owner))
				entry = {};
		};
		for (auto &entry : replica_)
			sweep(entry);
		for (auto &entry : wide_)
			sweep(entry);
		for (auto &entry : two_)
			sweep(entry);
		for (auto item = every_.begin(); item != every_.end();) {
			if (dead(item->second))
				item = every_.erase(item);
			else
				++item;
		}
	}

	/* Forgets everything (the table was cleared). The dispatcher runs on a
	 * small stack: no table is assigned from a temporary. */
	void clear() noexcept
	{
		replica_.fill({});
		wide_.fill({});
		two_.fill({});
		toggle_.fill(0);
		every_.clear();
	}

private:
	struct Entry final {
		std::uint64_t key{};
		UnitId owner{};
	};

	[[nodiscard]] static constexpr std::size_t wide_index(
		std::uint64_t target) noexcept
	{
		return static_cast<std::size_t>(
			((target ^ (target >> indirect_fold_shift)) >> indirect_index_shift) &
			(2U * indirect_entry_count - 1U));
	}

	std::array<Entry, indirect_entry_count> replica_{};
	std::array<Entry, 2U * indirect_entry_count> wide_{};
	std::array<Entry, 2U * indirect_entry_count> two_{};
	std::array<std::uint8_t, indirect_entry_count> toggle_{};
	std::unordered_map<std::uint64_t, UnitId> every_;
};

} // namespace uml::cpu::arm64::jit::v2

#endif
