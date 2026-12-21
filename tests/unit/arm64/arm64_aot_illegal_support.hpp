// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
/* What the two tests of an illegal instruction in rewritten code share: the
 * fixture library as a guest address space, the six I8MM words the rewriter
 * recorded in the blob the test links, and a vCPU of either engine to run in
 * it (arm64_aot_illegal_tests.cpp, arm64_aot_illegal_host_tests.cpp). */
#include "arm64_cross_generation_test_support.hpp"
#include "jit_test_support.hpp"
#include "require.hpp"

#include "cpu/engine.hpp"
#include "cpu/engine_factory.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <signal.h>
#include <string>
#include <sys/mman.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#endif

extern "C" const std::uint8_t uml_aot_blob[];
extern "C" const std::uint8_t uml_aot_blob_end[];

namespace uml::testing::aot_illegal {

namespace cross = uml::testing::cross;
using uml::cpu::EngineKind;
using uml::cpu::ExitReason;
using uml::emulator::tests::JitBacking;
using uml::emulator::tests::JitMapping;

inline constexpr std::uint64_t bias = 0x7133'0000'0000ULL;
inline constexpr std::uint64_t first_word = 0x8010;
inline constexpr unsigned words = 6;
inline constexpr auto page_bytes =
	static_cast<std::size_t>(DARWIN_UML_GUEST_PAGE_SIZE);

inline std::atomic<unsigned long> next_generation{0x6e00};

struct Image final {
	std::vector<std::byte> bytes;
	std::size_t pages;
};

/* The pages of the library's loadable segments, laid out as a loader maps
 * them. */
[[nodiscard]] inline Image load_library(const std::string &path)
{
	std::ifstream in{path, std::ios::binary};
	require(in.good(), "the fixture library is not readable");
	const std::vector<char> raw{std::istreambuf_iterator<char>{in}, {}};
	require(raw.size() > 64 &&
		std::memcmp(raw.data(),
			"\x7f"
			"ELF",
			4) == 0);
	const auto read = [&](std::size_t at, std::size_t size) {
		std::uint64_t value = 0;
		require(at + size <= raw.size());
		std::memcpy(&value, raw.data() + at, size);
		return value;
	};
	const auto phoff = read(32, 8);
	const auto phentsize = read(54, 2);
	const auto phnum = read(56, 2);
	struct Segment {
		std::uint64_t offset, vaddr, filesz, memsz;
	};
	std::vector<Segment> segments;
	std::uint64_t end = 0;
	for (unsigned index = 0; index < phnum; ++index) {
		const auto at = phoff + index * phentsize;
		if (read(at, 4) != 1)
			continue;
		const Segment segment{read(at + 8, 8), read(at + 16, 8),
			read(at + 32, 8), read(at + 40, 8)};
		segments.push_back(segment);
		end = std::max(end, segment.vaddr + segment.memsz);
	}
	Image image;
	image.pages = (end + page_bytes - 1) / page_bytes;
	image.bytes.assign(image.pages * page_bytes, std::byte{0});
	for (const auto &segment : segments) {
		require(segment.offset + segment.filesz <= raw.size());
		std::memcpy(&image.bytes[segment.vaddr],
			raw.data() + segment.offset, segment.filesz);
	}
	return image;
}

[[nodiscard]] inline bool in_blob(std::uintptr_t address)
{
	return address >= reinterpret_cast<std::uintptr_t>(uml_aot_blob) &&
		address < reinterpret_cast<std::uintptr_t>(uml_aot_blob_end);
}

/* A code address the way the process takes one: signed, where it has pointer
 * authentication (a thread state's PC setter and a call through a pointer
 * take the signed one). */
[[nodiscard]] inline void *signed_code(std::uintptr_t address)
{
	void *code = reinterpret_cast<void *>(address);
#if __has_feature(ptrauth_calls)
	code = ptrauth_sign_unauthenticated(code, ptrauth_key_function_pointer, 0);
#endif
	return code;
}

[[nodiscard]] inline void (*code_pointer(std::uintptr_t address))()
{
	return reinterpret_cast<void (*)()>(signed_code(address));
}

/* A word the rewriter recorded as the host's own I8MM: its guest offset and
 * where it is in the blob. */
struct Word final {
	std::uint64_t guest;
	std::size_t host;
};

[[nodiscard]] inline std::uint32_t word_at(std::size_t offset)
{
	std::uint32_t value;
	std::memcpy(&value, uml_aot_blob + offset, sizeof(value));
	return value;
}

[[nodiscard]] inline std::size_t blob_size()
{
	return static_cast<std::size_t>(uml_aot_blob_end - uml_aot_blob);
}

[[nodiscard]] inline std::vector<Word> read_words(const std::string &path)
{
	/* The blob's header: where the library records are, and in each record
	 * where the unit begins (tools/aot/rewrite.py). */
	constexpr std::size_t header_records = 20;
	constexpr std::size_t record_size = 256;
	constexpr std::size_t record_unit_offset = 200;
	std::ifstream in{path};
	require(in.good(), "the list of sites is not readable");
	std::vector<Word> found;
	std::string library, guest, code;
	while (in >> library >> guest >> code) {
		const auto at = word_at(header_records) +
			record_size * std::stoul(library) + record_unit_offset;
		const auto host = word_at(at) + std::stoul(code, nullptr, 16);
		found.push_back({std::stoull(guest, nullptr, 16), host});
	}
	return found;
}

/* The state a guest leaves untouched: every register the exit could move. */
inline void fill(uml::cpu::arm64::CpuState &cpu, std::uint64_t seed)
{
	for (std::size_t index = 0; index < cpu.registers.size(); ++index)
		cpu.registers[index] =
			(seed + index + 1) * 0x9e37'79b9'7f4a'7c15ULL;
	cpu.sp = 0x7fff'0000'1230ULL + seed * 16;
	cpu.nzcv = 0xa000'0000U;
	cpu.fpcr = 0;
	cpu.fpsr = 0;
	cpu.tls = 0x7fff'0000'5670ULL + seed;
	/* Rewritten code runs for a process with the top address byte ignored, as
	 * every Android process has it. */
	cpu.tbi_enabled = true;
	auto *bytes = reinterpret_cast<unsigned char *>(cpu.vectors.data());
	for (std::size_t index = 0; index < sizeof(cpu.vectors); ++index)
		bytes[index] = static_cast<unsigned char>(index * 7 + seed);
}

[[nodiscard]] inline bool same_state(
	const uml::cpu::arm64::CpuState &a, const uml::cpu::arm64::CpuState &b)
{
	return a.registers == b.registers && a.sp == b.sp && a.nzcv == b.nzcv &&
		a.fpcr == b.fpcr && a.fpsr == b.fpsr && a.tls == b.tls &&
		std::memcmp(a.vectors.data(), b.vectors.data(),
			sizeof(a.vectors)) == 0;
}

/* ---- Processes: a fault that ends one is tried in a child. ---- */

/* How a child process ended. */
struct Ended final {
	bool timed_out;
	bool ready; /* it reached the fault */
	bool signaled;
	int value; /* the signal, or the exit status */
};

inline int ready_pipe = -1; /* the child's end */

/* In a child only: the fault comes next. */
inline void reached_the_fault()
{
	require(write(ready_pipe, "r", 1) == 1);
}

/* In a child only: the test failed, and says what. */
[[noreturn]] inline void failed_in_the_child(const char *what)
{
	std::fprintf(stderr, "%s\n", what);
	_exit(10);
}

/* Runs `body` in a child process, which ends with status 0 if it returns, and
 * is killed after `seconds`. */
[[nodiscard]] inline Ended in_a_child(const std::function<void()> &body,
	unsigned seconds = 40)
{
	int pipes[2];
	require(pipe(pipes) == 0);
	const pid_t pid = fork();
	require(pid >= 0, "fork failed");
	if (pid == 0) {
		close(pipes[0]);
		ready_pipe = pipes[1];
		body();
		_exit(0);
	}
	close(pipes[1]);
	const auto deadline =
		std::chrono::steady_clock::now() + std::chrono::seconds{seconds};
	int status = 0;
	bool timed_out = false;
	for (;;) {
		const pid_t ended = waitpid(pid, &status, WNOHANG);
		if (ended == pid)
			break;
		require(ended >= 0, "waitpid failed");
		if (std::chrono::steady_clock::now() >= deadline) {
			(void)kill(pid, SIGKILL);
			(void)waitpid(pid, &status, 0);
			timed_out = true;
			break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds{10});
	}
	char ready = 0;
	const bool went_through = read(pipes[0], &ready, 1) == 1 && ready == 'r';
	close(pipes[0]);
	return {timed_out, went_through, WIFSIGNALED(status),
		WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status)};
}

/* A child that came to an ordinary end. */
[[nodiscard]] inline bool ended_well(const Ended &ended)
{
	return !ended.timed_out && !ended.signaled && ended.value == 0;
}

/* A guest address space holding the fixture library, and a vCPU of one engine
 * to run in it. */
struct Guest final {
	Guest(EngineKind kind, const Image &image)
	    : generation{next_generation.fetch_add(1)}, backing{image.pages},
	      mapping{generation, bias, filled(backing, image), image.pages,
		      PROT_READ | PROT_EXEC, 3},
	      vcpu{kind}
	{
		/* The rewritten code's own reads of a page are fetches too. */
		vcpu.memory->set_code_holder_registration(true);
	}

	static JitBacking &filled(JitBacking &backing, const Image &image)
	{
		backing.put(0, image.bytes);
		return backing;
	}

	/* Runs the guest at the word `index` of the six, in a state of its own,
	 * and says whether the engine ended it as the guest's illegal
	 * instruction there with the state it entered with. */
	[[nodiscard]] bool illegal_at(unsigned index)
	{
		uml::cpu::arm64::CpuState cpu{};
		return illegal_at(index, cpu);
	}

	/* The CpuState a run at the word `index` starts with. */
	void prepare(unsigned index, uml::cpu::arm64::CpuState &cpu) const
	{
		fill(cpu, generation + index);
		cpu.pc = bias + first_word + 4 * index;
	}

	/* Runs the guest at the word `index` in the CpuState the caller gives (an
	 * address of its own), and says how the engine ended it. */
	[[nodiscard]] ExitReason reason_at(unsigned index,
		uml::cpu::arm64::CpuState &cpu)
	{
		prepare(index, cpu);
		return cross::run(*vcpu.engine, *vcpu.memory, generation, cpu).reason;
	}

	/* The same as illegal_at(), in the CpuState the caller gives. */
	[[nodiscard]] bool illegal_at(unsigned index, uml::cpu::arm64::CpuState &cpu)
	{
		prepare(index, cpu);
		const auto entered = cpu;
		const auto result =
			cross::run(*vcpu.engine, *vcpu.memory, generation, cpu);
		const bool illegal =
			result.reason == ExitReason::illegal_instruction;
		if (!illegal)
			std::fprintf(stderr,
				"word %u ended with reason %d at %#llx\n",
				index, static_cast<int>(result.reason),
				static_cast<unsigned long long>(cpu.pc));
		const bool at_the_word = cpu.pc == entered.pc;
		const bool untouched = same_state(cpu, entered);
		if (illegal && !(at_the_word && untouched))
			std::fprintf(stderr,
				"word %u: pc %#llx (entered at %#llx), "
				"state %s\n",
				index, static_cast<unsigned long long>(cpu.pc),
				static_cast<unsigned long long>(entered.pc),
				untouched ? "untouched" : "changed");
		return illegal && at_the_word && untouched;
	}

	unsigned long generation;
	JitBacking backing;
	JitMapping mapping;
	cross::Vcpu vcpu;
};

} // namespace uml::testing::aot_illegal
