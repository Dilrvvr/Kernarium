// SPDX-License-Identifier: GPL-2.0-or-later
/* What a vCPU hands the x86-64 JIT before each run, driven with a stub engine:
 * the call that settles the participants a registration waited out comes
 * first, before either of the two returns that skip the hand-over, because
 * it concerns code that no address-space change describes. */
#include "cpu/x86_64/jit/fex_engine.hpp"
#include "execution_gate.hpp"
#include "require.hpp"
#include "runtime/x86_jit_sync.hpp"
#include "uml_darwin_static_mmu.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace {

using uml::cpu::x86_64::ExecutionMode;
using uml::testing::require;

/* The calls the engine receives, in order. */
struct StubEngine final {
	using Changes = uml::cpu::x86_64::jit::AddressSpaceChanges;
	using Range = uml::cpu::x86_64::jit::GuestRange;
	std::string calls;
	bool consumed{};
	std::uint64_t mapping_seen{};
	std::uint64_t code_seen{};
	std::size_t code_ranges{};
	bool all_code{};
	bool history_lost{};
	Changes changed{};

	void settle_stuck_participants(unsigned long, ExecutionMode) noexcept
	{
		calls += 's';
	}
	[[nodiscard]] bool consumed_sequences(unsigned long, ExecutionMode,
		std::uint64_t &mapping, std::uint64_t &code) const noexcept
	{
		mapping = mapping_seen;
		code = code_seen;
		return consumed;
	}
	void apply_changes(unsigned long, ExecutionMode,
		const Changes &changes, bool) noexcept
	{
		calls += 'a';
		code_ranges = changes.code_ranges.size();
		all_code = changes.all_code;
		history_lost = changes.code_history_lost;
		changed = changes;
		code_seen = changes.code_sequence;
	}
};

struct StubScope final {
	void *execution{};
	[[nodiscard]] void *context() const noexcept { return execution; }
};

darwin_uml_static_sequences sequences(std::uint64_t mapping, std::uint64_t code)
{
	darwin_uml_static_sequences result{};
	result.mapping_changes = mapping;
	result.code_changes = code;
	return result;
}

void test_the_stuck_participants_are_settled_before_every_return()
{
	const StubScope scope;
	/* The engine holds nothing for the generation yet: it is handed the
	 * sequences, and the participants come first. */
	StubEngine fresh;
	uml::runtime::sync_x86_jit_engine(fresh, scope, 1,
		ExecutionMode::long64, sequences(5, 7), true);
	require(fresh.calls == "sa",
		"a first hand-over did not settle the participants first");

	/* Nothing changed since the engine last ran: no hand-over, and the
	 * participants are still settled. */
	StubEngine current;
	current.consumed = true;
	current.mapping_seen = 5;
	current.code_seen = 7;
	uml::runtime::sync_x86_jit_engine(current, scope, 1,
		ExecutionMode::long64, sequences(5, 7), true);
	require(current.calls == "s",
		"an up-to-date engine did not settle its participants, or was handed "
		"changes");
}

void test_replay_limit_matches_the_ring()
{
	constexpr unsigned long generation = 91;
	constexpr unsigned long address = 0x10000;
	constexpr std::size_t capacity = 4096;
	const StubScope scope{darwin_uml_static_vm_execution_context_create(generation)};
	require(scope.context() != nullptr);
	require(darwin_uml_static_vm_execution_context_begin(scope.context(), address) == 0);
	const auto before = darwin_uml_static_vm_execution_context_sequences(scope.context());
	StubEngine engine;
	engine.consumed = true;
	engine.mapping_seen = before.mapping_changes;
	engine.code_seen = before.code_changes;
	const auto publish = [&] {
		require(uml::memory::execution_context_publish_code_change(
			scope.context(), address));
	};
	for (std::size_t change = 0; change < capacity; ++change)
		publish();
	const auto sync = [&] {
		uml::runtime::sync_x86_jit_engine(engine, scope, generation,
			ExecutionMode::long64,
			darwin_uml_static_vm_execution_context_sequences(scope.context()), true);
	};
	sync();
	require(engine.code_ranges == capacity && !engine.history_lost,
		"the JIT could not replay a full ring");
	/* Past the ring the engine is told so, and is given the question which
	 * of its pages changed: the published one, and not another. */
	const auto cursor = engine.code_seen;
	for (std::size_t change = 0; change <= capacity; ++change)
		publish();
	sync();
	require(engine.code_ranges == 0 && !engine.all_code &&
		engine.history_lost && engine.changed.changed_pages != nullptr,
		"the JIT was not told that the history is too short");
	const std::uint64_t pages[] = {address, address + 0x100000};
	std::uint8_t changed[2] = {};
	require(engine.changed.changed_pages(engine.changed.changed_pages_context,
		cursor, pages, 2, changed) == 1 && changed[0] == 1 && changed[1] == 0,
		"the JIT was not told which of its pages changed");
	require(darwin_uml_static_vm_execution_context_end(scope.context()) == 0);
	darwin_uml_static_vm_execution_context_destroy(scope.context());
	require(darwin_uml_static_vm_destroy(generation) == 0);
}

} // namespace

int main()
{
	test_the_stuck_participants_are_settled_before_every_return();
	test_replay_limit_matches_the_ring();
	std::puts("x86-64 JIT sync tests passed");
	return EXIT_SUCCESS;
}
