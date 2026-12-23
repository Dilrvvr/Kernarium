// SPDX-License-Identifier: GPL-2.0-or-later
/* How the x86-64 JIT meets x86's protocol for code that another processor
 * changes: the writer stores the code and then a flag, and a processor that
 * saw the flag and then executes a serializing instruction runs the new
 * code. The runtime hands an engine the address space's code changes only
 * between runs, so
 *
 * - a store into code that a translation holds publishes the change only
 *   once the store has landed: another vCPU that took the publication and
 *   translated the code again in between would keep the old bytes with
 *   nothing left to tell it. The address space here records the bytes of
 *   the function at every publication, for a plain store, a locked one and
 *   a repeated one;
 * - CPUID and IRET, the serializing instructions user code has, end the
 *   run. Here the load of a flag stands for another vCPU, which rewrites the
 *   function and leaves its change for the next run's hand-over;
 * - a vCPU that stays inside the engine for longer than a registration waits
 *   may still land a store that publishes nothing. The decoder declines the
 *   page until the same-location writer has left;
 * - a space further behind than the code history names ranges drops the code
 *   of the pages it is told may have changed and keeps the rest, or drops
 *   everything where that cannot be told or is cheaper. No way into dropped
 *   code is left: a translation that began on a page that was kept, a branch
 *   linked into it, the thread's lookup cache and the return prediction of
 *   an earlier dispatch.
 *
 * Each case calls a function "mov $1, %eax; ret" so the engine translates
 * it, changes it to return 2, calls it again and makes a system call, at
 * which EAX must be 2. */
#include "cpu/execution_types.hpp"
#include "cpu/x86_64/code_page_registry.hpp"
#include "cpu/x86_64/cpu_state.hpp"
#include "cpu/x86_64/cpuid.hpp"
#include "cpu/x86_64/jit/fex_engine.hpp"
#include "cpu/x86_64/segments.hpp"
#include "memory/guest_address_space.hpp"
#include "platform/apple/host_features.hpp"
#include "platform/x86_jit_figures.hpp"

#include "jit_flat_memory.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <chrono>
#include <initializer_list>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace {

namespace x86_64 = uml::cpu::x86_64;
using uml::memory::MemoryAccess;

constexpr std::uint64_t page_size = 4096;
constexpr std::uint64_t code_page = 0x1'0000;
/* The function, "mov $1, %eax; ret", alone on an executable page that the
 * program also writes. */
constexpr std::uint64_t function_page = 0x1'1000;
/* A second function, "mov $1, %edx; ret", on a page of its own. */
constexpr std::uint64_t second_page = 0x1'2000;
/* The flag another vCPU's change stands behind. */
constexpr std::uint64_t flag_page = 0x2'0000;
constexpr std::uint64_t stack_page = 0x3'0000;

class Memory final : public uml::memory::GuestAddressSpace {
public:
	explicit Memory(std::initializer_list<std::uint8_t> program)
	{
		std::size_t offset = 0;
		for (const auto byte : program)
			code_[offset++] = std::byte{byte};
		const std::uint8_t function[] = {0xb8, 0x01, 0x00, 0x00, 0x00, 0xc3};
		std::memcpy(function_, function, sizeof(function));
		const std::uint8_t second[] = {0xba, 0x01, 0x00, 0x00, 0x00, 0xc3};
		std::memcpy(second_, second, sizeof(second));
	}

	/* The first access to the flag page rewrites the function, as another
	 * vCPU would, and leaves the change for the next hand-over. */
	bool change_at_flag{};
	bool change_pending{};
	/* Each publication of a change to the function's page, and whether the
	 * function already returned 2 when it was made. */
	unsigned publications{};
	unsigned early_publications{};
	/* How often the engine asked for the function's bytes to translate
	 * them. */
	unsigned function_fetches{};

	[[nodiscard]] bool read(std::uint64_t address,
		std::span<std::byte> destination) override
	{
		auto *source = locate(address, destination.size(), MemoryAccess::read);
		if (source == nullptr)
			return false;
		std::memcpy(destination.data(), source, destination.size());
		return true;
	}

	[[nodiscard]] bool write(std::uint64_t address,
		std::span<const std::byte> source) override
	{
		auto *target = locate(address, source.size(), MemoryAccess::write);
		if (target == nullptr)
			return false;
		std::memcpy(target, source.data(), source.size());
		return true;
	}

	[[nodiscard]] bool validate_access(std::uint64_t address, std::size_t size,
		MemoryAccess access) override
	{
		return locate(address, size, access) != nullptr;
	}

	[[nodiscard]] std::byte *atomic_pointer(std::uint64_t address,
		std::size_t size, MemoryAccess access) override
	{
		auto *pointer = locate(address, size, access);
		if (pointer != nullptr && access == MemoryAccess::execute &&
			(address & ~(page_size - 1)) == function_page)
			++function_fetches;
		if (pointer != nullptr && change_at_flag && !change_pending &&
			(address & ~(page_size - 1)) == flag_page) {
			function_[1] = std::byte{2};
			change_at_flag = false;
			change_pending = true;
		}
		return pointer;
	}

	/* The functions' bytes, for a store that lands without any publication. */
	[[nodiscard]] std::byte *function_bytes() noexcept { return function_; }
	[[nodiscard]] std::byte *second_bytes() noexcept { return second_; }

	/* The same at any address of the program's and the functions' pages. */
	void put(std::uint64_t address, std::initializer_list<std::uint8_t> bytes)
	{
		for (const auto byte : bytes)
			*locate(address++, 1, MemoryAccess::read) = std::byte{byte};
	}

	[[nodiscard]] bool is_executable(std::uint64_t address) noexcept override
	{
		const auto page = address & ~(page_size - 1);
		return page == code_page || page == function_page ||
			page == second_page;
	}

	void invalidate_code(std::uint64_t address) override
	{
		if ((address & ~(page_size - 1)) != function_page)
			return;
		++publications;
		if (function_[1] != std::byte{2})
			++early_publications;
	}

private:
	[[nodiscard]] std::byte *locate(std::uint64_t address, std::size_t size,
		MemoryAccess access) noexcept
	{
		const auto page = address & ~(page_size - 1);
		const auto offset = address - page;
		if (size > page_size - offset)
			return nullptr;
		switch (page) {
		case code_page:
			return access == MemoryAccess::write ? nullptr : code_ + offset;
		case function_page:
			return function_ + offset;
		case second_page:
			return second_ + offset;
		case flag_page:
			return access == MemoryAccess::execute ? nullptr : flag_ + offset;
		case stack_page:
			return access == MemoryAccess::execute ? nullptr : stack_ + offset;
		default:
			return nullptr;
		}
	}

	alignas(page_size) std::byte code_[page_size]{};
	alignas(page_size) std::byte function_[page_size]{};
	alignas(page_size) std::byte second_[page_size]{};
	alignas(page_size) std::byte flag_[page_size]{};
	alignas(page_size) std::byte stack_[page_size]{};
};

int failures;

void expect(bool condition, std::string_view test, const char *what)
{
	if (condition)
		return;
	std::printf("FAIL %.*s: %s\n", static_cast<int>(test.size()), test.data(), what);
	++failures;
}

/* Runs the program from its first byte to its system call as the runtime
 * does: before each run the engine is handed the changes made since the
 * last, here the function's page once the flag has been read. Returns EAX at
 * the system call, and in `runs` how many runs that took. */
std::uint64_t run_to_system_call(Memory &memory, unsigned long generation,
	unsigned &runs, bool &finished, x86_64::CpuState *at_end = nullptr,
	std::size_t budget = 1000)
{
	x86_64::jit::FexEngine engine{uml::platform::apple::probed_host_capabilities()};
	const x86_64::jit::GuestRange function{function_page, page_size};
	std::uint64_t sequence = 1;
	engine.apply_changes(generation, x86_64::ExecutionMode::long64,
		{.mapping_sequence = 1, .code_sequence = sequence}, false);
	x86_64::CpuState cpu{};
	cpu.segment_selectors = {0, 0x33, 0x2b, 0, 0, 0};
	(void)x86_64::enter_segments(cpu);
	cpu.rip = code_page;
	cpu.rflags = 0x202;
	cpu.gpr(x86_64::Register::rsp) = stack_page + page_size;
	uml::cpu::InterruptToken interrupt{};
	finished = false;
	for (runs = 1; runs <= 16; ++runs) {
		if (memory.change_pending) {
			memory.change_pending = false;
			engine.apply_changes(generation, x86_64::ExecutionMode::long64,
				{.mapping_sequence = 1, .code_sequence = ++sequence,
					.code_ranges = {&function, 1}},
				false);
		}
		const auto result = engine.run(cpu, memory, {
			.generation = generation,
			.instruction_budget = budget,
			.execution_context = nullptr,
			.interrupt = &interrupt,
			.orders_stores = false,
		});
		if (result.execution.reason == uml::cpu::ExitReason::system_call) {
			finished = true;
			break;
		}
		if (result.execution.reason != uml::cpu::ExitReason::instruction_budget)
			break;
	}
	if (at_end != nullptr)
		*at_end = cpu;
	return cpu.gpr(x86_64::Register::rax);
}

/* A serializing instruction between the flag and the second call. */
void test_serializing(std::string_view name, unsigned long generation,
	std::initializer_list<std::uint8_t> program, x86_64::CpuState *at_end = nullptr)
{
	Memory memory{program};
	memory.change_at_flag = true;
	unsigned runs = 0;
	bool finished = false;
	const auto eax = run_to_system_call(memory, generation, runs, finished, at_end);
	expect(finished, name, "the program did not reach its system call");
	expect(!memory.change_at_flag, name, "the program did not read the flag");
	expect(eax == 2, name, "the call after the serializing instruction ran the old code");
	std::printf("%s %.*s: eax=%llu runs=%u\n", eax == 2 ? "ok" : "FAIL",
		static_cast<int>(name.size()), name.data(),
		static_cast<unsigned long long>(eax), runs);
}

/* The program's own store into the function. */
void test_store(std::string_view name, unsigned long generation,
	std::initializer_list<std::uint8_t> program)
{
	Memory memory{program};
	unsigned runs = 0;
	bool finished = false;
	const auto eax = run_to_system_call(memory, generation, runs, finished);
	expect(finished, name, "the program did not reach its system call");
	expect(memory.publications != 0, name, "the store published no change");
	expect(memory.early_publications == 0, name,
		"a change was published before its store landed");
	expect(eax == 2, name, "the call after the store ran the old code");
	std::printf("%s %.*s: eax=%llu publications=%u early=%u\n",
		memory.early_publications == 0 && eax == 2 ? "ok" : "FAIL",
		static_cast<int>(name.size()), name.data(),
		static_cast<unsigned long long>(eax), memory.publications,
		memory.early_publications);
}

/* A store into the code of the unit that makes it: the instructions after it
 * have to run the new bytes. The function is a unit of its own, and the call
 * into it has stored the return address on a page not touched before, so the
 * last way into the host was the caller's: the store has to name its own unit
 * there. */
void test_own_store(std::string_view name, unsigned long generation,
	std::initializer_list<std::uint8_t> function, std::size_t budget = 1000)
{
	/* mov $0x11000, %esi; call *%rsi; syscall */
	Memory memory{{0xbe, 0x00, 0x10, 0x01, 0x00, 0xff, 0xd6, 0x0f, 0x05}};
	memory.put(function_page, function);
	unsigned runs = 0;
	bool finished = false;
	x86_64::CpuState at_end{};
	(void)run_to_system_call(memory, generation, runs, finished, &at_end, budget);
	const auto edx = at_end.gpr(x86_64::Register::rdx);
	expect(finished, name, "the program did not reach its system call");
	expect(edx == 2, name, "the instruction after the store ran the old bytes");
	std::printf("%s %.*s: edx=%llu runs=%u\n", edx == 2 ? "ok" : "FAIL",
		static_cast<int>(name.size()), name.data(),
		static_cast<unsigned long long>(edx), runs);
}

/* An unsettled same-location writer may still land a store without
 * publishing. Retry the fetch after its epoch moves and read the new bytes. */
void test_stuck_participant(unsigned long generation)
{
	using namespace std::chrono_literals;
	constexpr std::string_view name = "stuck";
	Memory memory{{0xbe, 0x00, 0x10, 0x01, 0x00, 0xff, 0xd6, 0x0f, 0x05}};
	const auto registry = x86_64::CodePageRegistry::acquire(
		generation, {.slice = 10ms, .slices = 3});
	x86_64::CodePageRegistry::Participant stuck;
	registry->join(stuck);
	stuck.engine_epoch.store(1, std::memory_order_release);

	x86_64::jit::FexEngine engine{uml::platform::apple::probed_host_capabilities()};
	engine.apply_changes(generation, x86_64::ExecutionMode::long64,
		{.mapping_sequence = 1, .code_sequence = 1}, false);
	x86_64::CpuState cpu{};
	cpu.segment_selectors = {0, 0x33, 0x2b, 0, 0, 0};
	(void)x86_64::enter_segments(cpu);
	cpu.rip = code_page;
	cpu.rflags = 0x202;
	cpu.gpr(x86_64::Register::rsp) = stack_page + page_size;
	uml::cpu::InterruptToken interrupt{};
	const auto run = [&] {
		return engine.run(cpu, memory, {
			.generation = generation,
			.instruction_budget = 1000,
			.execution_context = nullptr,
			.interrupt = &interrupt,
			.orders_stores = false,
		}).execution;
	};
	constexpr auto attempts = x86_64::jit::FexEngine::registration_failure_limit + 1;
	bool all_retryable = true;
	for (std::uint64_t attempt = 0; attempt < attempts; ++attempt) {
		const auto refused = run();
		all_retryable &= refused.reason == uml::cpu::ExitReason::memory_fault &&
			refused.retired_instructions == 0 && cpu.rip == code_page;
	}
	expect(all_retryable, name, "fetches stopped being retryable with the writer still inside");
	expect(engine.diagnostics().registration_failures == 0, name,
		"waiting for the writer counted as a registration failure");
	memory.function_bytes()[1] = std::byte{2};
	stuck.engine_epoch.store(2, std::memory_order_release);
	const auto finished = run();
	registry->leave(stuck);
	expect(registry->leaves_inside_engine() == 0, name,
		"a participant left the registry inside the engine");
	expect(finished.reason == uml::cpu::ExitReason::system_call, name,
		"the retried fetch did not reach its system call");
	const auto eax = cpu.gpr(x86_64::Register::rax);
	expect(eax == 2, name,
		"the retried fetch ran the old code after the late store");
	if (all_retryable && finished.reason == uml::cpu::ExitReason::system_call && eax == 2)
		std::printf("ok stuck: %llu retryable fetches, eax=%llu after the writer left the engine\n",
			static_cast<unsigned long long>(attempts), eax);
}

/* What the history says of the pages an engine holds when it can no longer
 * name ranges: the pages in `marked` may have changed, and `cannot` says it
 * cannot tell at all. */
struct Marked final {
	std::vector<std::uint64_t> marked;
	bool cannot{};
	/* The change the question was asked after. */
	std::uint64_t after{};

	static int ask(void *context, std::uint64_t after,
		const std::uint64_t *pages, std::size_t count, std::uint8_t *changed)
	{
		auto &self = *static_cast<Marked *>(context);
		self.after = after;
		if (self.cannot)
			return -1;
		int set = 0;
		for (std::size_t index = 0; index < count; ++index) {
			changed[index] = std::find(self.marked.begin(), self.marked.end(),
				pages[index]) != self.marked.end();
			set += changed[index];
		}
		return set;
	}
};

/* A space told only that its history is too short runs the new code of a page
 * the history marks, and keeps the translations of the others: a page changed
 * here without any publication still runs as it was translated. Everything
 * goes when the history cannot tell, when most held pages are marked and when
 * a range names the whole space, and each is counted as what it was. */
void test_history_too_short(unsigned long generation)
{
	constexpr std::string_view name = "history";
	const auto failed_before = failures;
	/* mov $0x11000, %esi; call *%rsi; mov $0x12000, %edi; call *%rdi;
	 * syscall */
	Memory memory{{0xbe, 0x00, 0x10, 0x01, 0x00, 0xff, 0xd6, 0xbf, 0x00, 0x20,
		0x01, 0x00, 0xff, 0xd7, 0x0f, 0x05}};
	x86_64::jit::FexEngine engine{uml::platform::apple::probed_host_capabilities()};
	std::uint64_t sequence = 1;
	engine.apply_changes(generation, x86_64::ExecutionMode::long64,
		{.mapping_sequence = 1, .code_sequence = sequence}, false);
	const auto run = [&](std::uint64_t eax, std::uint64_t edx, const char *what) {
		x86_64::CpuState cpu{};
		cpu.segment_selectors = {0, 0x33, 0x2b, 0, 0, 0};
		(void)x86_64::enter_segments(cpu);
		cpu.rip = code_page;
		cpu.rflags = 0x202;
		cpu.gpr(x86_64::Register::rsp) = stack_page + page_size;
		uml::cpu::InterruptToken interrupt{};
		auto reason = uml::cpu::ExitReason::instruction_budget;
		for (int runs = 0; runs < 16 &&
		     reason == uml::cpu::ExitReason::instruction_budget; ++runs)
			reason = engine.run(cpu, memory, {
				.generation = generation,
				.instruction_budget = 1000,
				.execution_context = nullptr,
				.interrupt = &interrupt,
				.orders_stores = false,
			}).execution.reason;
		expect(reason == uml::cpu::ExitReason::system_call &&
			cpu.gpr(x86_64::Register::rax) == eax &&
			cpu.gpr(x86_64::Register::rdx) == edx, name, what);
	};
	const auto behind = [&](Marked &marked) {
		const auto seen = sequence;
		engine.apply_changes(generation, x86_64::ExecutionMode::long64,
			{.mapping_sequence = 1, .code_sequence = sequence += 9000,
				.code_history_lost = true, .changed_pages = &Marked::ask,
				.changed_pages_context = &marked},
			false);
		expect(marked.after == seen, name,
			"the pages were not asked about since what the space had seen");
	};
	run(1, 1, "the first run did not call both functions");

	/* One of three held pages is marked. The other function changes too,
	 * with nothing marking it: its kept translation returns what it did. */
	memory.function_bytes()[1] = std::byte{2};
	memory.second_bytes()[1] = std::byte{2};
	Marked one{{function_page}};
	const auto kept_before = uml::platform::x86JitReading().figures.kept;
	behind(one);
	run(2, 1, "a marked page ran old code, or an unmarked one was translated again");
	auto counted = engine.diagnostics();
	expect(uml::platform::x86JitReading().figures.kept - kept_before == 2, name,
		"the session record's count of kept pages did not follow");
	expect(counted.selective_drops == 1 &&
		counted.selective_pages_dropped == 1 &&
		counted.selective_pages_kept == 2 &&
		counted.whole_drops_unknown == 0 && counted.whole_drops_broad == 0 &&
		counted.whole_drops_named == 0,
		name, "a selective drop was not counted as one");

	Marked cannot{{}, true};
	behind(cannot);
	run(2, 2, "code survived a history that cannot tell the pages apart");
	expect(engine.diagnostics().whole_drops_unknown == 1, name,
		"a whole drop for an unknown history was not counted");

	memory.second_bytes()[1] = std::byte{3};
	Marked most{{code_page, function_page}};
	behind(most);
	run(2, 3, "code survived a drop of most of the space");
	expect(engine.diagnostics().whole_drops_broad == 1, name,
		"a whole drop for breadth was not counted");

	const x86_64::jit::GuestRange whole{0, 0};
	memory.second_bytes()[1] = std::byte{4};
	engine.apply_changes(generation, x86_64::ExecutionMode::long64,
		{.mapping_sequence = 1, .code_sequence = ++sequence,
			.code_ranges = {&whole, 1}},
		false);
	run(2, 4, "code survived a change of the whole address space");
	counted = engine.diagnostics();
	expect(counted.whole_drops_named == 1 && counted.selective_drops == 1, name,
		"a whole drop for a range naming everything was not counted");
	if (failures == failed_before)
		std::printf("ok history: %llu pages dropped and %llu kept where the history was too short\n",
			static_cast<unsigned long long>(counted.selective_pages_dropped),
			static_cast<unsigned long long>(counted.selective_pages_kept));
}

/* Past its limit a drop takes everything, however small a part of the held
 * pages is marked. */
void test_drop_page_limit(unsigned long generation)
{
	constexpr std::string_view name = "history-limit";
	constexpr auto limit = x86_64::jit::FexEngine::selective_page_limit;
	constexpr std::size_t pages = 2 * limit + 8;
	constexpr std::uint64_t base = 0x100'0000;
	const auto failed_before = failures;
	/* One block a page, "jmp" to the next, and a system call after all. */
	uml::testing::FlatMemory memory;
	std::byte *const code = memory.add_region(base, pages * page_size, true);
	const std::uint8_t jump[] = {0xe9, 0xfb, 0x0f, 0x00, 0x00};
	for (std::size_t page = 0; page + 1 < pages; ++page)
		std::memcpy(code + page * page_size, jump, sizeof(jump));
	const std::uint8_t end[] = {0x0f, 0x05};
	std::memcpy(code + (pages - 1) * page_size, end, sizeof(end));
	x86_64::jit::FexEngine engine{uml::platform::apple::probed_host_capabilities()};
	std::uint64_t sequence = 1;
	engine.apply_changes(generation, x86_64::ExecutionMode::long64,
		{.mapping_sequence = 1, .code_sequence = sequence}, false);
	/* Translates the chain, which holds every page again after a drop. */
	const auto run = [&] {
		x86_64::CpuState cpu{};
		cpu.rip = base;
		cpu.rflags = 0x202;
		uml::cpu::InterruptToken interrupt{};
		auto reason = uml::cpu::ExitReason::instruction_budget;
		for (int runs = 0; runs < 16 &&
		     reason == uml::cpu::ExitReason::instruction_budget; ++runs)
			reason = engine.run(cpu, memory, {
				.generation = generation,
				.instruction_budget = 3 * pages,
				.execution_context = nullptr,
				.interrupt = &interrupt,
				.orders_stores = false,
			}).execution.reason;
		expect(reason == uml::cpu::ExitReason::system_call, name,
			"the chain of pages did not end");
	};
	const auto mark = [&](std::size_t count) {
		Marked marked;
		for (std::size_t page = 0; page != count; ++page)
			marked.marked.push_back(base + page * page_size);
		engine.apply_changes(generation, x86_64::ExecutionMode::long64,
			{.mapping_sequence = 1, .code_sequence = sequence += 9000,
				.code_history_lost = true, .changed_pages = &Marked::ask,
				.changed_pages_context = &marked},
			false);
	};
	run();
	mark(limit);
	auto counted = engine.diagnostics();
	expect(counted.selective_drops == 1 && counted.selective_pages_dropped == limit &&
		counted.whole_drops_broad == 0, name, "the limit's pages were not dropped singly");
	run();
	mark(limit + 1);
	counted = engine.diagnostics();
	expect(counted.selective_drops == 1 && counted.whole_drops_broad == 1, name,
		"more pages than the limit did not take everything");
	if (failures == failed_before)
		std::printf("ok history-limit: %zu of %zu pages singly, one more takes all\n",
			limit, pages);
}

/* One vCPU running a program from the code page's first byte to its system
 * call, as often as asked, with the pages it holds code for dropped one by
 * one as a history that is too short has it. */
class Machine final {
public:
	Machine(Memory &memory, unsigned long generation)
		: memory_{memory}, generation_{generation}
	{
		engine_.apply_changes(generation_, x86_64::ExecutionMode::long64,
			{.mapping_sequence = 1, .code_sequence = sequence_}, false);
		restart();
	}

	void restart() noexcept
	{
		cpu = {};
		cpu.segment_selectors = {0, 0x33, 0x2b, 0, 0, 0};
		(void)x86_64::enter_segments(cpu);
		cpu.rip = code_page;
		cpu.rflags = 0x202;
		cpu.gpr(x86_64::Register::rsp) = stack_page + page_size;
	}

	[[nodiscard]] uml::cpu::ExitReason dispatch()
	{
		uml::cpu::InterruptToken interrupt{};
		return engine_.run(cpu, memory_, {
			.generation = generation_,
			.instruction_budget = 1000,
			.execution_context = nullptr,
			.interrupt = &interrupt,
			.orders_stores = false,
		}).execution.reason;
	}

	[[nodiscard]] bool finish()
	{
		auto reason = uml::cpu::ExitReason::instruction_budget;
		for (int runs = 0; runs < 16 &&
		     reason == uml::cpu::ExitReason::instruction_budget; ++runs)
			reason = dispatch();
		return reason == uml::cpu::ExitReason::system_call;
	}

	[[nodiscard]] bool run()
	{
		restart();
		return finish();
	}

	/* Tells the engine that `page` alone changed, of the pages it holds. */
	void changed(std::uint64_t page)
	{
		Marked marked{{page}};
		engine_.apply_changes(generation_, x86_64::ExecutionMode::long64,
			{.mapping_sequence = 1, .code_sequence = sequence_ += 9000,
				.code_history_lost = true, .changed_pages = &Marked::ask,
				.changed_pages_context = &marked},
			false);
	}

	[[nodiscard]] std::uint64_t eax() noexcept
	{
		return cpu.gpr(x86_64::Register::rax);
	}

	[[nodiscard]] std::uint64_t selective_drops() const noexcept
	{
		return engine_.diagnostics().selective_drops;
	}

	x86_64::CpuState cpu{};

private:
	Memory &memory_;
	unsigned long generation_;
	std::uint64_t sequence_{1};
	x86_64::jit::FexEngine engine_{uml::platform::apple::probed_host_capabilities()};
};

/* The program runs once, the code at `address` changes, the engine is told
 * that the page holding it did, and the program runs again. */
void rerun_after_change(std::string_view name, Memory &memory,
	unsigned long generation, std::uint64_t address)
{
	const auto failed_before = failures;
	Machine machine{memory, generation};
	/* Twice, so that every link the program makes is made. */
	expect(machine.run() && machine.eax() == 1, name,
		"the first run did not return the old code's value");
	expect(machine.run() && machine.eax() == 1, name,
		"the second run did not return the old code's value");
	memory.put(address, {2});
	machine.changed(address & ~(page_size - 1));
	expect(machine.run(), name, "the program did not reach its system call");
	expect(machine.eax() == 2, name, "dropped code ran");
	expect(machine.selective_drops() == 1, name,
		"the pages that did not change were dropped as well");
	if (failures == failed_before)
		std::printf("ok %.*s\n", static_cast<int>(name.size()), name.data());
}

/* A translation decoded from two pages goes when the second alone changes. */
void test_drop_of_a_block_on_two_pages(unsigned long generation)
{
	/* mov $0x11ffc, %esi; call *%rsi; syscall */
	Memory memory{{0xbe, 0xfc, 0x1f, 0x01, 0x00, 0xff, 0xd6, 0x0f, 0x05}};
	/* Four nops to the end of the page, and mov $1, %eax; ret after it. */
	memory.put(function_page + page_size - 4, {0x90, 0x90, 0x90, 0x90});
	memory.put(second_page, {0xb8, 0x01, 0x00, 0x00, 0x00, 0xc3});
	rerun_after_change("drop-two-pages", memory, generation, second_page + 1);
}

/* A kept translation that branches straight into a dropped one no longer
 * does. */
void test_drop_of_a_linked_target(unsigned long generation)
{
	/* mov $0x11000, %esi; call *%rsi; syscall */
	Memory memory{{0xbe, 0x00, 0x10, 0x01, 0x00, 0xff, 0xd6, 0x0f, 0x05}};
	/* call 0x12000; ret */
	memory.put(function_page, {0xe8, 0xfb, 0x0f, 0x00, 0x00, 0xc3});
	memory.put(second_page, {0xb8, 0x01, 0x00, 0x00, 0x00, 0xc3});
	rerun_after_change("drop-linked-target", memory, generation, second_page + 1);
}

/* An indirect branch finds its target in the thread's own lookup cache, which
 * a dropped translation leaves. The target's place in that cache, its address
 * modulo the number of entries, is not the program's own, which would evict
 * it at every run. */
void test_drop_of_a_looked_up_target(unsigned long generation)
{
	/* mov $0x12040, %esi; call *%rsi; syscall */
	Memory memory{{0xbe, 0x40, 0x20, 0x01, 0x00, 0xff, 0xd6, 0x0f, 0x05}};
	memory.put(second_page + 0x40, {0xb8, 0x01, 0x00, 0x00, 0x00, 0xc3});
	rerun_after_change("drop-looked-up-target", memory, generation,
		second_page + 0x41);
}

/* A return predicted from a call made in an earlier dispatch does not reach
 * the translation dropped in between. CPUID ends a dispatch. The first
 * function's return takes the second dispatch's prediction stack above where
 * it started, so that the second call is made in the slot the third dispatch
 * pops first; the code it returns to changes before that dispatch. */
void test_drop_of_a_return_target(unsigned long generation)
{
	constexpr std::string_view name = "drop-return-target";
	const auto failed_before = failures;
	/* mov $0x11000, %esi; mov $0x12000, %edi; call *%rsi; call *%rdi;
	 * mov $1, %edx; syscall */
	Memory memory{{0xbe, 0x00, 0x10, 0x01, 0x00, 0xbf, 0x00, 0x20, 0x01,
		0x00, 0xff, 0xd6, 0xff, 0xd7, 0xba, 0x01, 0x00, 0x00, 0x00, 0x0f,
		0x05}};
	/* cpuid; ret, twice. */
	for (const auto function : {function_page, second_page})
		memory.put(function, {0x0f, 0xa2, 0xc3});
	Machine machine{memory, generation};
	const auto edx = [&] {
		return machine.cpu.gpr(x86_64::Register::rdx);
	};
	expect(machine.run() && edx() == 1, name,
		"the first run did not return the old code's value");
	machine.restart();
	const auto within = [&](std::uint64_t page) {
		return machine.dispatch() == uml::cpu::ExitReason::instruction_budget &&
			(machine.cpu.rip & ~(page_size - 1)) == page;
	};
	expect(within(function_page), name,
		"the first dispatch did not end in the first function");
	expect(within(second_page), name,
		"the second dispatch did not end in the second function");
	memory.put(code_page + 15, {2});
	machine.changed(code_page);
	expect(machine.finish(), name, "the program did not reach its system call");
	expect(edx() == 2, name, "dropped code ran");
	expect(machine.selective_drops() == 1, name,
		"the pages that did not change were dropped as well");
	if (failures == failed_before)
		std::printf("ok %.*s\n", static_cast<int>(name.size()), name.data());
}

} // namespace

int main()
{
	if (!x86_64::jit::fex_engine_available(
		uml::platform::apple::probed_host_capabilities())) {
		std::puts("SKIP the x86-64 JIT cannot run on this host");
		return 0;
	}
	/* mov $0x11000, %esi; call *%rsi; movb $2, 1(%rsi); call *%rsi;
	 * syscall */
	test_store("store", 1, {0xbe, 0x00, 0x10, 0x01, 0x00, 0xff, 0xd6, 0xc6,
		0x46, 0x01, 0x02, 0xff, 0xd6, 0x0f, 0x05});
	/* The same with movl $2, 1(%rsi), four bytes across the immediate. */
	test_store("store-4", 2, {0xbe, 0x00, 0x10, 0x01, 0x00, 0xff, 0xd6, 0xc7,
		0x46, 0x01, 0x02, 0x00, 0x00, 0x00, 0xff, 0xd6, 0x0f, 0x05});
	/* The same with lock xorb $3, 1(%rsi). */
	test_store("locked", 3, {0xbe, 0x00, 0x10, 0x01, 0x00, 0xff, 0xd6, 0xf0,
		0x80, 0x76, 0x01, 0x03, 0xff, 0xd6, 0x0f, 0x05});
	/* The same with lea 1(%rsi), %rdi; mov $2, %eax; mov $1, %ecx; cld;
	 * rep stosb. */
	test_store("rep-stosb", 4, {0xbe, 0x00, 0x10, 0x01, 0x00, 0xff, 0xd6, 0x48,
		0x8d, 0x7e, 0x01, 0xb8, 0x02, 0x00, 0x00, 0x00, 0xb9, 0x01, 0x00, 0x00,
		0x00, 0xfc, 0xf3, 0xaa, 0xff, 0xd6, 0x0f, 0x05});
	/* movb $2, 1f+1(%rip); 1: mov $1, %edx; ret */
	test_own_store("own-store", 8, {0xc6, 0x05, 0x01, 0x00, 0x00, 0x00, 0x02,
		0xba, 0x01, 0x00, 0x00, 0x00, 0xc3});
	/* The first with the three instructions of the unit as the whole
	 * budget: the unit that found its own store has spent it, and the
	 * retry gets its instruction back. */
	test_own_store("own-store-budget", 11, {0xc6, 0x05, 0x01, 0x00, 0x00,
		0x00, 0x02, 0xba, 0x01, 0x00, 0x00, 0x00, 0xc3}, 3);
	/* The same with lock xorb $3. */
	test_own_store("own-locked", 9, {0xf0, 0x80, 0x35, 0x01, 0x00, 0x00, 0x00,
		0x03, 0xba, 0x01, 0x00, 0x00, 0x00, 0xc3});
	/* lea 1f+1(%rip), %rdi; mov $2, %al; mov $1, %ecx; cld; rep stosb;
	 * 1: mov $1, %edx; ret */
	test_own_store("own-rep-stosb", 10, {0x48, 0x8d, 0x3d, 0x0b, 0x00, 0x00,
		0x00, 0xb0, 0x02, 0xb9, 0x01, 0x00, 0x00, 0x00, 0xfc, 0xf3, 0xaa,
		0xba, 0x01, 0x00, 0x00, 0x00, 0xc3});
	/* mov $0x11000, %esi; call *%rsi; mov 0x20000, %ebx; xor %eax, %eax;
	 * xor %ecx, %ecx; cpuid; call *%rsi; syscall. CPUID's own results
	 * survive its exit (RCX is SYSCALL's). */
	x86_64::CpuState after_cpuid{};
	test_serializing("cpuid", 6, {0xbe, 0x00, 0x10, 0x01, 0x00, 0xff, 0xd6,
		0x8b, 0x1c, 0x25, 0x00, 0x00, 0x02, 0x00, 0x31, 0xc0, 0x31, 0xc9,
		0x0f, 0xa2, 0xff, 0xd6, 0x0f, 0x05}, &after_cpuid);
	const auto vendor = x86_64::cpuid(0, 0);
	expect(after_cpuid.gpr(x86_64::Register::rbx) == vendor.ebx &&
		after_cpuid.gpr(x86_64::Register::rdx) == vendor.edx,
		"cpuid", "CPUID's results did not survive its exit");
	/* mov $0x11000, %esi; call *%rsi; mov 0x20000, %ebx; mov %ss, %eax;
	 * push %rax; push %rsp; addq $8, (%rsp); pushfq; mov %cs, %eax;
	 * push %rax; lea 1f(%rip), %rax; push %rax; iretq; 1: call *%rsi;
	 * syscall */
	test_serializing("iret", 5, {0xbe, 0x00, 0x10, 0x01, 0x00, 0xff, 0xd6,
		0x8b, 0x1c, 0x25, 0x00, 0x00, 0x02, 0x00, 0x8c, 0xd0, 0x50, 0x54,
		0x48, 0x83, 0x04, 0x24, 0x08, 0x9c, 0x8c, 0xc8, 0x50, 0x48, 0x8d,
		0x05, 0x03, 0x00, 0x00, 0x00, 0x50, 0x48, 0xcf, 0xff, 0xd6, 0x0f,
		0x05});
	test_stuck_participant(7);
	test_history_too_short(1000);
	test_drop_page_limit(1005);
	test_drop_of_a_block_on_two_pages(1001);
	test_drop_of_a_linked_target(1002);
	test_drop_of_a_looked_up_target(1003);
	test_drop_of_a_return_target(1004);
	std::printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}
