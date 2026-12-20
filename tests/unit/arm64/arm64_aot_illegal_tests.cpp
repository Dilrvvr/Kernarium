// SPDX-License-Identifier: GPL-2.0-or-later
/* An illegal instruction in rewritten code, on any host. The binary links the
 * runtime built to take the all-zero word for an I8MM form, and a blob of the
 * test fixture library in which the host's six I8MM words are that word
 * (tests/support/aot/aot_native_sites.py), so a host with the extension takes
 * the fault a host without it takes.
 *
 * Entered at each of the six words through both engines, the guest sees its
 * own illegal instruction at the word's address with its state as it was; the
 * engine's own execution of the instruction (the I8MM host runs the guest's
 * word) never happens. Every other illegal instruction is answered as it was
 * before the runtime took the first: by the disposition the process had.
 * argv[1] is the fixture library, argv[2] the list of its sites. */
#include "arm64_cross_generation_test_support.hpp"
#include "jit_test_support.hpp"
#include "require.hpp"
#include "runtime_test_route.hpp"

#include "cpu/aot_selection.hpp"
#include "cpu/arm64/aot/aot_runtime.hpp"
#include "cpu/engine.hpp"
#include "cpu/engine_factory.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csetjmp>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mach/mach.h>
#include <pthread.h>
#include <signal.h>
#include <string>
#include <sys/mman.h>
#include <sys/ucontext.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern "C" const std::uint8_t uml_aot_blob[];
extern "C" const std::uint8_t uml_aot_blob_end[];

namespace {

namespace aot = uml::cpu::arm64::aot;
namespace cross = uml::testing::cross;
using uml::cpu::EngineKind;
using uml::cpu::ExitReason;
using uml::emulator::tests::JitBacking;
using uml::emulator::tests::JitMapping;
using uml::testing::require;

constexpr std::uint64_t bias = 0x7133'0000'0000ULL;
constexpr std::uint64_t first_word = 0x8010;
constexpr unsigned words = 6;
constexpr auto page_bytes = static_cast<std::size_t>(DARWIN_UML_GUEST_PAGE_SIZE);

std::atomic<unsigned long> next_generation{0x6e00};

struct Image final {
	std::vector<std::byte> bytes;
	std::size_t pages;
};

/* The pages of the library's loadable segments, laid out as a loader maps
 * them. */
[[nodiscard]] Image load_library(const std::string &path)
{
	std::ifstream in{path, std::ios::binary};
	require(in.good(), "the fixture library is not readable");
	const std::vector<char> raw{std::istreambuf_iterator<char>{in}, {}};
	require(raw.size() > 64 && std::memcmp(raw.data(), "\x7f" "ELF", 4) == 0);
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
		std::memcpy(&image.bytes[segment.vaddr], raw.data() + segment.offset,
			segment.filesz);
	}
	return image;
}

/* A word the rewriter recorded as the host's own I8MM: its guest offset and
 * where it is in the blob. */
struct Word final {
	std::uint64_t guest;
	std::size_t host;
};

[[nodiscard]] std::uint32_t word_at(std::size_t offset)
{
	std::uint32_t value;
	std::memcpy(&value, uml_aot_blob + offset, sizeof(value));
	return value;
}

[[nodiscard]] std::size_t blob_size()
{
	return static_cast<std::size_t>(uml_aot_blob_end - uml_aot_blob);
}

[[nodiscard]] std::vector<Word> read_words(const std::string &path)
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
void fill(uml::cpu::arm64::CpuState &cpu, std::uint64_t seed)
{
	for (std::size_t index = 0; index < cpu.registers.size(); ++index)
		cpu.registers[index] = (seed + index + 1) * 0x9e37'79b9'7f4a'7c15ULL;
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

[[nodiscard]] bool same_state(const uml::cpu::arm64::CpuState &a,
	const uml::cpu::arm64::CpuState &b)
{
	return a.registers == b.registers && a.sp == b.sp && a.nzcv == b.nzcv &&
		a.fpcr == b.fpcr && a.fpsr == b.fpsr && a.tls == b.tls &&
		std::memcmp(a.vectors.data(), b.vectors.data(),
			sizeof(a.vectors)) == 0;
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
		fill(cpu, generation + index);
		cpu.pc = bias + first_word + 4 * index;
		const auto entered = cpu;
		const auto result =
			cross::run(*vcpu.engine, *vcpu.memory, generation, cpu);
		const bool illegal = result.reason == ExitReason::illegal_instruction;
		if (!illegal)
			std::fprintf(stderr, "word %u ended with reason %d at %#llx\n",
				index, static_cast<int>(result.reason),
				static_cast<unsigned long long>(cpu.pc));
		const bool at_the_word = cpu.pc == entered.pc;
		const bool untouched = same_state(cpu, entered);
		if (illegal && !(at_the_word && untouched))
			std::fprintf(stderr, "word %u: pc %#llx (entered at %#llx), "
				"state %s\n", index,
				static_cast<unsigned long long>(cpu.pc),
				static_cast<unsigned long long>(entered.pc),
				untouched ? "untouched" : "changed");
		return illegal && at_the_word && untouched;
	}

	unsigned long generation;
	JitBacking backing;
	JitMapping mapping;
	cross::Vcpu vcpu;
};

/* ---- The dispositions a fault outside the guest's code must reach. ---- */

struct Seen final {
	std::atomic<unsigned> calls{0};
	std::atomic<std::uintptr_t> pc{0};
	std::atomic<bool> blocked{false};
};
Seen seen;
sigjmp_buf jump;

[[nodiscard]] bool in_blob(std::uintptr_t address)
{
	return address >= reinterpret_cast<std::uintptr_t>(uml_aot_blob) &&
		address < reinterpret_cast<std::uintptr_t>(uml_aot_blob_end);
}

void note_fault(std::uintptr_t pc)
{
	sigset_t mask;
	pthread_sigmask(SIG_BLOCK, nullptr, &mask);
	seen.blocked.store(sigismember(&mask, SIGILL) == 1);
	seen.pc.store(pc);
	seen.calls.fetch_add(1);
}

/* A handler that was SIGILL's before the runtime's first entry: it steps over
 * a word of the test, or returns from a call into the blob. */
void displaced_with_information(int, siginfo_t *, void *context)
{
	auto &state = static_cast<ucontext_t *>(context)->uc_mcontext->__ss;
	const auto pc = static_cast<std::uintptr_t>(arm_thread_state64_get_pc(state));
	note_fault(pc);
	const auto resume = in_blob(pc) ?
		static_cast<std::uintptr_t>(arm_thread_state64_get_lr(state)) : pc + 4;
	arm_thread_state64_set_pc_fptr(state, reinterpret_cast<void (*)()>(resume));
}

void displaced_plain(int)
{
	note_fault(0);
	siglongjmp(jump, 1);
}

enum class Kind { with_information, with_information_nodefer, plain };

void install_displaced(Kind kind)
{
	struct sigaction action {};
	sigemptyset(&action.sa_mask);
	switch (kind) {
	case Kind::with_information:
		action.sa_sigaction = displaced_with_information;
		action.sa_flags = SA_SIGINFO;
		break;
	case Kind::with_information_nodefer:
		action.sa_sigaction = displaced_with_information;
		action.sa_flags = SA_SIGINFO | SA_NODEFER;
		break;
	case Kind::plain:
		action.sa_handler = displaced_plain;
		break;
	}
	require(sigaction(SIGILL, &action, nullptr) == 0);
}

[[gnu::noinline]] void udf_in_the_test()
{
	asm volatile(".inst 0x00000000" ::: "memory");
}

[[gnu::noinline]] void call_into_the_blob(std::size_t host)
{
	reinterpret_cast<void (*)()>(const_cast<std::uint8_t *>(uml_aot_blob) +
		host)();
}

/* Runs `fault` and says whether the displaced handler answered it once, at
 * `in_the_blob` or not, with SIGILL blocked or not as the handler asked. */
template<typename Fault>
bool answered(Kind kind, bool in_the_blob, const Fault &fault)
{
	seen.calls.store(0);
	if (kind == Kind::plain) {
		if (sigsetjmp(jump, 1) == 0)
			fault();
	} else {
		fault();
	}
	/* A handler that is not given the context cannot say where it was. */
	const bool where = kind == Kind::plain ||
		in_blob(seen.pc.load()) == in_the_blob;
	return seen.calls.load() == 1 && where &&
		seen.blocked.load() == (kind != Kind::with_information_nodefer);
}

/* What the fault outside rewritten code, or in it with no entry made, does
 * with the disposition `kind` that was there before the runtime's. */
void chained(Kind kind, const Image &image, const std::vector<Word> &sites,
	const uml::cpu::AotRelease &release)
{
	install_displaced(kind);
	/* The next entry puts the runtime's handler over it. */
	require(uml::cpu::arm64::aot::select(uml::cpu::AotSelection::on, &release));
	Guest guest{EngineKind::gadgets, image};
	require(guest.illegal_at(0));
	require(answered(kind, false, [] { udf_in_the_test(); }));
	require(answered(kind, true, [&] { call_into_the_blob(sites[1].host); }));
	/* On a thread that never entered. */
	bool foreign = false;
	std::thread other{[&] {
		foreign = answered(kind, false, [] { udf_in_the_test(); }) &&
			answered(kind, true, [&] { call_into_the_blob(sites[2].host); });
	}};
	other.join();
	require(foreign);
	/* And the guest's own illegal instruction is still the guest's. */
	seen.calls.store(0);
	require(guest.illegal_at(3));
	require(seen.calls.load() == 0);
}

/* ---- Six words through two engines. ---- */

void words_on(EngineKind kind, const Image &image, unsigned threads,
	std::atomic<unsigned> &done)
{
	std::atomic<bool> failed{false};
	std::vector<std::thread> carriers;
	for (unsigned thread = 1; thread < threads; ++thread)
		carriers.emplace_back([&] {
			Guest guest{kind, image};
			for (unsigned round = 0; round < 3; ++round)
				for (unsigned index = 0; index < words; ++index)
					if (!guest.illegal_at(index))
						failed.store(true);
		});
	/* This thread is carrier zero, and the one that counts the words. */
	{
		Guest guest{kind, image};
		for (unsigned round = 0; round < 3; ++round)
			for (unsigned index = 0; index < words; ++index) {
				require(guest.illegal_at(index));
				if (round == 0)
					done.fetch_add(1);
			}
	}
	for (auto &carrier : carriers)
		carrier.join();
	require(!failed.load(), "a carrier did not see its illegal instruction");
}

/* ---- Processes: what the default disposition does. ---- */

enum class Death { in_the_test, in_the_blob_without_an_entry };

[[noreturn]] void child(Death how, const Image &image,
	const std::vector<Word> &sites, int ready, const uml::cpu::AotRelease &release)
{
	const uml::testing::RuntimeTestRoute route;
	(void)signal(SIGILL, SIG_DFL);
	require(aot::select(uml::cpu::AotSelection::on, &release));
	{
		Guest guest{EngineKind::gadgets, image};
		require(guest.illegal_at(0));
		require(guest.illegal_at(5));
	}
	require(write(ready, "r", 1) == 1);
	if (how == Death::in_the_test)
		udf_in_the_test();
	else
		call_into_the_blob(sites[4].host);
	/* Not reached: the default disposition ends the process. */
	_exit(99);
}

[[nodiscard]] bool dies_of_sigill(Death how, const Image &image,
	const std::vector<Word> &sites, const uml::cpu::AotRelease &release)
{
	int pipes[2];
	require(pipe(pipes) == 0);
	const pid_t pid = fork();
	require(pid >= 0, "fork failed");
	if (pid == 0) {
		close(pipes[0]);
		child(how, image, sites, pipes[1], release);
	}
	close(pipes[1]);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{40};
	int status = 0;
	for (;;) {
		const pid_t ended = waitpid(pid, &status, WNOHANG);
		if (ended == pid)
			break;
		require(ended >= 0, "waitpid failed");
		if (std::chrono::steady_clock::now() >= deadline) {
			(void)kill(pid, SIGKILL);
			(void)waitpid(pid, &status, 0);
			close(pipes[0]);
			std::fputs("the child did not end\n", stderr);
			return false;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds{10});
	}
	char ready = 0;
	const bool went_through = read(pipes[0], &ready, 1) == 1 && ready == 'r';
	close(pipes[0]);
	if (!went_through)
		std::fprintf(stderr, "the child did not reach its fault (status %#x)\n",
			status);
	return went_through && WIFSIGNALED(status) && WTERMSIG(status) == SIGILL;
}

} // namespace

int main(int argc, char **argv)
{
	require(argc == 3, "usage: <fixture library> <list of sites>");
	const auto image = load_library(argv[1]);
	const auto sites = read_words(argv[2]);
	require(sites.size() == words);
	for (unsigned index = 0; index < words; ++index) {
		/* The test blob is the one the list describes: the zero word where
		 * the generator wrote the host's I8MM, at the guest word the
		 * rewriter recorded. */
		require(sites[index].guest == first_word + 4 * index);
		require(word_at(sites[index].host) == 0);
		aot::NativeSite site{};
		require(aot::native_site(uml_aot_blob, blob_size(), sites[index].host, site));
		require(site.guest_offset == sites[index].guest);
	}
	const auto release = aot::embedded_release();
	require(release.has_value(), "the blob carries no release");

	/* What the default disposition does, before this process has any other
	 * and before it has a thread. */
	require(dies_of_sigill(Death::in_the_test, image, sites, *release),
		"a fault outside the guest's code did not end the process");
	std::puts("a fault outside rewritten code ends the process as it did");
	require(dies_of_sigill(Death::in_the_blob_without_an_entry, image, sites,
		       *release),
		"a fault in the blob outside an entry did not end the process");
	std::puts("a fault in the blob outside an entry ends the process as it did");

	const uml::testing::RuntimeTestRoute route;
	require(aot::select(uml::cpu::AotSelection::on, &*release));
	require(aot::enabled());
	std::atomic<unsigned> done{0};
	for (const auto kind : {EngineKind::gadgets, EngineKind::jit}) {
		if (!uml::cpu::cpu_engine_available(kind)) {
			std::printf("%s: unavailable on this host; skipped\n",
				cross::engine_name(kind));
			continue;
		}
		const bool session = kind == EngineKind::jit;
		if (session)
			require(uml::cpu::arm64::acquire_jit_cache_run_session());
		words_on(kind, image, 3, done);
		if (session)
			uml::cpu::arm64::release_jit_cache_run_session();
		std::printf("%s: six I8MM words are the guest's illegal instruction "
			"there, state untouched, on three carriers\n",
			cross::engine_name(kind));
	}
	std::printf("%u forms of rewritten code ended as the guest's illegal "
		"instruction\n", done.load());
	for (const auto kind : {Kind::with_information, Kind::with_information_nodefer, Kind::plain})
		chained(kind, image, sites, *release);
	std::puts("every other illegal instruction reached the disposition before the runtime's");
	std::puts("arm64 aot illegal tests passed");
}
