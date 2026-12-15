// SPDX-License-Identifier: GPL-2.0-or-later
/* The x86-64 JIT's code map. With a file named, FEXCore's own code map writer
 * records each block the engine compiles, and the embedder files it under the
 * content digest of the entry's page, never a guest path: the map holds one
 * library record named by the digest and an entry of (digest, offset in the
 * page). Without a file, or with an empty path, nothing is recorded.
 *
 * usage: x86_64_jit_code_map_tests */
#include "cpu/execution_types.hpp"
#include "cpu/x86_64/code_page_digest.hpp"
#include "cpu/x86_64/cpu_state.hpp"
#include "cpu/x86_64/jit/fex_engine.hpp"
#include "cpu/x86_64/jit/translated_code_store.hpp"
#include "memory/guest_address_space.hpp"
#include "platform/apple/host_features.hpp"
#include "require.hpp"
#include "scratch_directory.hpp"

#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/HLE/SyscallHandler.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include <sys/stat.h>

namespace {

namespace x86_64 = uml::cpu::x86_64;
using uml::memory::MemoryAccess;
using uml::testing::require;

constexpr std::uint64_t page_size = 4096;
constexpr std::uint64_t code_address = 0x1'0000;
/* The block under test starts 0x40 into its page: mov eax, imm; syscall. */
constexpr std::uint64_t block_offset = 0x40;

class OnePage final : public uml::memory::GuestAddressSpace {
public:
	/* `filler` makes the page's content, and so its digest, its own. */
	explicit OnePage(std::uint8_t filler = 1)
	{
		const std::uint8_t program[] = {0xb8, 0x2a, 0, 0, 0, 0x0f, 0x05};
		std::memcpy(page_ + block_offset, program, sizeof(program));
		for (std::size_t index = 0; index < 32; ++index)
			page_[0x100 + index] = static_cast<std::byte>(index * 5 + filler);
	}

	[[nodiscard]] std::uint64_t digest() const noexcept
	{
		return x86_64::code_page_digest(
			std::span<const std::byte, page_size>{page_, page_size});
	}

	[[nodiscard]] bool read(std::uint64_t address,
		std::span<std::byte> destination) override
	{
		auto *source = locate(address, destination.size());
		if (source == nullptr)
			return false;
		std::memcpy(destination.data(), source, destination.size());
		return true;
	}

	[[nodiscard]] bool write(std::uint64_t, std::span<const std::byte>) override
	{
		return false;
	}

	[[nodiscard]] std::byte *atomic_pointer(std::uint64_t address,
		std::size_t size, MemoryAccess access) override
	{
		return access == MemoryAccess::write ? nullptr : locate(address, size);
	}

	[[nodiscard]] bool is_executable(std::uint64_t address) noexcept override
	{
		return address >= code_address && address < code_address + page_size;
	}

	bool extended_code_page_stamp(std::uint64_t address, void *,
		uml::memory::ExtendedCodePageStamp &stamp) noexcept override
	{
		stamp = {};
		return is_executable(address);
	}

private:
	[[nodiscard]] std::byte *locate(std::uint64_t address, std::size_t size) noexcept
	{
		if (address >= code_address && address < code_address + page_size &&
			size <= code_address + page_size - address)
			return page_ + (address - code_address);
		return nullptr;
	}

	alignas(page_size) std::byte page_[page_size]{};
};

bool run_block(x86_64::jit::FexEngine &engine, OnePage &memory,
	unsigned long generation = 1)
{
	std::uint64_t mapping = 0;
	std::uint64_t code = 0;
	if (!engine.consumed_sequences(generation, x86_64::ExecutionMode::long64,
		    mapping, code))
		engine.apply_changes(generation, x86_64::ExecutionMode::long64,
			{.mapping_sequence = 1, .code_sequence = 1}, false);
	uml::cpu::InterruptToken interrupt{};
	x86_64::CpuState cpu{};
	cpu.rip = code_address + block_offset;
	cpu.rflags = 0x202;
	const auto result = engine.run(cpu, memory, {
		.generation = generation,
		.instruction_budget = 1000,
		.execution_context = nullptr,
		.interrupt = &interrupt,
		.orders_stores = false,
	});
	return result.execution.reason == uml::cpu::ExitReason::system_call &&
		cpu.gpr(x86_64::Register::rax) == 0x2a;
}

struct CodeMap final {
	/* Library records: id and name. */
	std::vector<std::pair<std::uint64_t, std::string>> libraries;
	/* Entry blocks: file id and offset. */
	std::set<std::pair<std::uint64_t, std::uint32_t>> entries;
};

/* FEXCore's format: 12-byte entries, and a library record behind the
 * {-1, -1} entry, its id and its name, padded to four bytes. */
CodeMap read_code_map(const std::filesystem::path &path)
{
	std::ifstream in{path, std::ios::binary};
	require(in.good(), "the code map was not written");
	const std::vector<char> bytes{std::istreambuf_iterator<char>{in}, {}};
	CodeMap map;
	std::size_t at = 0;
	while (at + 12 <= bytes.size()) {
		std::uint64_t id;
		std::uint32_t offset;
		std::memcpy(&id, bytes.data() + at, 8);
		std::memcpy(&offset, bytes.data() + at + 8, 4);
		if (id == ~std::uint64_t{0} && offset == ~std::uint32_t{0}) {
			require(at + 20 < bytes.size(), "a library record is cut short");
			std::uint64_t library;
			std::memcpy(&library, bytes.data() + at + 12, 8);
			const std::string name{bytes.data() + at + 20};
			map.libraries.emplace_back(library, name);
			at += (12 + 8 + name.size() + 1 + 3) & ~std::size_t{3};
			continue;
		}
		map.entries.emplace(id, offset);
		at += 12;
	}
	require(at == bytes.size(), "the code map holds a partial record");
	return map;
}

void records_the_blocks_it_compiles_under_the_page_digest()
{
	uml::testing::ScratchSubdirectory scratch{"x86-code-map-XXXXXX"};
	const auto path = scratch.path() / "code.map";
	OnePage memory;
	{
		const auto text = path.string();
		x86_64::jit::FexEngine engine{
			uml::platform::apple::probed_host_capabilities(),
			{.code_map_path = text.c_str()}};
		require(run_block(engine, memory), "the program reaches its system call");
	}
	/* The engine's departure closed its writers, which flush as they go. */
	const auto map = read_code_map(path);
	char name[17];
	std::snprintf(name, sizeof(name), "%016llx",
		static_cast<unsigned long long>(memory.digest()));
	require(map.libraries.size() == 1 && map.libraries[0].first == memory.digest() &&
		map.libraries[0].second == name,
		"one library, named by the digest of the page, not by a path");
	require(map.entries.size() == 1 &&
		map.entries.count({memory.digest(), static_cast<std::uint32_t>(block_offset)}) == 1,
		"the block is recorded at its offset in the page");
}

void profiles_a_destination_already_available_in_the_store()
{
	namespace jit = x86_64::jit;
	uml::testing::ScratchSubdirectory scratch{"x86-code-map-store-XXXXXX"};
	const auto path = (scratch.path() / "mapped").string();
	const auto &host = uml::platform::apple::probed_host_capabilities();
	jit::TranslatedCodeStore store;
	OnePage source{1};
	OnePage destination{2};
	{
		jit::FexEngine engine{host, {.code_map_path = "", .translated_store = &store}};
		require(run_block(engine, source, 1) && run_block(engine, destination, 2));
		require(engine.diagnostics().translated_code_placements == 1,
			"fixture did not seed a reusable block");
	}
	{
		jit::FexEngine engine{host, {.code_map_path = path.c_str(), .translated_store = &store}};
		require(run_block(engine, destination, 3));
		require(engine.diagnostics().translated_code_placements == 0,
			"recording a code map did not bypass the store");
	}
	const auto map = read_code_map(path);
	require(map.entries.contains({destination.digest(), block_offset}) &&
			!map.entries.contains({source.digest(), block_offset}),
		"the recorded code map did not name the destination");
}

void fex_compile_count_bypasses_the_store()
{
	using namespace FEXCore::Context;
	namespace core = FEXCore::Core;
	struct CompilerInputs final : FEXCore::HLE::SyscallHandler, EmbedderCodeStore {
		const std::array<std::uint8_t, StorePageSize> page{0xb8, 0x2a, 0, 0, 0, 0x0f, 0x05};
		StoreCompileScratch scratch;
		unsigned queries{};
		unsigned lookups{};

		void HandleSyscall(core::CpuStateFrame *) override {}
		FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
			core::InternalThreadState *, std::uint64_t address) override
		{
			++queries;
			return {address & ~(StorePageSize - 1ULL), StorePageSize, false, page.data()};
		}
		std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
			core::InternalThreadState *, std::uint64_t) override { return std::nullopt; }
		StoreCompileScratch &Scratch() noexcept override { return scratch; }
		void Begin(std::uint64_t, StoreConfiguration) noexcept override {}
		bool Lookup(std::span<const std::uint8_t, StorePageSize>, StoredCode &) noexcept override
		{
			++lookups;
			return false;
		}
		void Compiled(std::span<const std::uint8_t, StorePageSize>, const StoreReadRecord &,
			const StoreEmission *) noexcept override {}
		bool ReadyToPublish() noexcept override { return false; }
		void Placed() noexcept override {}
		void End() noexcept override {}
	} inputs;
	FEXCore::SignalDelegator signals;
	// Earlier engine rows install the platform's executable-memory hooks.
	auto context = Context::CreateNewContext(FEXCore::HostFeatures{});
	context->SetSignalDelegator(&signals);
	context->SetSyscallHandler(&inputs);
	context->EnableEmbedding();
	context->SetEmbedderCodeBufferBytes(1024 * 1024);
	context->SetEmbedderCodeStore(&inputs);
	require(context->InitCore(), "FEX compile-count fixture did not initialize");
	auto *thread = context->CreateThread();
	require(thread != nullptr);
	context->CompileRIP(thread, code_address);
	require(inputs.lookups == 1, "uncapped cold compile did not consult the store");
	const auto queries = inputs.queries;
	// A different, cold page and no TF. Drive FEX's MaxInst entry directly.
	context->CompileRIPCount(thread, code_address + StorePageSize, 1);
	require(inputs.queries > queries && inputs.lookups == 1,
		"FEX CompileRIPCount consulted the translated store");
	context->DestroyThread(thread);
	std::puts("FEX CompileRIPCount bypass passed without TF");
}

void records_nothing_without_a_file()
{
	uml::testing::ScratchSubdirectory scratch{"x86-code-map-XXXXXX"};
	unsetenv("DARWIN_UML_X86_JIT_CODE_MAP");
	OnePage memory;
	{
		x86_64::jit::FexEngine engine{uml::platform::apple::probed_host_capabilities()};
		require(run_block(engine, memory), "the program runs without a map");
	}
	{
		x86_64::jit::FexEngine engine{
			uml::platform::apple::probed_host_capabilities(), {.code_map_path = ""}};
		require(run_block(engine, memory), "an empty path records nothing");
	}
	require(std::filesystem::is_empty(scratch.path()), "no file was made");
}

void the_environment_names_the_file_when_the_option_does_not()
{
	uml::testing::ScratchSubdirectory scratch{"x86-code-map-XXXXXX"};
	const auto path = (scratch.path() / "env.map").string();
	require(setenv("DARWIN_UML_X86_JIT_CODE_MAP", path.c_str(), 1) == 0,
		"cannot set the variable");
	OnePage memory;
	{
		x86_64::jit::FexEngine engine{uml::platform::apple::probed_host_capabilities()};
		require(run_block(engine, memory), "the program runs");
	}
	unsetenv("DARWIN_UML_X86_JIT_CODE_MAP");
	const auto map = read_code_map(path);
	require(map.entries.size() == 1, "the environment's file holds the block");
}

/* A map that names a pipe, or a link, records nothing and does not wait. */
void a_pipe_or_a_link_is_not_a_map()
{
	uml::testing::ScratchSubdirectory scratch{"x86-code-map-XXXXXX"};
	const auto fifo = (scratch.path() / "pipe.map").string();
	require(mkfifo(fifo.c_str(), 0600) == 0, "cannot make a pipe");
	const auto real = scratch.path() / "real.map";
	{
		std::ofstream out{real};
	}
	std::filesystem::create_symlink(real, scratch.path() / "link.map");
	OnePage memory;
	std::promise<void> done;
	auto finished = done.get_future();
	std::thread thread{[&] {
		for (const auto &path : {fifo, (scratch.path() / "link.map").string()}) {
			x86_64::jit::FexEngine engine{
				uml::platform::apple::probed_host_capabilities(),
				{.code_map_path = path.c_str()}};
			require(run_block(engine, memory), "the program runs without a map");
		}
		done.set_value();
	}};
	if (finished.wait_for(std::chrono::seconds{30}) != std::future_status::ready)
		uml::testing::fail("opening the map waited for a reader");
	thread.join();
	require(std::filesystem::file_size(real) == 0, "a link was written through");
}

/* The map names so many page contents and says how many more it refused. */
void the_map_names_a_bounded_number_of_pages()
{
	uml::testing::ScratchSubdirectory scratch{"x86-code-map-XXXXXX"};
	const auto path = scratch.path() / "code.map";
	OnePage first{1};
	OnePage second{2};
	OnePage third{3};
	{
		const auto text = path.string();
		x86_64::jit::FexEngine engine{
			uml::platform::apple::probed_host_capabilities(),
			{.code_map_path = text.c_str(), .code_map_page_limit = 1}};
		require(run_block(engine, first, 1), "the first page runs");
		require(run_block(engine, second, 2), "the second page runs");
		require(run_block(engine, third, 3), "the third page runs");
	}
	const auto map = read_code_map(path);
	std::size_t named = 0;
	std::uint64_t refused = 0;
	for (const auto &[id, name] : map.libraries) {
		if (id == 0 && name.rfind("refused ", 0) == 0)
			refused = std::strtoull(name.c_str() + 8, nullptr, 10);
		else
			++named;
	}
	require(named == 1 && map.entries.size() == 1,
		"one page content is named, and only its blocks are recorded");
	require(refused >= 2, "the map says how many page contents it refused");
}

} // namespace

int main()
{
	records_the_blocks_it_compiles_under_the_page_digest();
	profiles_a_destination_already_available_in_the_store();
	fex_compile_count_bypasses_the_store();
	records_nothing_without_a_file();
	the_environment_names_the_file_when_the_option_does_not();
	a_pipe_or_a_link_is_not_a_map();
	the_map_names_a_bounded_number_of_pages();
	std::puts("x86-64 JIT code map tests passed");
	return 0;
}
