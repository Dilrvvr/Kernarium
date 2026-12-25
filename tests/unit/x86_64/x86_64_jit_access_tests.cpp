// SPDX-License-Identifier: GPL-2.0-or-later
/* The x86-64 JIT's guest accesses through the software TLB: across a page
 * whose two sides lie apart in host memory, at constant displacements, after
 * the backing of a warm page changes or every write translation is owed,
 * across a 16-byte granule of one page in a space that orders stores, and
 * a mask whose definition a translation must not take from another block. */
#include "cpu/execution_types.hpp"
#include "cpu/x86_64/code_page_registry.hpp"
#include "cpu/x86_64/cpu_state.hpp"
#include "cpu/x86_64/jit/fex_engine.hpp"
#include "cpu/x86_64/segments.hpp"
#include "platform/apple/host_features.hpp"

#include "jit_flat_memory.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

namespace {

namespace x86_64 = uml::cpu::x86_64;
using Register = x86_64::Register;
using uml::cpu::ExitReason;

constexpr std::uint64_t code_base = 0x10000;
constexpr std::uint64_t page = uml::testing::FlatMemory::page_size;
constexpr unsigned long generation = 1;

int failures;
int cases;

void expect(bool condition, const std::string &label, const char *what)
{
	++cases;
	if (condition)
		return;
	std::printf("FAIL %s: %s\n", label.c_str(), what);
	++failures;
}

using Bytes = std::vector<std::uint8_t>;

Bytes join(std::initializer_list<Bytes> parts)
{
	Bytes all;
	for (const auto &part : parts)
		all.insert(all.end(), part.begin(), part.end());
	return all;
}

/* `opcode` with a ModRM of [base + disp32], `base` none of RSP and R12. */
Bytes displaced(const Bytes &opcode, unsigned reg, unsigned base,
	std::int64_t displacement)
{
	Bytes bytes = opcode;
	bytes.push_back(static_cast<std::uint8_t>(0x80 | (reg << 3) | base));
	const auto value = static_cast<std::uint32_t>(displacement);
	for (unsigned shift = 0; shift < 32; shift += 8)
		bytes.push_back(static_cast<std::uint8_t>(value >> shift));
	return bytes;
}

/* A space whose every registration of a code page owes every write
 * translation, which counts the write lookups and the copies of two pages,
 * and whose answers about a third a row chooses. */
class Memory final : public uml::testing::FlatMemory {
public:
	std::uint64_t watched[2]{};
	unsigned lookups[2]{};
	/* The reads and writes made through the space, not through a host
	 * pointer. */
	unsigned copies[2]{};
	bool shared_frames{};

	/* What a write fill of the page `asked` is told: its frame is held as
	 * code elsewhere, or gains such a holder, or the page gains code, while
	 * the entry is filled. */
	enum class Answer { nothing, held, gains_holder, gains_code };
	Answer answer{};
	std::uint64_t asked{};
	x86_64::CodePageRegistry *registry{};

	[[nodiscard]] std::byte *atomic_pointer(std::uint64_t address,
		std::size_t size, ::uml::memory::MemoryAccess access) override
	{
		if (access == ::uml::memory::MemoryAccess::write)
			count(address, lookups);
		return FlatMemory::atomic_pointer(address, size, access);
	}

	[[nodiscard]] bool read(std::uint64_t address,
		std::span<std::byte> destination) override
	{
		count(address, copies);
		return FlatMemory::read(address, destination);
	}

	[[nodiscard]] bool write(std::uint64_t address,
		std::span<const std::byte> source) override
	{
		count(address, copies);
		return FlatMemory::write(address, source);
	}

	[[nodiscard]] bool is_executable(std::uint64_t address) noexcept override
	{
		if (answer != Answer::gains_code || !asks(address))
			return FlatMemory::is_executable(address);
		if (changed_)
			return true;
		changed_ = true;
		(void)registry->add(asked, nullptr);
		return false;
	}

	[[nodiscard]] bool frame_fill(std::uint64_t address, void *,
		::uml::memory::FrameFill &frame) noexcept override
	{
		if (!asks(address) || (answer != Answer::held &&
			    answer != Answer::gains_holder))
			return false;
		frame = {};
		frame.other_holder = answer == Answer::held || changed_;
		return true;
	}

	[[nodiscard]] bool frame_fill_unchanged(
		const ::uml::memory::FrameFill &) noexcept override
	{
		if (answer != Answer::gains_holder || changed_)
			return true;
		changed_ = true;
		return false;
	}

	[[nodiscard]] ::uml::memory::FrameHold hold_code_frame(std::uint64_t,
		void *, ::uml::memory::FrameDebt *, std::size_t,
		bool) noexcept override
	{
		::uml::memory::FrameHold hold{};
		if (shared_frames)
			hold.result = ::uml::memory::FrameHoldResult::global;
		return hold;
	}

private:
	[[nodiscard]] bool asks(std::uint64_t address) const noexcept
	{
		return (address & ~(page - 1)) == asked;
	}

	void count(std::uint64_t address, unsigned (&counts)[2]) const noexcept
	{
		for (unsigned index = 0; index < 2; ++index)
			if ((address & ~(page - 1)) == watched[index])
				++counts[index];
	}

	bool changed_{};
};

struct Machine {
	Memory memory;
	x86_64::jit::FexEngine engine{
		uml::platform::apple::probed_host_capabilities()};
	uml::cpu::InterruptToken interrupt{};
	std::uint64_t mapping_sequence = 1;
	bool ordered;
	x86_64::ExecutionMode mode;

	explicit Machine(const Bytes &program, bool orders_stores = false,
		x86_64::ExecutionMode execution_mode =
			x86_64::ExecutionMode::long64)
		: ordered{orders_stores}, mode{execution_mode}
	{
		auto *code = memory.add_region(code_base,
			(program.size() + 2 * page - 1) & ~(page - 1), true);
		std::memcpy(code, program.data(), program.size());
		changed({}, false);
	}

	/* Reports a mapping change to the engine. */
	void changed(std::span<const x86_64::jit::GuestRange> ranges, bool all)
	{
		engine.apply_changes(generation, mode,
			{.mapping_sequence = mapping_sequence++, .code_sequence = 1,
				.mapping_ranges = ranges, .all_mappings = all},
			ordered);
	}

	void run(x86_64::CpuState &cpu, const std::string &label,
		ExitReason reason = ExitReason::system_call)
	{
		const auto result = engine.run(cpu, memory, {
			.generation = generation,
			.instruction_budget = 1000,
			.execution_context = nullptr,
			.interrupt = &interrupt,
			.orders_stores = ordered,
			.single_instruction = false,
		}).execution;
		expect(result.reason == reason, label, "reason");
		if (result.reason != reason)
			std::printf("  reason=%d rip=%llx fault=%llx\n",
				static_cast<int>(result.reason),
				static_cast<unsigned long long>(cpu.rip),
				static_cast<unsigned long long>(result.fault.address));
	}
};

x86_64::CpuState entry_state()
{
	x86_64::CpuState cpu{};
	cpu.rip = code_base;
	cpu.rflags = 0x202;
	return cpu;
}

void fill(std::byte *bytes, std::size_t size, std::uint64_t seed)
{
	for (std::size_t offset = 0; offset < size; ++offset)
		bytes[offset] = static_cast<std::byte>(
			seed + offset * 7 + (offset >> 8U) * 13);
}

/* The moves of each access width: from [rdi] to RAX or XMM0, that register
 * to [rbx], from [r8] to it, it to [rdi], and, where one instruction has it,
 * its addition to [rdi]. */
struct Width {
	const char *name;
	unsigned bytes;
	Bytes load, store_result, load_source, store, modify;
};

const std::array<Width, 5> widths{{
	{"2 bytes", 2, {0x66, 0x8b, 0x07}, {0x66, 0x89, 0x03},
		{0x66, 0x41, 0x8b, 0x00}, {0x66, 0x89, 0x07},
		{0x66, 0x01, 0x07}},
	{"4 bytes", 4, {0x8b, 0x07}, {0x89, 0x03}, {0x41, 0x8b, 0x00},
		{0x89, 0x07}, {0x01, 0x07}},
	{"8 bytes", 8, {0x48, 0x8b, 0x07}, {0x48, 0x89, 0x03},
		{0x49, 0x8b, 0x00}, {0x48, 0x89, 0x07}, {0x48, 0x01, 0x07}},
	{"16 bytes", 16, {0xf3, 0x0f, 0x6f, 0x07}, {0xf3, 0x0f, 0x7f, 0x03},
		{0xf3, 0x41, 0x0f, 0x6f, 0x00}, {0xf3, 0x0f, 0x7f, 0x07}, {}},
	{"32 bytes", 32, {0xc5, 0xfe, 0x6f, 0x07}, {0xc5, 0xfe, 0x7f, 0x03},
		{0xc4, 0xc1, 0x7e, 0x6f, 0x00}, {0xc5, 0xfe, 0x7f, 0x07}, {}},
}};

/* Loads and stores that leave their page by 1 to width - 1 bytes, after both
 * pages have been looked up. The second page is its own host allocation, so
 * an access taken for one within the first page reads and writes past it. */
void page_span()
{
	constexpr std::uint64_t first = 0x1000000, second = first + page;
	constexpr std::uint64_t results = 0x2000000;
	for (const bool ordered : {false, true}) {
		for (const auto &width : widths) {
			const auto program = join({
				{0x8a, 0x06}, {0x88, 0x06}, /* mov al, [rsi]; mov [rsi], al */
				{0x8a, 0x02}, {0x88, 0x02}, /* mov al, [rdx]; mov [rdx], al */
				width.load, width.store_result, width.load_source,
				width.store,
				{0x0f, 0x05}});
			Machine machine{program, ordered};
			auto *low = machine.memory.add_region(first, page, false);
			auto *high = machine.memory.add_region(second, page, false);
			auto *out = machine.memory.add_region(results, page, false);
			for (unsigned over = 1; over < width.bytes; ++over) {
				const std::string label = std::string{"page span, "} +
					width.name + ", " + std::to_string(over) +
					" over" + (ordered ? ", ordered" : "");
				fill(low, page, 1);
				fill(high, page, 101);
				fill(out, page, 201);
				const unsigned under = width.bytes - over;
				std::array<std::byte, 32> before{}, source{};
				std::memcpy(before.data(), low + page - under, under);
				std::memcpy(before.data() + under, high, over);
				std::memcpy(source.data(), out + 0x100, width.bytes);
				auto cpu = entry_state();
				cpu.gpr(Register::rsi) = first + 0x100;
				cpu.gpr(Register::rdx) = second + 0x100;
				cpu.gpr(Register::rdi) = second - under;
				cpu.gpr(Register::rbx) = results;
				cpu.gpr(Register::r8) = results + 0x100;
				machine.run(cpu, label);
				expect(std::memcmp(out, before.data(), width.bytes) == 0,
					label, "the load");
				expect(std::memcmp(low + page - under, source.data(),
					       under) == 0,
					label, "the store's first page");
				expect(std::memcmp(high, source.data() + under,
					       over) == 0,
					label, "the store's second page");
			}
		}
	}
}

/* Loads and stores at constant displacements from a register, of both signs
 * and on both sides of what one instruction adds, through a segment base,
 * with a base that is also the value, and with a 32-bit address. */
void offsets()
{
	constexpr std::uint64_t data = 0x1000000;
	constexpr std::uint64_t size = 0x8000;
	constexpr std::uint64_t middle = data + 0x4000;
	constexpr std::uint64_t results = 0x2000000;
	constexpr std::uint64_t low = 0x1000;
	static constexpr std::int64_t loads[] = {0, 8, -8, 0x78, -0x78, 0xf8,
		-0x100, -0x108, 0xfff, -0xfff, 0x1000, -0x1000, 0x1001, -0x1001,
		0x1008, -0x1008, 0x2000, -0x2000, 0x3000, -0x3ff8, 0x3ff0,
		-0x4000};
	/* No two of them overlap, and none the other stores below. */
	static constexpr std::int64_t stores[] = {0, 8, -8, 0x78, -0x78, 0xf8,
		-0x100, -0x110, 0xfff, 0x1010, -0x1010, 0x1800, -0x1801, 0x2000,
		-0x2001, 0x3000, -0x3ff8, 0x3ff0, -0x4000};
	for (const bool ordered : {false, true}) {
		Bytes program;
		unsigned slot = 0;
		/* mov rax, [rsi + d]; mov [rbx + 8 * slot], rax */
		for (const auto displacement : loads)
			program = join({program,
				displaced({0x48, 0x8b}, 0, 6, displacement),
				displaced({0x48, 0x89}, 0, 3, 8 * slot++)});
		/* mov [rdi + d], rcx */
		for (const auto displacement : stores)
			program = join({program,
				displaced({0x48, 0x89}, 1, 7, displacement)});
		program = join({program,
			/* mov rax, rsi; mov rax, [rax + 0x1000]; mov [rbx + 0x200], rax */
			{0x48, 0x89, 0xf0},
			displaced({0x48, 0x8b}, 0, 0, 0x1000),
			displaced({0x48, 0x89}, 0, 3, 0x200),
			/* mov rax, rdi; mov [rax - 0x1000], rax */
			{0x48, 0x89, 0xf8},
			displaced({0x48, 0x89}, 0, 0, -0x1000),
			/* mov rax, fs:[r9 + 0x1008]; mov [rbx + 0x208], rax */
			{0x64, 0x49, 0x8b, 0x81, 0x08, 0x10, 0x00, 0x00},
			displaced({0x48, 0x89}, 0, 3, 0x208),
			/* mov gs:[r9 - 8], rax */
			{0x65, 0x49, 0x89, 0x41, 0xf8},
			/* addr32 mov rax, [r10 + 0x1010]; mov [rbx + 0x210], rax */
			{0x67, 0x49, 0x8b, 0x82, 0x10, 0x10, 0x00, 0x00},
			displaced({0x48, 0x89}, 0, 3, 0x210),
			{0x0f, 0x05}});
		Machine machine{program, ordered};
		auto *bytes = machine.memory.add_region(data, size, false);
		auto *stored = machine.memory.add_region(data + 0x10000, size,
			false);
		auto *out = machine.memory.add_region(results, page, false);
		auto *wrapped = machine.memory.add_region(low, page, false);
		fill(wrapped, page, 33);
		const std::string label = ordered ? "offsets, ordered" : "offsets";
		for (int round = 0; round < 2; ++round) {
			fill(bytes, size, 5 + round);
			fill(stored, size, 77);
			fill(out, page, 9);
			const auto word = [&](std::uint64_t address) {
				std::uint64_t value;
				std::memcpy(&value, bytes + (address - data),
					sizeof value);
				return value;
			};
			auto cpu = entry_state();
			cpu.gpr(Register::rsi) = middle;
			cpu.gpr(Register::rdi) = middle + 0x10000;
			cpu.gpr(Register::rbx) = results;
			cpu.gpr(Register::rcx) = 0x1122334455667788ULL + round;
			cpu.fs_base = data + 0x2000;
			cpu.gs_base = data + 0x10000 + 0x6000;
			cpu.gpr(Register::r9) = 0x40;
			/* The 32-bit address wraps into the low page. */
			cpu.gpr(Register::r10) = 0xaaaaaaaafffffff0ULL;
			std::vector<std::uint64_t> expected;
			for (const auto displacement : loads)
				expected.push_back(word(middle + displacement));
			const auto through_fs = word(data + 0x2000 + 0x40 + 0x1008);
			machine.run(cpu, label);
			slot = 0;
			for (const auto displacement : loads) {
				std::uint64_t value;
				std::memcpy(&value, out + 8 * slot, sizeof value);
				expect(value == expected[slot], label,
					("load at " + std::to_string(displacement)).c_str());
				++slot;
			}
			for (const auto displacement : stores) {
				std::uint64_t value;
				std::memcpy(&value, stored + 0x4000 + displacement,
					sizeof value);
				expect(value == 0x1122334455667788ULL + round, label,
					("store at " + std::to_string(displacement)).c_str());
			}
			const auto result_at = [&](unsigned offset) {
				std::uint64_t value;
				std::memcpy(&value, out + offset, sizeof value);
				return value;
			};
			expect(result_at(0x200) == word(middle + 0x1000), label,
				"a load into its base");
			std::uint64_t written;
			std::memcpy(&written, stored + 0x3000, sizeof written);
			expect(written == middle + 0x10000, label,
				"a store of its base");
			expect(result_at(0x208) == through_fs, label, "through FS");
			std::memcpy(&written, stored + 0x6000 + 0x40 - 8,
				sizeof written);
			expect(written == through_fs, label, "through GS");
			std::uint64_t held;
			std::memcpy(&held, wrapped, sizeof held);
			expect(result_at(0x210) == held, label,
				"a wrapping 32-bit address");
		}
	}
}

/* A warm page gets other host memory: after the report of the change, by its
 * range or as all mappings, loads and stores use the new memory. The pages
 * sit in the last and the first entry of the TLB and in one between. */
void remapped_pages()
{
	constexpr std::uint64_t results = 0x2000000;
	static constexpr std::uint64_t pages[] = {
		0x3fff000, 0x4000000, 0x5005000};
	const Bytes program{
		0x48, 0x8b, 0x06,        /* mov rax, [rsi] */
		0x48, 0x89, 0x03,        /* mov [rbx], rax */
		0x48, 0x89, 0x0f,        /* mov [rdi], rcx */
		0x0f, 0x05};             /* syscall */
	enum class Report { range, everything, both_entries };
	for (const auto report :
		{Report::range, Report::everything, Report::both_entries}) {
		Machine machine{program};
		auto *out = machine.memory.add_region(results, page, false);
		std::array<std::byte *, 3> backing{};
		for (unsigned index = 0; index < 3; ++index)
			backing[index] = machine.memory.add_region(pages[index],
				page, false);
		std::uint64_t round = 0;
		const auto use = [&](unsigned index, const std::string &label) {
			++round;
			const std::uint64_t held = round * 0x0101010101010101ULL;
			std::memcpy(backing[index] + 0x10, &held, sizeof held);
			auto cpu = entry_state();
			cpu.gpr(Register::rsi) = pages[index] + 0x10;
			cpu.gpr(Register::rdi) = pages[index] + 0x20;
			cpu.gpr(Register::rbx) = results;
			cpu.gpr(Register::rcx) = ~held;
			machine.run(cpu, label);
			std::uint64_t loaded, stored;
			std::memcpy(&loaded, out, sizeof loaded);
			std::memcpy(&stored, backing[index] + 0x20, sizeof stored);
			expect(loaded == held, label, "the load");
			expect(stored == ~held, label, "the store");
		};
		for (unsigned turn = 0; turn < 3; ++turn) {
			for (unsigned index = 0; index < 3; ++index)
				use(index, "remap, warming");
			const std::string label = std::string{"remap "} +
				(report == Report::range ? "by range" :
					report == Report::everything ? "of everything" :
								       "across the end of the TLB");
			if (report == Report::both_entries) {
				for (unsigned index = 0; index < 2; ++index)
					backing[index] = machine.memory.replace_region(
						pages[index]);
				const x86_64::jit::GuestRange range{pages[0], 2 * page};
				machine.changed({&range, 1}, false);
				for (unsigned index = 0; index < 2; ++index)
					use(index, label);
				continue;
			}
			for (unsigned index = 0; index < 3; ++index) {
				backing[index] =
					machine.memory.replace_region(pages[index]);
				const x86_64::jit::GuestRange range{pages[index], page};
				if (report == Report::range)
					machine.changed({&range, 1}, false);
				else
					machine.changed({}, true);
				use(index, label);
			}
		}
	}
}

/* A code page whose frame has too many writers to name takes every write
 * translation away: the next store to any page is looked up again, in the
 * first and the last entry of the TLB as in every other. */
void every_write_translation_owed()
{
	static constexpr std::uint64_t pages[] = {0x3fff000, 0x4000000};
	const Bytes program{
		0x48, 0x89, 0x06,        /* mov [rsi], rax */
		0x48, 0x89, 0x07,        /* mov [rdi], rax */
		0x0f, 0x05};             /* syscall */
	Machine machine{program};
	auto *other = machine.memory.add_region(code_base + 0x10000, page, true);
	other[0] = std::byte{0x0f}; /* syscall */
	other[1] = std::byte{0x05};
	for (unsigned index = 0; index < 2; ++index) {
		(void)machine.memory.add_region(pages[index], page, false);
		machine.memory.watched[index] = pages[index];
	}
	machine.memory.shared_frames = true;
	const auto store = [&] {
		auto cpu = entry_state();
		cpu.gpr(Register::rsi) = pages[0] + 0x10;
		cpu.gpr(Register::rdi) = pages[1] + 0x10;
		machine.run(cpu, "every write translation");
	};
	store();
	store();
	const unsigned warm[2] = {machine.memory.lookups[0],
		machine.memory.lookups[1]};
	store();
	for (unsigned index = 0; index < 2; ++index)
		expect(machine.memory.lookups[index] == warm[index],
			"every write translation", "a warm store is not looked up");
	auto cpu = entry_state();
	cpu.rip = code_base + 0x10000;
	machine.run(cpu, "every write translation, the other code page");
	store();
	for (unsigned index = 0; index < 2; ++index)
		expect(machine.memory.lookups[index] == warm[index] + 1,
			"every write translation", "the next store is looked up");
}

/* A gather whose mask another block leaves all ones, reached along a path that
 * clears the mask: its translation takes nothing about the mask from the block
 * translated before it. That block is the longer one, so its definition of the
 * mask lies past what the gather's own block has written. */
void mask_from_another_block()
{
	constexpr std::uint64_t data = 0x1000000;
	Bytes program{
		0xc5, 0xfe, 0x6f, 0x0e,       /* vmovdqu ymm1, [rsi] */
		0xc5, 0xfe, 0x6f, 0x46, 0x20, /* vmovdqu ymm0, [rsi + 0x20] */
		0x48, 0x85, 0xc0,             /* test rax, rax */
		0x0f, 0x85, 0x09, 0x00, 0x00, 0x00, /* jnz ones */
		0xc5, 0xed, 0xef, 0xd2,       /* vpxor ymm2, ymm2, ymm2 */
		0xe9};                        /* jmp gather */
	Bytes ones;
	for (unsigned count = 0; count < 40; ++count)
		ones.insert(ones.end(), {0x66, 0x0f, 0xfe, 0xdb}); /* paddd xmm3, xmm3 */
	ones.insert(ones.end(), {0xc5, 0xed, 0x76, 0xd2, /* vpcmpeqd ymm2, ymm2, ymm2 */
		0xeb, 0x00});                                /* jmp gather */
	/* The displacement of the jump past the block of ones. */
	const auto past = static_cast<std::uint32_t>(ones.size());
	for (unsigned shift = 0; shift < 32; shift += 8)
		program.push_back(static_cast<std::uint8_t>(past >> shift));
	program = join({program, ones,
		{0xc4, 0xe2, 0x6d, 0x90, 0x04, 0x8b, /* gather: vpgatherdd ymm0, [rbx+ymm1*4], ymm2 */
			0xc5, 0xfe, 0x7f, 0x07, /* vmovdqu [rdi], ymm0 */
			0x0f, 0x05}});          /* syscall */
	Machine machine{program};
	auto *bytes = machine.memory.add_region(data, page, false);
	fill(bytes, page, 3);
	for (std::uint32_t index = 0; index < 8; ++index) {
		const std::uint32_t element = 7 - index;
		std::memcpy(bytes + 4 * index, &element, sizeof element);
	}
	for (int round = 0; round < 2; ++round) {
		/* The block of ones first, so the gather's translation follows
		 * it. */
		for (const bool ones : {true, false}) {
			const std::string label = ones ? "mask of ones" :
							 "cleared mask";
			auto cpu = entry_state();
			cpu.gpr(Register::rax) = ones;
			cpu.gpr(Register::rsi) = data;
			cpu.gpr(Register::rbx) = data + 0x100;
			cpu.gpr(Register::rdi) = data + 0x200;
			machine.run(cpu, label);
			std::array<std::byte, 32> expected{};
			std::memcpy(expected.data(), bytes + 0x20, expected.size());
			if (ones)
				for (unsigned index = 0; index < 8; ++index)
					std::memcpy(expected.data() + 4 * index,
						bytes + 0x100 + 4 * (7 - index), 4);
			expect(std::memcmp(bytes + 0x200, expected.data(),
				       expected.size()) == 0,
				label, "the gathered elements");
		}
	}
}

/* Additions, loads and stores across a 16-byte granule of one page, at every
 * such alignment. A space that orders stores completes them on the page's
 * software TLB entries: one write lookup, and no copy through the space. */
void split_within_a_page()
{
	constexpr std::uint64_t data = 0x1000000, results = 0x2000000;
	for (const bool ordered : {false, true}) {
		for (const auto &width : widths) {
			/* The addition first: its load then comes while the bytes
			 * last stored are not the page's. */
			const auto program = join({width.load_source, width.modify,
				width.load, width.store_result, width.load_source,
				width.store, {0x0f, 0x05}});
			Machine machine{program, ordered};
			auto *bytes = machine.memory.add_region(data, page, false);
			auto *out = machine.memory.add_region(results, page, false);
			machine.memory.watched[0] = data;
			const std::string name = std::string{"split in a page, "} +
				width.name + (ordered ? ", ordered" : "");
			const unsigned first = width.bytes < 16 ? 17 - width.bytes : 1;
			for (unsigned within = first; within < 16; ++within) {
				const std::string label = name + ", at " +
					std::to_string(within);
				const unsigned at = 0x100 + within;
				fill(bytes, page, 1);
				fill(out, page, 201);
				std::vector<std::byte> expected(bytes, bytes + page);
				std::array<std::byte, 32> loaded{};
				std::memcpy(loaded.data(), bytes + at, width.bytes);
				std::memcpy(expected.data() + at, out + 0x100,
					width.bytes);
				if (!width.modify.empty()) {
					std::uint64_t sum{}, added{};
					std::memcpy(&sum, bytes + at, width.bytes);
					std::memcpy(&added, out + 0x100, width.bytes);
					sum += added;
					std::memcpy(loaded.data(), &sum, width.bytes);
				}
				auto cpu = entry_state();
				cpu.gpr(Register::rdi) = data + at;
				cpu.gpr(Register::rbx) = results;
				cpu.gpr(Register::r8) = results + 0x100;
				machine.run(cpu, label);
				expect(std::memcmp(out, loaded.data(), width.bytes) == 0,
					label, "the load");
				expect(std::memcmp(bytes, expected.data(), page) == 0,
					label, "the page");
			}
			expect(machine.memory.copies[0] == 0, name,
				"a copy through the space");
			expect(machine.memory.lookups[0] == 1, name,
				"one write lookup");
		}
	}
}

/* A page whose stores owe a publication has no write entry, so each split
 * store to it takes the path that publishes, which copies through the space:
 * held as code at another address, or gaining such a holder or code of its own
 * while the entry is filled. */
void split_into_a_publishing_page()
{
	constexpr std::uint64_t data = 0x1000000;
	const Bytes program{
		0x48, 0x89, 0x07,        /* mov [rdi], rax */
		0x48, 0x89, 0x07,        /* mov [rdi], rax */
		0x0f, 0x05};             /* syscall */
	struct Row {
		const char *name;
		Memory::Answer answer;
		unsigned copies;
	};
	static constexpr Row rows[] = {
		{"a data page", Memory::Answer::nothing, 0},
		{"a frame held as code", Memory::Answer::held, 2},
		{"a frame gaining a holder", Memory::Answer::gains_holder, 2},
		{"a page gaining code", Memory::Answer::gains_code, 2},
	};
	for (const auto &row : rows) {
		const std::string label = std::string{"split store to "} + row.name;
		/* The page gains code while its own vCPU is inside the engine,
		 * which the registration waits out. */
		const auto registry = x86_64::CodePageRegistry::acquire(generation,
			{.slice = std::chrono::milliseconds{1}, .slices = 1});
		Machine machine{program, true};
		auto *bytes = machine.memory.add_region(data, page, false);
		machine.memory.watched[0] = data;
		machine.memory.asked = data;
		machine.memory.answer = row.answer;
		machine.memory.registry = registry.get();
		auto cpu = entry_state();
		cpu.gpr(Register::rdi) = data + 0x10c;
		cpu.gpr(Register::rax) = 0x1122334455667788ULL;
		machine.run(cpu, label);
		std::uint64_t stored;
		std::memcpy(&stored, bytes + 0x10c, sizeof stored);
		expect(stored == 0x1122334455667788ULL, label, "the store");
		expect(machine.memory.copies[0] == row.copies, label, "the path");
	}
}

/* The read entry a split load leaves on a read-only page serves no store. */
void split_into_a_read_only_page()
{
	constexpr std::uint64_t data = 0x1000000;
	const Bytes program{
		0x48, 0x8b, 0x07,        /* mov rax, [rdi] */
		0x48, 0x89, 0x0f,        /* mov [rdi], rcx */
		0x0f, 0x05};             /* syscall */
	Machine machine{program, true};
	auto *bytes = machine.memory.add_region(data, page, false);
	machine.memory.refuse_stores(data);
	machine.memory.records_faults = true;
	fill(bytes, page, 1);
	const std::vector<std::byte> before(bytes, bytes + page);
	auto cpu = entry_state();
	cpu.gpr(Register::rdi) = data + 0x10c;
	cpu.gpr(Register::rcx) = 0x1122334455667788ULL;
	machine.run(cpu, "split store to a read-only page",
		ExitReason::memory_fault);
	expect(cpu.rip == code_base + 3, "split store to a read-only page",
		"the store's instruction");
	expect(std::memcmp(bytes, before.data(), page) == 0,
		"split store to a read-only page", "nothing stored");
}

/* A split read-modify-write that its page refuses faults at its load, as a
 * write, before it changes a register or a flag: on a read-only data page and
 * on the page the program runs from, with the page's read entry warm. */
void split_modify_on_a_refused_page()
{
	constexpr std::uint64_t data = 0x1000000;
	struct Row {
		const char *name;
		Bytes modify;
	};
	static const Row rows[] = {
		{"add", {0x48, 0x01, 0x0f}},        /* add [rdi], rcx */
		{"xadd", {0x48, 0x0f, 0xc1, 0x0f}}, /* xadd [rdi], rcx */
	};
	for (const bool own_code : {false, true}) {
		for (const auto &row : rows) {
			const std::string label = std::string{"split "} + row.name +
				(own_code ? " on the code page" : " on a read-only page");
			const auto program = join({
				{0x48, 0x8b, 0x07}, /* mov rax, [rdi] */
				row.modify,
				{0x0f, 0x05}});     /* syscall */
			Machine machine{program, true};
			auto *bytes = machine.memory.add_region(data, page, false);
			machine.memory.refuse_stores(data);
			machine.memory.records_faults = true;
			fill(bytes, page, 1);
			const std::uint64_t address =
				(own_code ? code_base : data) + 0x80c;
			auto *host = machine.memory.atomic_pointer(address, 8,
				::uml::memory::MemoryAccess::read);
			fill(host, 8, 7);
			std::uint64_t held;
			std::memcpy(&held, host, sizeof held);
			auto cpu = entry_state();
			cpu.rflags |= 0x1; /* CF */
			cpu.gpr(Register::rdi) = address;
			/* Had the addition run, its result would set ZF. */
			cpu.gpr(Register::rcx) = 0 - held;
			const auto result = machine.engine.run(cpu, machine.memory, {
				.generation = generation,
				.instruction_budget = 1000,
				.execution_context = nullptr,
				.interrupt = &machine.interrupt,
				.orders_stores = true,
				.single_instruction = false,
			}).execution;
			expect(result.reason == ExitReason::memory_fault &&
					result.fault.address == address &&
					result.fault.access ==
						::uml::memory::MemoryAccess::write,
				label, "the fault");
			expect(cpu.rip == code_base + 3, label, "the instruction");
			expect(cpu.gpr(Register::rax) == held &&
					cpu.gpr(Register::rcx) == 0 - held &&
					cpu.gpr(Register::rdi) == address,
				label, "the registers");
			/* CF, PF, AF, ZF, SF and OF as on entry. */
			expect((cpu.rflags & 0x8d5) == 0x1, label, "the flags");
			std::uint64_t now;
			std::memcpy(&now, host, sizeof now);
			expect(now == held, label, "nothing stored");
		}
	}
}

/* Two pages 64 MiB apart share a software TLB slot: a split load and store to
 * the second, with the slot holding the first, reach the second's bytes. */
void split_in_one_tlb_slot()
{
	constexpr std::uint64_t first = 0x1000000, second = first + 0x4000000;
	const Bytes program{
		0x48, 0x8b, 0x07,        /* mov rax, [rdi] */
		0x48, 0x89, 0x07,        /* mov [rdi], rax */
		0x48, 0x8b, 0x1e,        /* mov rbx, [rsi] */
		0x48, 0x89, 0x0e,        /* mov [rsi], rcx */
		0x0f, 0x05};             /* syscall */
	const std::string label = "split in one TLB slot";
	Machine machine{program, true};
	auto *low = machine.memory.add_region(first, page, false);
	auto *high = machine.memory.add_region(second, page, false);
	machine.memory.watched[0] = second;
	fill(low, page, 1);
	fill(high, page, 101);
	const std::vector<std::byte> before(low, low + page);
	std::vector<std::byte> expected(high, high + page);
	std::uint64_t held;
	std::memcpy(&held, high + 0x10c, sizeof held);
	const std::uint64_t stored = 0x1122334455667788ULL;
	std::memcpy(expected.data() + 0x10c, &stored, sizeof stored);
	auto cpu = entry_state();
	cpu.gpr(Register::rdi) = first + 0x10c;
	cpu.gpr(Register::rsi) = second + 0x10c;
	cpu.gpr(Register::rcx) = stored;
	machine.run(cpu, label);
	expect(cpu.gpr(Register::rbx) == held, label, "the second load");
	expect(std::memcmp(low, before.data(), page) == 0, label,
		"the first page");
	expect(std::memcmp(high, expected.data(), page) == 0, label,
		"the second page");
	expect(machine.memory.lookups[0] == 1, label, "one write lookup");
}

/* A compatibility-mode address past 4 GiB goes on at 0. A split store that
 * wraps leaves the last page for page 0, and one formed past 4 GiB lands in
 * page 0, on that page's entry from its second time on. */
void split_at_four_gigabytes()
{
	constexpr std::uint64_t last = 0xfffff000;
	const Bytes program{
		0x89, 0x06,              /* mov [esi], eax */
		0x89, 0x07,              /* mov [edi], eax */
		0x89, 0x04, 0x0a,        /* mov [edx + ecx], eax */
		0x89, 0x44, 0x0a, 0x20,  /* mov [edx + ecx + 0x20], eax */
		0x8b, 0x1c, 0x0a,        /* mov ebx, [edx + ecx] */
		0xcd, 0x80};             /* int 0x80 */
	for (const bool ordered : {false, true}) {
		const std::string label = ordered ? "split at 4 GiB, ordered" :
						    "split at 4 GiB";
		Machine machine{program, ordered, x86_64::ExecutionMode::compat32};
		auto *low = machine.memory.add_region(0, page, false);
		auto *high = machine.memory.add_region(last, page, false);
		machine.memory.watched[0] = 0;
		x86_64::CpuState cpu = entry_state();
		cpu.execution_mode = x86_64::ExecutionMode::compat32;
		cpu.segment_selectors = {0x2b, 0x23, 0x2b, 0x2b, 0, 0};
		expect(!x86_64::enter_segments(cpu), label, "segment load");
		cpu.gpr(Register::rsi) = last + 0x10e;
		cpu.gpr(Register::rdi) = 0xfffffffe;
		cpu.gpr(Register::rdx) = 0xfffffff0;
		cpu.gpr(Register::rcx) = 0x1e;
		cpu.gpr(Register::rax) = 0x44332211;
		machine.run(cpu, label);
		const std::uint32_t value = 0x44332211;
		expect(std::memcmp(high + 0x10e, &value, 4) == 0, label,
			"the store in the last page");
		expect(std::memcmp(high + page - 2, &value, 2) == 0 &&
				std::memcmp(low, reinterpret_cast<const char *>(&value) + 2,
					2) == 0,
			label, "the wrapping store");
		expect(std::memcmp(low + 0x0e, &value, 4) == 0 &&
				std::memcmp(low + 0x2e, &value, 4) == 0,
			label, "the stores formed past 4 GiB");
		expect((cpu.gpr(Register::rbx) & 0xffffffff) == value, label,
			"the load formed past 4 GiB");
		/* The wrapping store's alone. */
		expect(machine.memory.copies[0] == 1, label, "copies of page 0");
	}
}

} // namespace

int main()
{
	page_span();
	offsets();
	remapped_pages();
	every_write_translation_owed();
	mask_from_another_block();
	split_within_a_page();
	split_into_a_publishing_page();
	split_into_a_read_only_page();
	split_modify_on_a_refused_page();
	split_in_one_tlb_slot();
	split_at_four_gigabytes();
	std::printf("access checks: %d, failed: %d\n", cases, failures);
	return failures != 0 ? 1 : 0;
}
