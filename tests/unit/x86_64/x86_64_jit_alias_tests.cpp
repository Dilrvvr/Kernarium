// SPDX-License-Identifier: GPL-2.0-or-later
/* The x86-64 JIT over a frame that more than one address maps, on the real
 * static MMU. A frame is compiled at one address (X) and written through
 * another (W); the rows read what the guest can see and the counters the
 * engine and the MMU keep for what must not happen.
 *
 *   store      a store through W reaches X's code: the unit that compiled X
 *              registered its frame first, W's page publishes though it is
 *              not executable, and the next run of X executes the new bytes.
 *   running    a store through W into the unit that is running leaves the
 *              unit before the store, which then runs as a unit of its own:
 *              the guest sees the new immediate.
 *   decoder    a page the engine compiled registers its frame once while its
 *              decoder range stands, and again after the page's holder was
 *              removed and the page mapped back.
 *   failure    a registration that fails reports the fetch fault the kernel
 *              resolves, retires nothing and caches nothing; the run goes on
 *              once a registration succeeds, and 64 failures in a row end the
 *              space. */
#include "address_space_types.hpp"
#include "allocation_fault.hpp"
#include "cpu/execution_types.hpp"
#include "cpu/x86_64/code_page_registry.hpp"
#include "cpu/x86_64/cpu_state.hpp"
#include "cpu/x86_64/jit/fex_engine.hpp"
#include "cpu/x86_64/jit/translated_code_files.hpp"
#include "cpu/x86_64/jit/translated_code_store.hpp"
#include "cpu/x86_64/segments.hpp"
#include "execution_gate.hpp"
#include "frame_accounting.hpp"
#include "memory/static_guest_memory.hpp"
#include "platform/apple/host_features.hpp"
#include "platform/x86_jit_figures.hpp"
#include "require.hpp"
#include "runtime/x86_jit_sync.hpp"
#include "scratch_backing.hpp"
#include "uml_darwin_guest.h"
#include "uml_darwin_static_mmu.h"
#include "x86_64_save_alias_cases.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <memory>
#include <new>
#include <string_view>
#include <sys/mman.h>
#include <thread>
#include <utility>
#include <vector>

/* The next allocation of exactly this many bytes fails: the registry's page
 * counts are the only array of this size a space makes. */
std::atomic<std::size_t> failing_array_size{0};

void *operator new[](std::size_t size)
{
	auto armed = failing_array_size.load(std::memory_order_relaxed);
	if (armed != 0 && size == armed &&
	    failing_array_size.compare_exchange_strong(armed, 0))
		throw std::bad_alloc{};
	return ::operator new(size);
}


/* Fail the next scalar allocation of one libc++ hash node for a page key.
 * The test verifies that this was the JIT's local page index. */
thread_local std::size_t failing_scalar_size{};

void *operator new(std::size_t size)
{
	if (failing_scalar_size != 0 && size == failing_scalar_size) {
		failing_scalar_size = 0;
		throw std::bad_alloc{};
	}
	if (auto *block = std::malloc(size != 0 ? size : 1))
		return block;
	throw std::bad_alloc{};
}

/* The standard form of this comes to the one above, but a sanitizer's own
 * does not, and the refusal would be lost. */
void *operator new(std::size_t size, const std::nothrow_t &) noexcept
{
	try {
		return ::operator new(size);
	} catch (const std::bad_alloc &) {
		return nullptr;
	}
}

void operator delete(void *block) noexcept
{
	std::free(block);
}

#if UML_X86_TRANSLATED_CODE_REFERENCE
extern "C" std::uint64_t UmlX86CodeStoreChecked() noexcept;
extern "C" std::uint64_t UmlX86CodeStoreDifferences() noexcept;
#endif

namespace {

namespace x86_64 = uml::cpu::x86_64;
namespace jit = uml::cpu::x86_64::jit;
using uml::memory::FrameAccounting;
using uml::memory::StaticGuestMemory;
using uml::memory::WriterLocation;
using uml::testing::ScratchBacking;
using uml::testing::require;

constexpr unsigned long page = DARWIN_UML_GUEST_PAGE_SIZE;
constexpr int rw = PROT_READ | PROT_WRITE;
constexpr int rx = PROT_READ | PROT_EXEC;
constexpr int rwx = rw | PROT_EXEC;

[[nodiscard]] bool generation_live(unsigned long generation) noexcept
{
	return darwin_uml_static_vm_generation_live(generation) != 0;
}

/* For a read-only fixture, forward the real MMU operations and run a
 * writer between the initial proof and the final stamp read. */
class PublicationBoundary final : public uml::memory::GuestAddressSpace {
public:
	using Action = std::function<void()>;
	PublicationBoundary(StaticGuestMemory &memory, const Action &write)
		: memory_{memory}, write_{write} {}

	bool read(std::uint64_t address, std::span<std::byte> bytes) override
	{
		return memory_.read(address, bytes);
	}
	bool write(std::uint64_t address, std::span<const std::byte> bytes) override
	{
		return memory_.write(address, bytes);
	}
	std::byte *atomic_pointer(std::uint64_t address, std::size_t size,
		uml::memory::MemoryAccess access) override
	{
		return memory_.atomic_pointer(address, size, access);
	}
	bool is_executable(std::uint64_t address) noexcept override
	{
		return memory_.is_executable(address);
	}
	uml::memory::FrameHold hold_code_frame(std::uint64_t address, void *context,
		uml::memory::FrameDebt *debts, std::size_t capacity, bool global) noexcept override
	{
		return memory_.hold_code_frame(address, context, debts, capacity, global);
	}
	void clear_code_debt(std::uint64_t address, void *context,
		const uml::memory::FrameHold &hold) noexcept override
	{
		memory_.clear_code_debt(address, context, hold);
	}
	bool frame_hold_unchanged(const uml::memory::FrameHold &hold) noexcept override
	{
		return memory_.frame_hold_unchanged(hold);
	}
	std::uint64_t flush_serial(void *context) noexcept override
	{
		return memory_.flush_serial(context);
	}
	bool extended_code_page_stamp(std::uint64_t address, void *context,
		uml::memory::ExtendedCodePageStamp &stamp) noexcept override
	{
		if (++samples_ == 2 && write_)
			write_();
		return memory_.extended_code_page_stamp(address, context, stamp);
	}

private:
	StaticGuestMemory &memory_;
	const Action &write_;
	unsigned samples_{};
};

/* One address space and one engine on it, run as the runtime runs one: the
 * execution context entered, the engine handed what changed, then the run. */
class Space final {
public:
	/* Whether the space keeps x86's order between its stores. */
	bool orders_stores{};

	/* `owner` is false for a second vCPU of a generation another Space made
	 * and will destroy. */
	explicit Space(unsigned long generation, bool owner = true, jit::TranslatedCodeStore *store = nullptr)
		: generation_{generation},
		  owner_{owner},
		  context_{darwin_uml_static_vm_execution_context_create(generation)},
		  engine_(uml::platform::apple::probed_host_capabilities(),
			  jit::FexEngineOptions{.generation_live = &generation_live, .translated_store = store})
	{
		require(context_ != nullptr);
		memory_.set_generation(generation);
	}

	~Space()
	{
		if (owner_)
			(void)darwin_uml_static_vm_destroy(generation_);
		darwin_uml_static_vm_execution_context_destroy(context_);
	}

	Space(const Space &) = delete;
	Space &operator=(const Space &) = delete;

	void map(std::uint64_t address, ScratchBacking &backing,
		unsigned long first_page, int protection, int guest_code)
	{
		require(darwin_uml_static_vm_map_generation(generation_,
			reinterpret_cast<void *>(address), backing.descriptor(),
			first_page * page, page, protection, guest_code, 1) == 0,
			"a mapping was refused");
	}

	void unmap(std::uint64_t address)
	{
		require(darwin_uml_static_vm_unmap_generation(generation_,
			reinterpret_cast<void *>(address), page) == 0);
	}

	/* What the runtime hands the engine before each run. */
	void sync(const darwin_uml_static_sequences &sequences,
		x86_64::ExecutionMode mode = x86_64::ExecutionMode::long64)
	{
		struct Scope final {
			void *execution;
			[[nodiscard]] void *context() const noexcept { return execution; }
		};
		uml::runtime::sync_x86_jit_engine(engine_, Scope{context_},
			generation_, mode, sequences, orders_stores);
	}

	/* Publishes more changes at `address` than the history names ranges for,
	 * so a reader that has not seen them is told none. */
	void overrun_history(std::uint64_t address)
	{
		require(darwin_uml_static_vm_execution_context_begin(context_,
			address) == 0);
		for (std::size_t change = 0;
		     change <= DARWIN_UML_STATIC_X86_CODE_CHANGE_CAPACITY; ++change)
			require(uml::memory::execution_context_publish_code_change(
				context_, address));
		require(darwin_uml_static_vm_execution_context_end(context_) == 0);
	}

	[[nodiscard]] jit::JitRunResult run(x86_64::CpuState &cpu, bool single = false,
		const PublicationBoundary::Action &before_publication = {},
		std::size_t budget = 1000)
	{
		require(darwin_uml_static_vm_execution_context_begin(context_,
			cpu.rip) == 0, "the execution context was not entered");
		const auto sequences =
			darwin_uml_static_vm_execution_context_sequences(context_);
		memory_.prepare(generation_, sequences.mapping_changes);
		sync(sequences, cpu.execution_mode);
		uml::cpu::InterruptToken interrupt{};
		PublicationBoundary boundary{memory_, before_publication};
		auto &memory = before_publication ? static_cast<uml::memory::GuestAddressSpace &>(boundary) : memory_;
		const auto result = engine_.run(cpu, memory, {
			.generation = generation_,
			.instruction_budget = budget,
			.execution_context = context_,
			.interrupt = &interrupt,
			.orders_stores = orders_stores,
			.single_instruction = single,
		});
		require(darwin_uml_static_vm_execution_context_end(context_) == 0);
		return result;
	}

	/* A fresh CPU at `address` with RBX and RDX set. */
	[[nodiscard]] static x86_64::CpuState cpu_at(std::uint64_t address,
		std::uint64_t rbx = 0, std::uint64_t rdx = 0)
	{
		x86_64::CpuState cpu{};
		cpu.segment_selectors = {0, 0x33, 0x2b, 0, 0, 0};
		(void)x86_64::enter_segments(cpu);
		cpu.rip = address;
		cpu.rflags = 0x202;
		cpu.gpr(x86_64::Register::rbx) = rbx;
		cpu.gpr(x86_64::Register::rdx) = rdx;
		return cpu;
	}

	/* RAX at the block's system call, running on after the exits that leave
	 * for a store into the block. */
	[[nodiscard]] std::uint64_t to_system_call(std::uint64_t address,
		std::uint64_t rbx = 0, std::uint64_t rdx = 0)
	{
		auto cpu = cpu_at(address, rbx, rdx);
		for (unsigned dispatch = 0; dispatch < 8; ++dispatch) {
			const auto result = run(cpu);
			if (result.execution.reason == uml::cpu::ExitReason::system_call)
				return cpu.gpr(x86_64::Register::rax);
		}
		require(false, "the block never reached its system call");
		return 0;
	}

	[[nodiscard]] jit::FexEngine &engine() noexcept { return engine_; }
	[[nodiscard]] unsigned long generation() const noexcept
	{
		return generation_;
	}

private:
	unsigned long generation_;
	bool owner_;
	void *context_;
	StaticGuestMemory memory_;
	jit::FexEngine engine_;
};

void put(ScratchBacking &backing, std::size_t offset,
	std::initializer_list<std::uint8_t> bytes)
{
	std::vector<std::byte> data;
	for (const auto byte : bytes)
		data.push_back(static_cast<std::byte>(byte));
	backing.put(offset, data);
}

/* mov eax, imm32 ; syscall */
void load_return(ScratchBacking &backing, std::uint8_t value)
{
	put(backing, 0, {0xb8, value, 0x00, 0x00, 0x00, 0x0f, 0x05});
}

/* mov [rdx], bl ; syscall */
void load_writer(ScratchBacking &backing)
{
	put(backing, 0, {0x88, 0x1a, 0x0f, 0x05});
}

[[nodiscard]] bool held_at(
	const std::shared_ptr<uml::memory::MappedBacking> &backing,
	unsigned long generation, std::uint64_t address)
{
	std::vector<WriterLocation> holders;
	FrameAccounting::holders_for_testing(*backing, 0, holders);
	const auto state = uml::memory::testing::generation_state(generation);
	if (state == nullptr)
		return false;
	for (const auto &holder : holders)
		if (holder.page == address && holder.alias == state->accounting.alias)
			return true;
	return false;
}

/* A row leaves the counters that must stay 0 where it found them: no state
 * was destroyed with its locations still in the accounting, no holder
 * outlived its state, and no removal found its location missing. */
struct Clean final {
	FrameAccounting::Diagnostics start{FrameAccounting::diagnostics()};
	/* The accounting errors a row causes on purpose. */
	std::uint64_t errors{};

	~Clean()
	{
		const auto now = FrameAccounting::diagnostics();
		require(now.nonempty_state_destructions ==
			start.nonempty_state_destructions,
			"a state was destroyed without its walk");
		require(now.holder_leaks == start.holder_leaks, "a holder leaked");
		require(now.errors == start.errors + errors,
			"an accounting error was counted");
	}
};

void test_store()
{
	const Clean clean;
	constexpr std::uint64_t executable = 0x1000'0000;
	constexpr std::uint64_t alias = 0x2000'0000;
	constexpr std::uint64_t writer = 0x3000'0000;
	ScratchBacking frame{"uml-x86-jit-alias-XXXXXX", page};
	ScratchBacking code{"uml-x86-jit-alias-code-XXXXXX", page};
	load_return(frame, 1);
	load_writer(code);
	Space space{9201};
	space.map(writer, code, 0, rx, 1);
	space.map(executable, frame, 0, rx, 1);
	space.map(alias, frame, 0, rw, 0);
	const auto backing = uml::memory::testing::mapped_backing(frame.descriptor());
	require(backing != nullptr);

	require(space.to_system_call(executable) == 1);
	require(held_at(backing, space.generation(), executable),
		"the unit that compiled X did not register its frame");
	(void)space.to_system_call(writer, 2, alias + 1);
	require(space.to_system_call(executable) == 2,
		"a store through another address did not reach the compiled code");
	require(space.engine().diagnostics().registration_failures == 0);
}

/* The kernel stores into another process's page (ptrace, /proc/pid/mem,
 * process_vm_writev) and names that process's generation: the code another
 * generation compiled runs the new bytes, whatever the target's own view of
 * the frame is. The target maps it as data, maps nothing at the page, or
 * maps it as code (the control). */
void test_a_remote_kernel_write_reaches_the_compiled_code()
{
	const Clean clean;
	darwin_uml_static_vm_require_coherent_kernel_code_writes();
	constexpr std::uint64_t executable = 0x1a00'0000;
	constexpr std::uint64_t target_address = 0x2a00'0000;
	enum class View { data, absent, code };
	unsigned long generation = 9250;
	/* Every view is run, so one run names each that fails. */
	unsigned failed = 0;
	for (const auto view : {View::data, View::absent, View::code}) {
		const char *name = view == View::data ? "data view" :
			view == View::absent ? "page the target does not map" :
			"code view";
		ScratchBacking frame{"uml-x86-jit-alias-remote-XXXXXX", page};
		load_return(frame, 1);
		Space reader{generation++};
		Space target{generation++};
		reader.map(executable, frame, 0, rx, 1);
		if (view == View::data)
			target.map(target_address, frame, 0, rw, 0);
		else if (view == View::code)
			target.map(target_address, frame, 0, rx, 1);
		require(reader.to_system_call(executable) == 1);
		load_return(frame, 2);
		require(darwin_uml_static_vm_invalidate_code_generation(
			target.generation(), target_address, page) == 0);
		if (reader.to_system_call(executable) != 2) {
			std::fprintf(stderr, "a remote write into a %s did not reach "
				"the compiled code\n", name);
			++failed;
		}
	}
	require(failed == 0, "a remote kernel write left compiled code running");
}

/* The kernel pins a frame to write it and names it. Between the pin and the
 * write the target replaces what is mapped at the address with another frame,
 * so the call meets a page that is not the frame written, and the code compiled
 * from the frame written must still hear of the write. The reader runs once
 * more after the replacement, so no publication of the replacement can account
 * for what it hears. */
void test_a_remote_write_after_the_target_remapped()
{
	const Clean clean;
	darwin_uml_static_vm_require_coherent_kernel_code_writes();
	constexpr std::uint64_t executable = 0x1b00'0000;
	constexpr std::uint64_t target_address = 0x2b00'0000;
	enum class Replacement { data, code };
	unsigned long generation = 9350;
	unsigned failed = 0;
	for (const auto replacement : {Replacement::data, Replacement::code}) {
		const char *name = replacement == Replacement::data ?
			"a data view of another frame" : "a code view of another frame";
		ScratchBacking pinned{"uml-x86-jit-alias-remap-p-XXXXXX", page};
		ScratchBacking other{"uml-x86-jit-alias-remap-o-XXXXXX", page};
		load_return(pinned, 1);
		load_return(other, 3);
		Space reader{generation++};
		Space target{generation++};
		reader.map(executable, pinned, 0, rx, 1);
		target.map(target_address, pinned, 0, rw, 0);
		require(reader.to_system_call(executable) == 1);
		/* The pin, then the replacement. */
		target.unmap(target_address);
		if (replacement == Replacement::data)
			target.map(target_address, other, 0, rw, 0);
		else
			target.map(target_address, other, 0, rx, 1);
		require(reader.to_system_call(executable) == 1);
		/* The store reaches the pinned frame, which the call names. */
		load_return(pinned, 2);
		require(darwin_uml_static_vm_invalidate_code_frame(
			target.generation(), target_address, page, pinned.descriptor(),
			0) == 0);
		if (reader.to_system_call(executable) != 2) {
			std::fprintf(stderr, "a remote write after the target replaced "
				"its mapping with %s did not reach the compiled code\n",
				name);
			++failed;
		}
	}
	require(failed == 0, "a remote write after a remap left compiled code "
		"running");
}

void test_running_block()
{
	const Clean clean;
	constexpr std::uint64_t executable = 0x1100'0000;
	constexpr std::uint64_t alias = 0x2100'0000;
	ScratchBacking frame{"uml-x86-jit-running-XXXXXX", page};
	/* mov [rdx], bl ; mov eax, imm32 ; syscall */
	put(frame, 0, {0x88, 0x1a, 0xb8, 0x01, 0x00, 0x00, 0x00, 0x0f, 0x05});
	Space space{9202};
	space.map(executable, frame, 0, rx, 1);
	space.map(alias, frame, 0, rw, 0);
	require(space.to_system_call(executable, 1, alias + 3) == 1);
	require(space.to_system_call(executable, 2, alias + 3) == 2,
		"the running unit ran its old bytes after a store through W");
}

void test_decoder_range()
{
	const Clean clean;
	constexpr std::uint64_t executable = 0x1200'0000;
	ScratchBacking frame{"uml-x86-jit-range-XXXXXX", page};
	ScratchBacking other{"uml-x86-jit-range-other-XXXXXX", page};
	load_return(frame, 3);
	load_return(other, 4);
	Space space{9203};
	space.map(executable, frame, 0, rx, 1);
	uml::memory::testing::generation_state(space.generation())
		->filter_mapping_code_changes_for_testing = true;
	const auto backing = uml::memory::testing::mapped_backing(frame.descriptor());
	require(backing != nullptr);
	require(space.to_system_call(executable) == 3);
	const auto first = space.engine().diagnostics().frame_registrations;
	require(first >= 1 && held_at(backing, space.generation(), executable));
	/* Compiled again with nothing changed, it asks no more. */
	require(space.to_system_call(executable) == 3);
	require(space.engine().diagnostics().frame_registrations == first,
		"an unchanged page registered its frame again");
	/* The page goes and comes back as another frame: its holder is removed,
	 * and the next compile asks for the page again and registers the new
	 * frame before it reads a byte of it. A decoder range that survived the
	 * unmap would run the old bytes. */
	space.unmap(executable);
	require(!held_at(backing, space.generation(), executable),
		"the unmap left the page's holder");
	space.map(executable, other, 0, rx, 1);
	const auto replacement =
		uml::memory::testing::mapped_backing(other.descriptor());
	require(replacement != nullptr);
	require(!held_at(replacement, space.generation(), executable),
		"a mapping registered a frame nobody compiled");
	require(space.to_system_call(executable) == 4,
		"a decoder range survived the page being replaced");
	require(space.engine().diagnostics().frame_registrations == first + 1,
		"a page mapped back was compiled without registering its frame");
	require(held_at(replacement, space.generation(), executable),
		"the replacement frame was compiled without a holder");
	require(!held_at(backing, space.generation(), executable),
		"the old frame was registered again");
}

/* E12: an instruction that spans the end of a page is decoded from two
 * frames, and the unit registers both before the decoder reads a byte of
 * them: a store through an alias of the second frame reaches the compiled
 * unit. The instruction is `mov eax, imm32` with its last two immediate bytes
 * on the second page. */
void test_decoder_across_two_pages()
{
	const Clean clean;
	constexpr std::uint64_t executable = 0x1800'0000;
	constexpr std::uint64_t alias = 0x2800'0000;
	constexpr std::uint64_t writer = 0x3800'0000;
	ScratchBacking first{"uml-x86-jit-span-first-XXXXXX", page};
	ScratchBacking second{"uml-x86-jit-span-second-XXXXXX", page};
	ScratchBacking code{"uml-x86-jit-span-code-XXXXXX", page};
	/* 0xffd: mov eax, imm32 (b8 01 00 | 00 00) ; syscall */
	put(first, 0xffd, {0xb8, 0x01, 0x00});
	put(second, 0, {0x00, 0x00, 0x0f, 0x05});
	load_writer(code);
	Space space{9210};
	space.map(writer, code, 0, rx, 1);
	space.map(executable, first, 0, rx, 1);
	space.map(executable + page, second, 0, rx, 1);
	space.map(alias, second, 0, rw, 0);
	const auto first_backing =
		uml::memory::testing::mapped_backing(first.descriptor());
	const auto second_backing =
		uml::memory::testing::mapped_backing(second.descriptor());
	require(first_backing != nullptr && second_backing != nullptr);
	require(space.to_system_call(executable + 0xffd) == 1);
	require(held_at(first_backing, space.generation(), executable),
		"the first page of a spanning instruction was decoded unregistered");
	require(held_at(second_backing, space.generation(), executable + page),
		"the second page of a spanning instruction was decoded unregistered");
	/* The byte at the start of the second page becomes the immediate's
	 * third byte. */
	(void)space.to_system_call(writer, 2, alias);
	require(space.to_system_call(executable + 0xffd) == 0x2'0001,
		"a store through the second frame's alias did not reach the unit");
	require(space.engine().diagnostics().registration_failures == 0);
}

/* Holds each registering thread at the point it records a holder, until the
 * other has reached it too, so that both are inside the registration (and so
 * inside the engine) when either one retires the writers' translations. */
std::atomic<unsigned> registering{0};
thread_local bool hold_at_registration = false;

void wait_for_the_other_registration(
	uml::memory::testing::AllocationSite site) noexcept
{
	using namespace std::chrono_literals;
	if (site != uml::memory::testing::AllocationSite::holders ||
	    !hold_at_registration)
		return;
	hold_at_registration = false;
	registering.fetch_add(1, std::memory_order_acq_rel);
	const auto deadline = std::chrono::steady_clock::now() + 3s;
	while (registering.load(std::memory_order_acquire) < 2 &&
	       std::chrono::steady_clock::now() < deadline)
		std::this_thread::yield();
}

/* NF-1: two vCPUs of one generation compile frames that each owe a writer's
 * write translation, at the same moment. A registration waits for the
 * participants inside the engine, so a vCPU that waits with its own epoch odd
 * is waited for by the other, and both come back at the deadline with the
 * page unsettled. Both must settle at once and neither record a stuck
 * participant. */
void test_two_spaces_registering_owed_frames()
{
	const Clean clean;
	namespace testing = uml::memory::testing;
	using namespace std::chrono_literals;
	constexpr unsigned long generation = 9211;
	constexpr std::uint64_t executable_a = 0x1900'0000;
	constexpr std::uint64_t alias_a = 0x2900'0000;
	constexpr std::uint64_t executable_b = 0x1a00'0000;
	constexpr std::uint64_t alias_b = 0x2a00'0000;
	ScratchBacking frame_a{"uml-x86-jit-twin-a-XXXXXX", page};
	ScratchBacking frame_b{"uml-x86-jit-twin-b-XXXXXX", page};
	load_return(frame_a, 1);
	load_return(frame_b, 2);
	Space first{generation};
	Space second{generation, false};
	first.map(executable_a, frame_a, 0, rx, 1);
	first.map(alias_a, frame_a, 0, rw, 0);
	first.map(executable_b, frame_b, 0, rx, 1);
	first.map(alias_b, frame_b, 0, rw, 0);

	registering.store(0);
	testing::set_allocation_observer(&wait_for_the_other_registration);
	std::uint64_t result_a = 0;
	std::uint64_t result_b = 0;
	const auto start = std::chrono::steady_clock::now();
	std::thread thread_a{[&] {
		hold_at_registration = true;
		result_a = first.to_system_call(executable_a);
	}};
	std::thread thread_b{[&] {
		hold_at_registration = true;
		result_b = second.to_system_call(executable_b);
	}};
	thread_a.join();
	thread_b.join();
	const auto elapsed = std::chrono::steady_clock::now() - start;
	testing::set_allocation_observer(nullptr);
	require(registering.load() == 2, "the two registrations did not overlap");
	require(result_a == 1 && result_b == 2);
	require(elapsed < 600ms,
		"two vCPUs registering owed frames waited for each other");
	for (auto *space : {&first, &second}) {
		const auto &diagnostics = space->engine().diagnostics();
		require(diagnostics.escalation_invalidations == 0,
			"a registration left a participant counted stuck");
		require(diagnostics.registration_failures == 0);
	}
}

/* The retire-all sentinel at the JIT's own callback: a frame whose writers
 * are not known is registered with every write translation of every
 * participant retired, and the JIT retires its own through the callback
 * `retire_all_and_wait` calls with `all_pages`. W's store entry, filled before
 * the frame had a holder (so that it publishes nothing), is the one entry
 * that can only go that way: a store through W after the registration must
 * reach the unit at X. */
void test_retire_all_reaches_the_jit_callback()
{
	Clean clean;
	constexpr std::uint64_t executable = 0x1b00'0000;
	/* A different TLB index from the unit's, so that only the retire-all can
	 * retire W's entry. */
	constexpr std::uint64_t alias = 0x2b00'5000;
	constexpr std::uint64_t writer = 0x3b00'0000;
	ScratchBacking frame{"uml-x86-jit-all-XXXXXX", page};
	ScratchBacking code{"uml-x86-jit-all-code-XXXXXX", page};
	load_return(frame, 1);
	load_writer(code);
	Space space{9212};
	space.map(writer, code, 0, rx, 1);
	space.map(executable, frame, 0, rx, 1);
	space.map(alias, frame, 0, rw, 0);
	const auto backing = uml::memory::testing::mapped_backing(frame.descriptor());
	require(backing != nullptr);

	/* W's entry is filled while the frame has no holder. */
	(void)space.to_system_call(writer, 1, alias + 1);
	/* The writers of the frame are no longer known (an accounting error the
	 * row causes). */
	clean.errors = 1;
	FrameAccounting::remove_writer(*backing, 0, {777'777, alias});

	require(space.to_system_call(executable) == 1);
	require(held_at(backing, space.generation(), executable));
	(void)space.to_system_call(writer, 2, alias + 1);
	require(space.to_system_call(executable) == 2,
		"the JIT did not retire its write translations for the retire-all "
		"sentinel");
}

/* E7: a store through W into a unit that other units link to reaches the
 * link: the units W -> A -> B run within one dispatch chain, and B's frame
 * is rewritten through W by the first of them. */
void test_links_follow_alias_stores()
{
	const Clean clean;
	constexpr std::uint64_t a = 0x1600'0000;
	constexpr std::uint64_t b = a + 0x1000;
	constexpr std::uint64_t w = a + 0x2000;
	constexpr std::uint64_t alias = 0x2600'0000;
	ScratchBacking frame_a{"uml-x86-jit-link-a-XXXXXX", page};
	ScratchBacking frame_b{"uml-x86-jit-link-b-XXXXXX", page};
	ScratchBacking frame_w{"uml-x86-jit-link-w-XXXXXX", page};
	/* jmp B */
	put(frame_a, 0, {0xe9, 0xfb, 0x0f, 0x00, 0x00});
	load_return(frame_b, 1);
	/* mov [rdx], bl ; jmp A */
	put(frame_w, 0, {0x88, 0x1a, 0xe9, 0xf9, 0xdf, 0xff, 0xff});
	Space space{9206};
	space.map(w, frame_w, 0, rx, 1);
	space.map(a, frame_a, 0, rx, 1);
	space.map(b, frame_b, 0, rx, 1);
	space.map(alias, frame_b, 0, rw, 0);
	for (unsigned round = 0; round < 4; ++round)
		require(space.to_system_call(w, 1, alias + 1) == 1);
	require(space.to_system_call(w, 2, alias + 1) == 2,
		"a store through W did not reach a unit another unit links to");
	/* Past B's code: the units keep running as they did. (FEXCore asks for a
	 * page again after any range invalidation, so the registrations do not
	 * say whether a unit was compiled again; the gadget row counts those.) */
	require(space.to_system_call(w, 9, alias + 0x400) == 2);
}

/* E7, the case the explicit cooling of the writer's own units catches: one
 * dispatch, with no hand-over between, stores through W into a unit it has
 * already compiled and linked to, and branches into it again. The unit P
 * stores CL through W over the immediate of X's `mov eax, imm32`, then jumps
 * to X, which counts and jumps back once:
 *
 *	P:	88 0a			mov %cl, (%rdx)
 *		e9 rel32		jmp X
 *	X:	b8 00 00 00 00		mov $0, %eax	(immediate patched)
 *		ff c1			inc %ecx
 *		83 f9 02		cmp $2, %ecx
 *		0f 8c rel32		jl P
 *		0f 05			syscall
 *
 * The second round stores 1, and the second run of X must see it. The
 * ring record the store makes is applied at the next hand-over, which this
 * dispatch does not reach. */
void test_a_store_then_a_branch_into_a_linked_unit_in_one_dispatch()
{
	const Clean clean;
	constexpr std::uint64_t p = 0x3c00'0000;
	constexpr std::uint64_t x = 0x1c00'0000;
	constexpr std::uint64_t alias = 0x2c00'0000;
	ScratchBacking frame_p{"uml-x86-jit-loop-p-XXXXXX", page};
	ScratchBacking frame_x{"uml-x86-jit-loop-x-XXXXXX", page};
	const auto rel32 = [](std::uint64_t from, std::uint64_t to) {
		const auto delta = static_cast<std::int32_t>(to - from);
		return std::array<std::uint8_t, 4>{
			static_cast<std::uint8_t>(delta), static_cast<std::uint8_t>(delta >> 8),
			static_cast<std::uint8_t>(delta >> 16), static_cast<std::uint8_t>(delta >> 24)};
	};
	const auto to_x = rel32(p + 7, x);
	put(frame_p, 0, {0x88, 0x0a, 0xe9, to_x[0], to_x[1], to_x[2], to_x[3]});
	const auto to_p = rel32(x + 16, p);
	put(frame_x, 0, {0xb8, 0x00, 0x00, 0x00, 0x00, 0xff, 0xc1, 0x83, 0xf9, 0x02,
		0x0f, 0x8c, to_p[0], to_p[1], to_p[2], to_p[3], 0x0f, 0x05});
	Space space{9213};
	space.map(p, frame_p, 0, rx, 1);
	space.map(x, frame_x, 0, rx, 1);
	space.map(alias, frame_x, 0, rw, 0);
	auto cpu = Space::cpu_at(p, 0, alias + 1);
	const auto result = space.run(cpu);
	require(result.execution.reason == uml::cpu::ExitReason::system_call,
		"the loop did not reach its system call in one dispatch");
	require(cpu.gpr(x86_64::Register::rax) == 1,
		"a branch into a linked unit ran the code a store through W had "
		"replaced in the same dispatch");
}

/* E4j: a participant of another generation stays inside the engine while
 * this space compiles a frame it writes: the space drops the frame's code at
 * each hand-over until the participant has left, and then once more. */
void test_a_stuck_writer_of_another_generation_drops_the_code()
{
	using namespace std::chrono_literals;
	const Clean clean;
	constexpr std::uint64_t executable = 0x1700'0000;
	constexpr std::uint64_t alias = 0x2700'0000;
	constexpr unsigned long writer_generation = 9402;
	ScratchBacking frame{"uml-x86-jit-stuck-XXXXXX", page};
	load_return(frame, 1);
	/* Another address space writes the frame through its own mapping, and a
	 * vCPU of it stays inside the engine. */
	Space other{writer_generation};
	other.map(alias, frame, 0, rw, 0);
	const auto registry = uml::cpu::x86_64::CodePageRegistry::acquire(
		writer_generation, {.slice = 10ms, .slices = 2});
	uml::cpu::x86_64::CodePageRegistry::Participant stuck;
	registry->join(stuck);
	stuck.engine_epoch.store(1, std::memory_order_release);

	Space space{9401};
	space.map(executable, frame, 0, rx, 1);
	require(space.to_system_call(executable) == 1);
	const auto compiled = space.engine().diagnostics().escalation_invalidations;
	require(space.to_system_call(executable) == 1);
	require(space.engine().diagnostics().escalation_invalidations == compiled + 1,
		"a hand-over did not drop the code that depends on a stuck participant");
	/* The participant leaves the engine: the next hand-over drops the code
	 * once more, and the record with it. */
	stuck.engine_epoch.store(2, std::memory_order_release);
	require(space.to_system_call(executable) == 1);
	require(space.engine().diagnostics().escalation_invalidations == compiled + 2,
		"the hand-over after the participant left did not drop the code once");
	require(space.to_system_call(executable) == 1);
	require(space.engine().diagnostics().escalation_invalidations == compiled + 2,
		"the record of a participant that left was kept");
	registry->leave(stuck);
}

/* With the reader's registry allocation refused, a sibling joins and writes
 * the immediate through the same mapping. The old translation, if kept,
 * would survive: this store finds neither a registry count nor another frame
 * location to publish to. The reader retries with the registry now available. */
void test_without_a_registry()
{
	const Clean clean;
	constexpr unsigned long generation = 9205;
	constexpr std::uint64_t executable = 0x1500'0000;
	constexpr std::uint64_t writer_pc = executable + page;
	constexpr std::size_t page_counts = std::size_t{1} << 18;
	ScratchBacking frame{"uml-x86-jit-bare-XXXXXX", page};
	ScratchBacking code{"uml-x86-jit-bare-code-XXXXXX", page};
	load_return(frame, 1);
	load_writer(code);
	Space reader{generation};
	Space writer{generation, false};
	reader.map(executable, frame, 0, rw | PROT_EXEC, 1);
	reader.map(writer_pc, code, 0, rx, 1);

	failing_array_size.store(page_counts);
	auto cpu = Space::cpu_at(executable);
	const auto first = reader.run(cpu);
	require(failing_array_size.load() == 0 &&
		x86_64::CodePageRegistry::find(generation) == nullptr,
		"the registry allocation was not refused");
	const auto state = uml::memory::testing::generation_state(generation);
	const auto before = state->code_changes.load();
	(void)writer.to_system_call(writer_pc, 2, executable + 1);
	require(x86_64::CodePageRegistry::find(generation) != nullptr);
	require(state->code_changes.load() == before, "the same-location store published");
	require(reader.to_system_call(executable) == 2,
		"the registryless reader kept the immediate that the sibling overwrote");
	require(first.execution.reason == uml::cpu::ExitReason::memory_fault &&
		first.execution.retired_instructions == 0,
		"the reader ran guest code before its registry hold");
}

void test_replaying_a_whole_page()
{
	const Clean clean;
	constexpr unsigned long generation = 9216;
	constexpr std::uint64_t executable = 0x1500'0000;
	constexpr std::uint64_t cold = executable + page;
	ScratchBacking frame{"uml-x86-jit-whole-range-XXXXXX", 2 * page};
	load_return(frame, 1);
	Space space{generation};
	space.map(executable, frame, 0, rx, 1);
	space.map(cold, frame, 1, rx, 1);
	require(space.to_system_call(executable) == 1);

	auto &engine = space.engine();
	std::uint64_t mapping = 0, code = 0;
	const auto mode = x86_64::ExecutionMode::long64;
	require(engine.consumed_sequences(generation, mode, mapping, code));
	const jit::GuestRange ranges[] = {{cold, page}, {executable, page}};
	const auto before = engine.diagnostics().replayed_code_ranges;
	load_return(frame, 2);
	engine.apply_changes(generation, mode,
		{.mapping_sequence = mapping, .code_sequence = code,
			.code_ranges = ranges}, false);
	require(engine.diagnostics().replayed_code_ranges == before + 1,
		"whole-page replay did not skip exactly the uncached page");
	require(space.to_system_call(executable) == 2,
		"whole-page replay missed a cached page");
}

void test_replaying_with_an_incomplete_page_index()
{
	const Clean clean;
	constexpr unsigned long generation = 9217;
	constexpr std::uint64_t warm = 0x1500'0000;
	constexpr std::uint64_t executable = warm + page;
	ScratchBacking frame{"uml-x86-jit-incomplete-XXXXXX", page};
	ScratchBacking other{"uml-x86-jit-incomplete-replacement-XXXXXX", page};
	load_return(frame, 1);
	load_return(other, 2);
	Space space{generation};
	space.map(warm, frame, 0, rx, 1);
	space.map(executable, frame, 0, rx, 1);
	uml::memory::testing::generation_state(generation)
		->filter_mapping_code_changes_for_testing = true;
	require(space.to_system_call(warm) == 1);

	const auto tracked = space.engine().code_page_storage().space_pages;
	failing_scalar_size = sizeof(void *) + sizeof(std::size_t) + sizeof(std::uint64_t);
	require(space.to_system_call(executable) == 1);
	require(failing_scalar_size == 0 &&
		space.engine().code_page_storage().space_pages == tracked,
		"the JIT's local page insertion did not fail");
	const auto registry = x86_64::CodePageRegistry::find(generation);
	require(registry && registry->holds(executable), "no working registry hold");
	space.map(executable, other, 0, rx, 1);
	require(space.to_system_call(executable) == 2,
		"whole-page replay skipped a translation missing from the local index");
}

/* A vCPU further behind than the history names ranges, from the address space
 * through the runtime's hand-over into the engine: the page written runs its
 * new bytes, and the page that was not keeps its translation, which is why the
 * bytes changed under it without a publication still do not run. */
void test_a_lost_history_drops_only_the_changed_pages()
{
	const Clean clean;
	darwin_uml_static_vm_require_coherent_kernel_code_writes();
	constexpr unsigned long generation = 9230;
	constexpr std::uint64_t written = 0x1500'0000;
	constexpr std::uint64_t kept = written + page;
	constexpr std::uint64_t elsewhere = 0x7000'0000;
	ScratchBacking frame{"uml-x86-jit-lost-XXXXXX", page};
	ScratchBacking other{"uml-x86-jit-lost-other-XXXXXX", page};
	load_return(frame, 1);
	load_return(other, 3);
	Space space{generation};
	space.map(written, frame, 0, rx, 1);
	space.map(kept, other, 0, rx, 1);
	require(darwin_uml_static_vm_activate(generation) == 0);
	/* Past the changes below which the history marks no page. */
	space.overrun_history(elsewhere);
	require(space.to_system_call(written) == 1);
	require(space.to_system_call(kept) == 3);
	const auto before = space.engine().diagnostics();

	const std::uint8_t two = 2;
	require(darwin_uml_static_vm_copy_from_buffer(written + 1, &two,
		sizeof two) == 0);
	load_return(other, 4);
	space.overrun_history(elsewhere);
	require(space.to_system_call(written) == 2,
		"the page written ran its old code");
	require(space.to_system_call(kept) == 3,
		"a page that did not change was translated again");
	const auto after = space.engine().diagnostics();
	require(after.selective_drops == before.selective_drops + 1 &&
		after.selective_pages_dropped == before.selective_pages_dropped + 1 &&
		after.selective_pages_kept == before.selective_pages_kept + 1 &&
		after.whole_drops_unknown == before.whole_drops_unknown &&
		after.whole_drops_broad == before.whole_drops_broad,
		"the hand-over was not a selective drop");
}

/* A page the engine holds code for and could not note leaves it unable to ask
 * about its pages, so everything goes. */
void test_a_lost_history_with_an_incomplete_page_index()
{
	const Clean clean;
	darwin_uml_static_vm_require_coherent_kernel_code_writes();
	constexpr unsigned long generation = 9231;
	constexpr std::uint64_t first = 0x1500'0000;
	constexpr std::uint64_t second = first + page;
	constexpr std::uint64_t unnoted = first + 2 * page;
	constexpr std::uint64_t elsewhere = 0x7000'0000;
	ScratchBacking frame{"uml-x86-jit-unnoted-XXXXXX", 3 * page};
	for (std::uint8_t at = 0; at < 3; ++at)
		put(frame, at * page, {0xb8, static_cast<std::uint8_t>(at + 1), 0x00,
			0x00, 0x00, 0x0f, 0x05});
	Space space{generation};
	for (std::uint64_t at = 0; at < 3; ++at)
		space.map(first + at * page, frame, at, rx, 1);
	require(darwin_uml_static_vm_activate(generation) == 0);
	space.overrun_history(elsewhere);
	require(space.to_system_call(first) == 1);
	require(space.to_system_call(second) == 2);
	const auto tracked = space.engine().code_page_storage().space_pages;
	failing_scalar_size = sizeof(void *) + sizeof(std::size_t) +
		sizeof(std::uint64_t);
	require(space.to_system_call(unnoted) == 3);
	require(failing_scalar_size == 0 &&
		space.engine().code_page_storage().space_pages == tracked,
		"the JIT's local page insertion did not fail");
	const auto before = space.engine().diagnostics();

	const std::uint8_t changed = 9;
	require(darwin_uml_static_vm_copy_from_buffer(unnoted + 1, &changed,
		sizeof changed) == 0);
	space.overrun_history(elsewhere);
	require(space.to_system_call(unnoted) == 9,
		"a page missing from the index ran its old code");
	const auto after = space.engine().diagnostics();
	require(after.whole_drops_unknown == before.whole_drops_unknown + 1 &&
		after.selective_drops == before.selective_drops);
}

/* The history is asked nothing about a space that holds nothing for want of a
 * registry, and everything goes when the question cannot be put for want of
 * memory. */
struct Question final {
	unsigned asked{};

	static int ask(void *context, std::uint64_t, const std::uint64_t *,
		std::size_t count, std::uint8_t *changed)
	{
		++static_cast<Question *>(context)->asked;
		std::fill_n(changed, count, std::uint8_t{0});
		return 0;
	}
};

void hand_over_a_lost_history(jit::FexEngine &engine, unsigned long generation,
	Question &question)
{
	std::uint64_t mapping = 0;
	std::uint64_t code = 0;
	const auto mode = x86_64::ExecutionMode::long64;
	require(engine.consumed_sequences(generation, mode, mapping, code));
	engine.apply_changes(generation, mode,
		{.mapping_sequence = mapping, .code_sequence = code + 1,
			.code_history_lost = true, .changed_pages = &Question::ask,
			.changed_pages_context = &question},
		false);
}

void test_a_lost_history_without_a_registry()
{
	const Clean clean;
	constexpr unsigned long generation = 9232;
	constexpr std::uint64_t executable = 0x1500'0000;
	constexpr std::size_t page_counts = std::size_t{1} << 18;
	ScratchBacking frame{"uml-x86-jit-unheld-XXXXXX", page};
	load_return(frame, 1);
	Space space{generation};
	space.map(executable, frame, 0, rx, 1);
	failing_array_size.store(page_counts);
	auto cpu = Space::cpu_at(executable);
	require(space.run(cpu).execution.reason ==
		uml::cpu::ExitReason::memory_fault);
	require(failing_array_size.load() == 0);
	Question question;
	hand_over_a_lost_history(space.engine(), generation, question);
	require(question.asked == 0, "a space with no registry asked about pages");
	require(space.to_system_call(executable) == 1);
}

void test_a_lost_history_with_no_memory_for_the_question()
{
	const Clean clean;
	constexpr unsigned long generation = 9233;
	constexpr std::uint64_t first = 0x1500'0000;
	constexpr std::uint64_t second = first + page;
	ScratchBacking frame{"uml-x86-jit-refused-XXXXXX", 2 * page};
	load_return(frame, 1);
	put(frame, page, {0xb8, 0x02, 0x00, 0x00, 0x00, 0x0f, 0x05});
	Space space{generation};
	space.map(first, frame, 0, rx, 1);
	space.map(second, frame, 1, rx, 1);
	require(space.to_system_call(first) == 1);
	require(space.to_system_call(second) == 2);
	const auto before = space.engine().diagnostics();
	load_return(frame, 7);
	Question question;
	/* The two page addresses the question is put about. */
	failing_scalar_size = 2 * sizeof(std::uint64_t);
	hand_over_a_lost_history(space.engine(), generation, question);
	require(failing_scalar_size == 0 && question.asked == 0,
		"the question's memory was not refused");
	require(space.engine().diagnostics().whole_drops_unknown ==
		before.whole_drops_unknown + 1);
	require(space.to_system_call(first) == 7,
		"code survived a history that could not be asked about");
}

/* Fails every registration that reaches the holder list, as memory that
 * stays exhausted would. */
void fail_every_holder_list(uml::memory::testing::AllocationSite site) noexcept
{
	if (site == uml::memory::testing::AllocationSite::holders)
		uml::memory::testing::fail_next_allocation(site);
}

void test_registration_failure()
{
	const Clean clean;
	namespace testing = uml::memory::testing;
	constexpr std::uint64_t executable = 0x1300'0000;
	ScratchBacking frame{"uml-x86-jit-failure-XXXXXX", page};
	load_return(frame, 5);
	Space space{9204};
	space.map(executable, frame, 0, rx, 1);
	const auto backing = testing::mapped_backing(frame.descriptor());
	require(backing != nullptr);

	/* One failure: the fetch fault the kernel resolves, nothing retired. */
	auto cpu = Space::cpu_at(executable);
	testing::fail_allocation_at(testing::AllocationSite::holders, 1);
	auto result = space.run(cpu);
	testing::clear_allocation_failure();
	require(result.execution.reason == uml::cpu::ExitReason::memory_fault &&
		result.execution.fault.access == uml::memory::MemoryAccess::execute,
		"a failed registration did not report a fetch fault");
	require(result.execution.retired_instructions == 0 &&
		cpu.rip == executable, "a failed registration retired an instruction");
	/* FEXCore asks for the page again as it reports the fault, and that
	 * query registers it: a holder without code is no harm. */
	require(space.engine().diagnostics().registration_failures == 1);
	/* The kernel resumes the instruction; the registration now succeeds. */
	require(space.to_system_call(executable) == 5);
	require(space.engine().diagnostics().consecutive_registration_failures == 0,
		"a registration that succeeded left the failures counted");
	require(held_at(backing, space.generation(), executable));

	/* Failures in a row end the space. */
	ScratchBacking other{"uml-x86-jit-limit-XXXXXX", page};
	load_return(other, 6);
	constexpr std::uint64_t unlucky = 0x1400'0000;
	space.map(unlucky, other, 0, rx, 1);
	auto again = Space::cpu_at(unlucky);
	bool fatal = false;
	testing::set_allocation_observer(&fail_every_holder_list);
	testing::fail_next_allocation(testing::AllocationSite::holders);
	for (unsigned attempt = 0; attempt < jit::FexEngine::registration_failure_limit + 2;
		++attempt) {
		const auto outcome = space.run(again);
		if (outcome.execution.reason == uml::cpu::ExitReason::fatal) {
			fatal = true;
			break;
		}
		require(outcome.execution.reason == uml::cpu::ExitReason::memory_fault);
	}
	testing::set_allocation_observer(nullptr);
	testing::clear_allocation_failure();
	require(fatal, "the failures in a row did not end the space");
	require(space.engine().diagnostics().failed_spaces == 1);
	require(space.engine().diagnostics().registration_failures ==
		1 + jit::FexEngine::registration_failure_limit);
}

void test_translated_code_store()
{
	using namespace std::chrono_literals;
	using uml::cpu::ExitReason;
	const Clean clean;
	constexpr std::uint64_t source = 0x1800'0000;
	constexpr std::uint64_t destination = 0x1900'0000;
	constexpr std::uint64_t alias = 0x2900'0000;
	constexpr std::uint64_t stack = 0x3900'0000;
	ScratchBacking original{"uml-translated-source-XXXXXX", page};
	ScratchBacking target{"uml-translated-target-XXXXXX", page};
	ScratchBacking stack_frame{"uml-translated-stack-XXXXXX", page};
	for (auto *backing : {&original, &target}) {
		put(*backing, 0, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
			0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90});
		// LEA across the prefix, a relative call and return, then SYSCALL.
		put(*backing, 16, {0x48, 0x8d, 0x05, 9, 0, 0, 0, 0xe8, 4, 0, 0, 0,
			0x0f, 0x05, 0x90, 0x90, 0xc3});
	}
	const auto run = [&](Space &space, std::uint64_t pc, unsigned displacement) {
		auto cpu = Space::cpu_at(pc);
		cpu.gpr(x86_64::Register::rsp) = stack + page - 16;
		const auto output = space.run(cpu).execution;
		require(output.reason == ExitReason::system_call && output.retired_instructions == 20,
			"shifted call and return did not reach the expected exit");
		require(cpu.gpr(x86_64::Register::rax) == pc + displacement, "shifted RIP-relative address is wrong");
	};
	/* The counts the session record reads, as the run goes. */
	const auto counts = [] { return uml::platform::x86JitReading().figures; };
	const auto start = counts();
	jit::TranslatedCodeStore store;
	{
		Space producer{9501, true, &store};
		producer.map(source, original, 0, rx, 1);
		producer.map(stack, stack_frame, 0, rw, 0);
		run(producer, source, 32);
	}
	const auto produced = counts();
	require(produced.made > start.made && produced.placed == start.placed,
		"the producer's units were not counted as made");
	Space reader{9502, true, &store};
	reader.map(destination, target, 0, rx, 1);
	reader.map(stack, stack_frame, 0, rw, 0);
#if UML_X86_TRANSLATED_CODE_REFERENCE
	const auto before = UmlX86CodeStoreChecked();
#endif
	run(reader, destination, 32);
	require(reader.engine().diagnostics().translated_code_placements != 0,
		"the shifted destination executed without placing stored code");
	/* The reader needs the producer's units, each placed or made. */
	require(counts().placed - produced.placed ==
				reader.engine().diagnostics().translated_code_placements &&
			counts().placed - produced.placed + counts().made - produced.made ==
				produced.made - start.made,
		"the reader's units were not counted as placed or made");
#if UML_X86_TRANSLATED_CODE_REFERENCE
	require(UmlX86CodeStoreChecked() > before, "shifted copy never reached the oracle");
#endif
	reader.unmap(destination);
	reader.map(destination, target, 0, PROT_READ, 0);
	auto denied = Space::cpu_at(destination);
	const auto failure = reader.run(denied).execution;
	require(failure.reason == ExitReason::memory_fault && denied.rip == destination,
		"an executable mapping survived permission removal");
	reader.unmap(destination);
	reader.map(destination, original, 0, rx, 1);
	run(reader, destination, 32);
	reader.unmap(destination);

	Space writer{9503};
	writer.map(alias, target, 0, rw, 0);
	const auto registry = x86_64::CodePageRegistry::acquire(9503, {.slice = 10ms, .slices = 2});
	x86_64::CodePageRegistry::Participant pending;
	registry->join(pending);
	pending.engine_epoch.store(1, std::memory_order_release);
	reader.map(destination, target, 0, rx, 1);
	run(reader, destination, 32);
	const auto invalidations = reader.engine().diagnostics().escalation_invalidations;
	put(target, 19, {8});
	run(reader, destination, 31);
	require(reader.engine().diagnostics().escalation_invalidations > invalidations,
		"native code survived a pending alias write at hand-over");
	pending.engine_epoch.store(2, std::memory_order_release);
	run(reader, destination, 31);
	registry->leave(pending);
	reader.unmap(destination);
	reader.map(destination, original, 0, rx, 1);
	run(reader, destination, 32);

	failing_scalar_size = sizeof(jit::StoreScratch);
	Space no_copy{9504, true, &store};
	require(failing_scalar_size == 0, "copy-out allocation refusal was not exercised");
	no_copy.map(source, original, 0, rx, 1);
	no_copy.map(stack, stack_frame, 0, rw, 0);
	run(no_copy, source, 32);
	Space stepping{9505, true, &store};
	stepping.map(source, original, 0, rx, 1);
	auto cpu = Space::cpu_at(source);
	cpu.rflags |= 0x100;
	const auto before_step = counts();
	const auto step = stepping.run(cpu).execution;
	require(step.reason == ExitReason::single_step && step.retired_instructions == 1,
		"an uncapped template ran with TF");
	require(counts().made - before_step.made == 1 &&
			counts().placed == before_step.placed,
		"a single step was not counted as one unit made");
	require(stepping.engine().diagnostics().translated_code_placements == 0,
		"trap flag admitted a stored block");
	Space capped{9506, true, &store};
	capped.map(source, original, 0, rx, 1);
	auto cap_cpu = Space::cpu_at(source);
	const auto before_cap = counts();
	const auto cap = capped.run(cap_cpu, true).execution;
	/* The instruction, and the block after it, which is compiled before
	 * the budget ends the run. */
	require(counts().made - before_cap.made == 2 &&
			counts().placed == before_cap.placed,
		"a single instruction run was not counted as a unit made");
	require(cap.reason == ExitReason::instruction_budget && cap.retired_instructions == 1 &&
			cap_cpu.rip == source + 1 && capped.engine().diagnostics().translated_code_placements == 0,
		"an uncapped template ran in a one-instruction compile without TF");
#if UML_X86_TRANSLATED_CODE_REFERENCE
	require(UmlX86CodeStoreDifferences() == 0, "reference differences in shifted and remapped code");
#endif
	std::puts("translated code shift, remap, execute refusal, writer and allocation failure passed");
}

/* A stored unit placed at another address, and elsewhere in the code buffer
 * than it was compiled at, names the place it runs at when its budget ends,
 * when it faults and when it stores into its own page. */
void test_translated_store_places_exits()
{
	using uml::cpu::ExitReason;
	const Clean clean;
	constexpr std::uint64_t source = 0x4a00'0000;
	constexpr std::uint64_t destination = 0x4b00'0000;
	constexpr std::uint64_t stack = 0x4c00'0000;
	constexpr std::uint64_t unit = 64;
	constexpr std::uint64_t own = 128;
	ScratchBacking original{"uml-exit-source-XXXXXX", page};
	ScratchBacking target{"uml-exit-target-XXXXXX", page};
	ScratchBacking stack_frame{"uml-exit-stack-XXXXXX", page};
	for (auto *backing : {&original, &target}) {
		/* mov $7,%ecx; mov (%rbx),%eax; syscall */
		put(*backing, unit, {0xb9, 0x07, 0x00, 0x00, 0x00, 0x8b, 0x03,
			0x0f, 0x05});
		/* movb $0x22 into the next instruction's immediate;
		 * mov $0x11,%eax; syscall */
		put(*backing, own, {0xc6, 0x05, 0x01, 0x00, 0x00, 0x00, 0x22,
			0xb8, 0x11, 0x00, 0x00, 0x00, 0x0f, 0x05});
	}
	/* The reader's own way into the unit: mov $1,%edx; mov $2,%esi; jmp.
	 * Its code takes room the producer's buffer did not. */
	put(target, 0, {0xba, 0x01, 0x00, 0x00, 0x00, 0xbe, 0x02, 0x00, 0x00,
		0x00, 0xeb, unit - 12});
	constexpr int rwx = PROT_READ | PROT_WRITE | PROT_EXEC;
	jit::TranslatedCodeStore store;
	{
		Space producer{9510, true, &store};
		producer.map(source, original, 0, rwx, 1);
		producer.map(stack, stack_frame, 0, rw, 0);
		require(producer.to_system_call(source + unit, stack) == 0);
		require(producer.to_system_call(source + own) == 0x22);
	}
	Space reader{9511, true, &store};
	reader.map(destination, target, 0, rwx, 1);
	reader.map(stack, stack_frame, 0, rw, 0);
	const auto placements = [&] {
		return reader.engine().diagnostics().translated_code_placements;
	};

	auto cpu = Space::cpu_at(destination, stack);
	auto output = reader.run(cpu, false, {}, 3).execution;
	require(placements() == 1, "the unit was not placed from the store");
	require(output.reason == ExitReason::instruction_budget &&
			output.retired_instructions == 3 &&
			cpu.rip == destination + unit,
		"a placed unit left its budget at another address");

	cpu = Space::cpu_at(destination + unit);
	output = reader.run(cpu).execution;
	require(output.reason == ExitReason::memory_fault &&
			output.retired_instructions == 1 &&
			cpu.rip == destination + unit + 5,
		"a placed unit faulted at another address");

	require(reader.to_system_call(destination + own) == 0x22,
		"a placed unit's store into its own page was lost");
	require(placements() > 1, "the storing unit was not placed");
	std::puts("translated code exits at the place it runs at");
}

/* 40 90 cd 80 is inc eax, nop and int 0x80 in compatibility mode, and a nop
 * with a REX prefix and int 0x80 in 64-bit mode. The same bytes at the same
 * address are run as both, and neither mode is served the other's translation,
 * from memory or from a file of an earlier store. */
void test_translated_store_keeps_the_modes_apart()
{
	const Clean clean;
	constexpr std::uint64_t source = 0x1f00'0000;
	ScratchBacking frame{"uml-store-modes-XXXXXX", page};
	put(frame, 0, {0x40, 0x90, 0xcd, 0x80});
	std::string root = (std::filesystem::temp_directory_path() / "uml-store-modes-XXXXXX").string();
	require(::mkdtemp(root.data()) != nullptr, "no temporary folder");
	const auto run = [&](Space &space, bool compat32) {
		auto cpu = Space::cpu_at(source);
		if (compat32) {
			cpu.segment_selectors = {0x2b, 0x23, 0x2b, 0x2b, 0, 0};
			(void)x86_64::enter_segments(cpu);
		}
		require(cpu.execution_mode == (compat32 ? x86_64::ExecutionMode::compat32 :
			x86_64::ExecutionMode::long64), "the wrong mode was entered");
		cpu.gpr(x86_64::Register::rax) = 7;
		const auto output = space.run(cpu).execution;
		require(output.reason == uml::cpu::ExitReason::system_call, "int 0x80 did not leave");
		require(cpu.gpr(x86_64::Register::rax) == (compat32 ? 8U : 7U),
			"the bytes ran as the other mode's code");
	};
	unsigned long generation = 9700;
	for (const bool compat_first : {false, true}) {
		for (const bool reopen : {false, true}) {
			jit::TranslatedFilesConfig files;
			files.directory = root + (compat_first ? "/compat" : "/long") + (reopen ? "-file" : "-memory");
			arc4random_buf(files.key.data(), files.key.size());
			files.flush_interval = std::chrono::seconds{60};
			const auto open_store = [&] {
				auto store = std::make_unique<jit::TranslatedCodeStore>(reopen ? &files : nullptr);
				require(store->available(), "no store");
				if (reopen) {
					require(store->files() != nullptr, "no files");
					store->files()->wait_open();
				}
				return store;
			};
			auto store = open_store();
			{
				Space producer{generation++, true, store.get()};
				producer.map(source, frame, 0, rx, 1);
				run(producer, compat_first);
				require(producer.engine().diagnostics().translated_code_placements == 0,
					"an empty store served a translation");
			}
			if (reopen) {
				store->files()->flush();
				store.reset();
				store = open_store();
			}
			Space reader{generation++, true, store.get()};
			reader.map(source, frame, 0, rx, 1);
			run(reader, !compat_first);
			require(reader.engine().diagnostics().translated_code_placements == 0,
				"a translation of the other mode was served");
			run(reader, compat_first);
			require(reader.engine().diagnostics().translated_code_placements == 1,
				"a mode was not served its own translation");
			if (reopen) {
				const auto counts = store->files()->counts();
				require(counts.hits == 1 && counts.damaged == 0,
					"the file did not serve its own mode once");
			}
		}
	}
	std::filesystem::remove_all(root);
	std::puts("translated code of 32-bit and 64-bit programs stays apart");
}

void test_translated_store_guest_write_handover(std::string_view only = {})
{
	const Clean clean;
	using uml::cpu::ExitReason;
	darwin_uml_static_vm_require_coherent_kernel_code_writes();
	constexpr std::uint64_t source = 0x1b00'0000;
	constexpr std::uint64_t destination = 0x1c00'0000;
	constexpr std::uint64_t alias = 0x1d00'0000;
	constexpr std::uint64_t writer_pc = 0x1e00'0000;
	constexpr std::size_t immediate = 17;
	enum class Route { guest, alias, kernel_copy };
	const auto block = [](ScratchBacking &backing) {
		put(backing, 0, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
			0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
			0xb8, 1, 0, 0, 0, 0x0f, 0x05});
	};
	unsigned long generation = 9600;
	const std::array routes{std::pair{Route::guest, "guest-store"},
		std::pair{Route::alias, "alias"}, std::pair{Route::kernel_copy, "kernel-copy"}};
	unsigned passed = 0;
	for (const auto &[route, name] : routes) {
		if (!only.empty() && only != name)
			continue;
		jit::TranslatedCodeStore store;
		ScratchBacking source_frame{"uml-store-source-XXXXXX", page};
		ScratchBacking frame{"uml-store-destination-XXXXXX", page};
		ScratchBacking writer_code{"uml-store-writer-XXXXXX", page};
		block(source_frame);
		block(frame);
		load_writer(writer_code);
		put(writer_code, 32, {0x0f, 0x05});
		{
			Space producer{generation++, true, &store};
			producer.map(source, source_frame, 0, rx, 1);
			require(producer.to_system_call(source) == 1);
		}
		Space held{generation++, true, &store};
		held.map(destination, frame, 0, route == Route::guest ? rw | rx : rx, 1);
		require(held.to_system_call(destination) == 1 &&
			held.engine().diagnostics().translated_code_placements == 1,
			"handover fixture did not seed the held old block");

		const bool direct = route == Route::guest;
		std::unique_ptr<Space> writing;
		if (route != Route::kernel_copy) {
			writing = std::make_unique<Space>(direct ? held.generation() : generation++, !direct);
			writing->map(writer_pc, writer_code, 0, rx, 1);
			if (!direct)
				writing->map(alias, frame, 0, rw, 0);
			(void)writing->to_system_call(writer_pc + 32);
		}
		const auto writer = [&](std::uint8_t value) {
			std::jthread complete([&] {
				if (route == Route::kernel_copy) {
					require(darwin_uml_static_vm_activate(held.generation()) == 0);
					auto *host = static_cast<std::uint8_t *>(
						mmap(nullptr, page, rw, MAP_SHARED, frame.descriptor(), 0));
					require(host != MAP_FAILED);
					FrameAccounting::note_direct_map(host, page, frame.descriptor(), 0);
					host[immediate] = value;
					require(darwin_uml_static_vm_copy_kernel_write(destination + immediate,
						host + immediate, 1) == 0);
					FrameAccounting::note_direct_unmap(host, page);
					require(munmap(host, page) == 0);
					return;
				}
				auto cpu = Space::cpu_at(writer_pc, value,
					(direct ? destination : alias) + immediate);
				const auto result = writing->run(cpu, true).execution;
				if (result.reason != ExitReason::instruction_budget ||
				    result.retired_instructions != 1 || cpu.rip != writer_pc + 2)
					std::fprintf(stderr, "writer route %d, exit %d, retired %zu, RIP %llx\n",
						static_cast<int>(route), static_cast<int>(result.reason),
						result.retired_instructions, cpu.rip);
				require(result.reason == ExitReason::instruction_budget &&
						result.retired_instructions == 1 && cpu.rip == writer_pc + 2,
					"the writer did not stop immediately after its store");
			});
			complete.join();
		};

		Space boundary{held.generation(), false, &store};
		std::uint64_t publications{};
		auto first = Space::cpu_at(destination);
		const auto completed = boundary.run(first, false, [&] {
			++publications;
			writer(2);
		}).execution;
		require(publications == 1 && completed.reason == ExitReason::system_call &&
				first.gpr(x86_64::Register::rax) == 2 &&
				boundary.engine().diagnostics().translated_code_placements == 0,
			"a write completed between proof and publication without refusing the old copy");

		// The join orders the next dispatch after both the guest store and
		// its publication. Test both cold lookup and a warm native mapping.
		writer(3);
		Space cold{held.generation(), false, &store};
		require(cold.to_system_call(destination) == 3 &&
				cold.engine().diagnostics().translated_code_placements == 0,
			"a later dispatch admitted the stored old bytes");
		require(held.to_system_call(destination) == 3 &&
				held.engine().diagnostics().replayed_code_ranges != 0,
			"a later hand-over did not consume the writer's publication");
		std::printf("translated-store handover passed for %s\n", name);
		++passed;
	}
	require(passed == (only.empty() ? routes.size() : 1), "unknown handover route");
	if (only.empty())
		std::puts("translated-store handover passed for guest store, alias and kernel copy (3/3)");
}

} // namespace

/* The next instruction sees what a helper-shaped store wrote through W: an
 * x87 store of ten bytes, a string store, ENTER's push, SLDT, and a scalar and
 * a vector store across the end of W's page. Each writes over the `mov eax,
 * imm32 ; syscall` that follows it in the unit, at offset 64 of the frame
 * (the last four bytes of the page for the stores across it), and the system
 * call returns the value the store wrote. The unit leaves before it runs the
 * overwritten bytes, whichever form stored; the extended-state and
 * environment saves write structured bytes over everything after them, so
 * they cannot return a value and are not rows here. */
struct StoreForm final {
	const char *name;
	std::vector<std::uint8_t> code;
	std::size_t at;
	std::uint64_t expected;
	void (*prepare)(x86_64::CpuState &, std::uint64_t alias);
};

void prepare_x87(x86_64::CpuState &cpu, std::uint64_t alias)
{
	cpu.gpr(x86_64::Register::rdx) = alias + 64;
	cpu.x87_top = 0;
	cpu.x87_tag = 0xfffc;
	cpu.x87[0].significand = 0x0005'0f00'0000'02b8ULL;
	cpu.x87[0].sign_exponent = 0;
}

void prepare_string(x86_64::CpuState &cpu, std::uint64_t alias)
{
	cpu.gpr(x86_64::Register::rdi) = alias + 65;
	cpu.gpr(x86_64::Register::rcx) = 1;
	cpu.gpr(x86_64::Register::rax) = 2;
}

void prepare_enter(x86_64::CpuState &cpu, std::uint64_t alias)
{
	cpu.gpr(x86_64::Register::rsp) = alias + 64 + 8;
	cpu.gpr(x86_64::Register::rbp) = 0x0005'0f00'0000'02b8ULL;
}

void prepare_sldt(x86_64::CpuState &cpu, std::uint64_t alias)
{
	cpu.gpr(x86_64::Register::rdx) = alias + 65;
}

void prepare_across(x86_64::CpuState &cpu, std::uint64_t alias)
{
	cpu.gpr(x86_64::Register::rdx) = alias + 0xffc;
	cpu.gpr(x86_64::Register::rbx) = 0x050f'02b0ULL;
	const std::uint32_t changed = 0x050f'02b0U;
	std::memcpy(cpu.vectors[0].data(), &changed, sizeof(changed));
}

void test_helper_stores_reach_the_next_instruction()
{
	const Clean clean;
	const std::vector<StoreForm> forms{
		{"fstp tbyte", {0xdb, 0x3a}, 64, 2, prepare_x87},
		{"rep stosb", {0xf3, 0xaa}, 64, 2, prepare_string},
		{"enter", {0xc8, 0x08, 0x00, 0x00}, 64, 2, prepare_enter},
		{"sldt", {0x0f, 0x00, 0x02}, 64, 0, prepare_sldt},
		{"mov across a page", {0x48, 0x89, 0x1a}, 0xffc, 2, prepare_across},
		{"movups across a page", {0x0f, 0x11, 0x02}, 0xffc, 2, prepare_across},
	};
	unsigned long generation = 9340;
	unsigned failures = 0;
	for (const auto &form : forms) {
		constexpr std::uint64_t executable = 0x1500'0000;
		constexpr std::uint64_t alias = 0x2500'0000;
		ScratchBacking frame{"uml-x86-jit-helper-XXXXXX", page};
		ScratchBacking beyond{"uml-x86-jit-beyond-XXXXXX", page};
		std::vector<std::byte> bytes(page, std::byte{0x90});
		const std::size_t start = form.at == 64 ? 0 : 0xff0;
		std::size_t at = start;
		for (const auto byte : form.code)
			bytes[at++] = static_cast<std::byte>(byte);
		if (form.at == 64) {
			at = 64;
			for (const auto byte : {0xb8, 0x01, 0x00, 0x00, 0x00, 0x0f, 0x05})
				bytes[at++] = static_cast<std::byte>(byte);
		} else {
			at = 0xffc;
			for (const auto byte : {0xb0, 0x01, 0x0f, 0x05})
				bytes[at++] = static_cast<std::byte>(byte);
		}
		frame.put(0, bytes);
		Space space{generation++};
		space.map(executable, frame, 0, rx, 1);
		space.map(alias, frame, 0, rw, 0);
		space.map(alias + page, beyond, 0, rw, 0);
		auto cpu = Space::cpu_at(executable + start);
		form.prepare(cpu, alias);
		std::uint64_t result = ~std::uint64_t{0};
		for (unsigned dispatch = 0; dispatch < 8; ++dispatch) {
			if (space.run(cpu).execution.reason ==
				uml::cpu::ExitReason::system_call) {
				result = cpu.gpr(x86_64::Register::rax) & 0xff;
				break;
			}
		}
		if (result != form.expected) {
			std::fprintf(stderr, "%s: the unit returned %llu\n", form.name,
				static_cast<unsigned long long>(result));
			++failures;
		}
	}
	require(failures == 0,
		"the instruction after a helper-shaped store ran its old bytes");
}

/* The rows of an ordered space's store across a 16-byte granule, which
 * completes on the page's write entry while the page has one. */

/* One that leaves a page whose write entry stands takes the path of two
 * pages: nothing lands when the second page refuses it, and code in the
 * second page hears of it. */
void test_ordered_split_stores_at_a_page_end()
{
	const Clean clean;
	constexpr std::uint64_t first = 0x4100'0000, second = first + page;
	constexpr std::uint64_t program = 0x4200'0000;
	/* The half past the page end makes `mov eax, 2` of `mov eax, 1`. */
	constexpr std::uint64_t value = 0x0000'02b8'1122'3344ULL;
	enum class Second { data, code, absent, read_only };
	unsigned long generation = 9400;
	for (const auto view :
		{Second::data, Second::code, Second::absent, Second::read_only}) {
		ScratchBacking code{"uml-x86-jit-split-end-code-XXXXXX", page};
		ScratchBacking low{"uml-x86-jit-split-end-low-XXXXXX", page};
		ScratchBacking high{"uml-x86-jit-split-end-high-XXXXXX", page};
		/* mov [rsi], rax ; mov [rdi], rax ; syscall */
		put(code, 0, {0x48, 0x89, 0x06, 0x48, 0x89, 0x07, 0x0f, 0x05});
		load_return(high, 1);
		Space space{generation++};
		space.orders_stores = true;
		space.map(program, code, 0, rx, 1);
		space.map(first, low, 0, rw, 0);
		if (view == Second::data)
			space.map(second, high, 0, rw, 0);
		else if (view == Second::code)
			space.map(second, high, 0, rwx, 1);
		else if (view == Second::read_only)
			space.map(second, high, 0, PROT_READ, 0);
		if (view == Second::code)
			require(space.to_system_call(second) == 1);
		auto cpu = Space::cpu_at(program);
		cpu.gpr(x86_64::Register::rsi) = first + 0x10c;
		cpu.gpr(x86_64::Register::rdi) = second - 4;
		cpu.gpr(x86_64::Register::rax) = value;
		const auto result = space.run(cpu).execution;
		std::uint64_t within = 0;
		std::uint32_t before_end = 0, after_end = 0;
		low.get(0x10c, std::as_writable_bytes(std::span{&within, 1}));
		low.get(page - 4, std::as_writable_bytes(std::span{&before_end, 1}));
		high.get(0, std::as_writable_bytes(std::span{&after_end, 1}));
		require(within == value, "the store within the page did not land");
		if (view == Second::absent || view == Second::read_only) {
			require(result.reason == uml::cpu::ExitReason::memory_fault &&
					result.fault.address == second &&
					result.fault.access == uml::memory::MemoryAccess::write,
				"the refused page's fault");
			require(cpu.rip == program + 3, "the unit's end");
			require(before_end == 0 && after_end == 0x0000'01b8U,
				"a refused store wrote bytes");
			continue;
		}
		require(result.reason == uml::cpu::ExitReason::system_call);
		require(before_end == 0x1122'3344U && after_end == 0x0000'02b8U,
			"the store across the page end did not land");
		if (view == Second::code)
			require(space.to_system_call(second) == 2,
				"code past the page end ran its old bytes");
	}
}

/* A page that holds code has no write entry: the running unit leaves before a
 * store into itself, and a unit compiled earlier runs the new bytes. */
void test_ordered_split_stores_into_code()
{
	const Clean clean;
	constexpr std::uint64_t code = 0x4300'0000;
	/* The immediate of the `mov eax` at 0x3d lies across offset 0x40. */
	constexpr std::uint64_t returns = code + 0x3d, immediate = code + 0x3e;
	ScratchBacking frame{"uml-x86-jit-split-code-XXXXXX", page};
	const std::vector<std::byte> nops(0x3d, std::byte{0x90});
	frame.put(0, nops);
	/* mov [rdx], ebx, at the head of the unit that returns and on its own */
	put(frame, 0, {0x89, 0x1a});
	put(frame, 0x100, {0x89, 0x1a, 0x0f, 0x05});
	put(frame, 0x3d, {0xb8, 0x01, 0x00, 0x00, 0x00, 0x0f, 0x05});
	Space space{9410};
	space.orders_stores = true;
	space.map(code, frame, 0, rwx, 1);
	for (const std::uint64_t value : {2U, 3U})
		require(space.to_system_call(code, value, immediate) == value,
			"the running unit ran its old bytes");
	for (const std::uint64_t value : {4U, 5U}) {
		(void)space.to_system_call(code + 0x100, value, immediate);
		require(space.to_system_call(returns) == value,
			"a unit compiled earlier ran its old bytes");
	}
}

/* The same through another address of the code's frame, whether the code was
 * compiled before the first such store or after one had filled the writer's
 * entry. */
void test_ordered_split_stores_through_an_alias()
{
	const Clean clean;
	constexpr std::uint64_t executable = 0x4400'0000, alias = 0x4500'0000;
	constexpr std::uint64_t writer = 0x4600'0000;
	unsigned long generation = 9420;
	for (const bool compiled_first : {true, false}) {
		ScratchBacking frame{"uml-x86-jit-split-alias-XXXXXX", page};
		ScratchBacking code{"uml-x86-jit-split-writer-XXXXXX", page};
		put(frame, 0x3d, {0xb8, 0x01, 0x00, 0x00, 0x00, 0x0f, 0x05});
		/* mov [rdx], ebx ; syscall */
		put(code, 0, {0x89, 0x1a, 0x0f, 0x05});
		Space space{generation++};
		space.orders_stores = true;
		space.map(writer, code, 0, rx, 1);
		space.map(executable, frame, 0, rx, 1);
		space.map(alias, frame, 0, rw, 0);
		if (compiled_first)
			require(space.to_system_call(executable + 0x3d) == 1);
		else
			(void)space.to_system_call(writer, 1, alias + 0x3e);
		for (const std::uint64_t value : {2U, 3U}) {
			(void)space.to_system_call(writer, value, alias + 0x3e);
			require(space.to_system_call(executable + 0x3d) == value,
				"a store through another address did not reach the code");
		}
	}
}

/* A data page another vCPU compiles from loses its write entry. */
void test_ordered_split_stores_into_a_page_that_becomes_code()
{
	const Clean clean;
	constexpr std::uint64_t data = 0x4700'0000, writer = 0x4800'0000;
	ScratchBacking frame{"uml-x86-jit-split-becomes-XXXXXX", page};
	ScratchBacking code{"uml-x86-jit-split-becomes-writer-XXXXXX", page};
	put(frame, 0x3d, {0xb8, 0x01, 0x00, 0x00, 0x00, 0x0f, 0x05});
	put(code, 0, {0x89, 0x1a, 0x0f, 0x05});
	Space first{9430};
	Space second{9430, false};
	first.orders_stores = true;
	second.orders_stores = true;
	first.map(data, frame, 0, rwx, 1);
	first.map(writer, code, 0, rx, 1);
	for (const std::uint64_t value : {2U, 3U}) {
		(void)first.to_system_call(writer, value, data + 0x3e);
		require(second.to_system_call(data + 0x3d) == value,
			"a store into a page another vCPU compiled did not reach it");
	}
}

void test_ordered_split_stores()
{
	test_ordered_split_stores_at_a_page_end();
	test_ordered_split_stores_into_code();
	test_ordered_split_stores_through_an_alias();
	test_ordered_split_stores_into_a_page_that_becomes_code();
}

int main(int argc, char **argv)
{
	if (argc == 3 && std::strcmp(argv[1], "translated-code-handover") == 0) {
		test_translated_store_guest_write_handover(argv[2]);
		return 0;
	}

	if (argc == 2 && std::strcmp(argv[1], "translated-code") == 0) {
		test_translated_code_store();
		test_translated_store_places_exits();
		test_translated_store_keeps_the_modes_apart();
		test_translated_store_guest_write_handover();
		return 0;
	}

	if (argc == 2 && (std::strcmp(argv[1], "save-alias") == 0 ||
		std::strcmp(argv[1], "save-data") == 0)) {
		namespace saves = uml::test::x86_64_save_alias;
		saves::check<Space>(std::strcmp(argv[1], "save-alias") == 0,
			[](Space &space, x86_64::CpuState &cpu) {
				const auto result = space.run(cpu).execution;
				using uml::cpu::ExitReason;
				return saves::Dispatch{result.reason == ExitReason::system_call,
					result.reason == ExitReason::instruction_budget, result.retired_instructions};
			},
			[](const Space &space, const ScratchBacking &frame, std::uint64_t address) {
				return held_at(uml::memory::testing::mapped_backing(frame.descriptor()),
					space.generation(), address);
			});
		return EXIT_SUCCESS;
	}
	/* A row's name as the first argument runs that row alone. */
	if (argc > 1 && std::strcmp(argv[1], "registry") == 0) {
		test_without_a_registry();
		std::puts("registryless reader ok");
		return EXIT_SUCCESS;
	}
	if (argc > 1 && std::strcmp(argv[1], "incomplete") == 0) {
		test_replaying_with_an_incomplete_page_index();
		std::puts("incomplete index ok");
		return EXIT_SUCCESS;
	}
	if (argc > 1 && std::strcmp(argv[1], "lost") == 0) {
		test_a_lost_history_drops_only_the_changed_pages();
		test_a_lost_history_with_an_incomplete_page_index();
		test_a_lost_history_without_a_registry();
		test_a_lost_history_with_no_memory_for_the_question();
		std::puts("lost history ok");
		return EXIT_SUCCESS;
	}
	if (argc > 1 && std::strcmp(argv[1], "whole") == 0) {
		test_replaying_a_whole_page();
		std::puts("whole-page replay ok");
		return EXIT_SUCCESS;
	}
	if (argc > 1 && std::strcmp(argv[1], "remote") == 0) {
		test_a_remote_kernel_write_reaches_the_compiled_code();
		std::puts("remote kernel write ok");
		return EXIT_SUCCESS;
	}
	if (argc > 1 && std::strcmp(argv[1], "remapped") == 0) {
		test_a_remote_write_after_the_target_remapped();
		std::puts("remote write after a remap ok");
		return EXIT_SUCCESS;
	}
	if (argc > 1 && std::strcmp(argv[1], "split") == 0) {
		test_ordered_split_stores();
		std::puts("ordered split stores ok");
		return EXIT_SUCCESS;
	}
	const auto start = FrameAccounting::diagnostics();
	test_store();
	std::puts("store ok");
	test_running_block();
	std::puts("running ok");
	test_decoder_range();
	std::puts("decoder ok");
	test_decoder_across_two_pages();
	std::puts("decoder spanning ok");
	test_two_spaces_registering_owed_frames();
	std::puts("twin spaces ok");
	test_retire_all_reaches_the_jit_callback();
	std::puts("retire all ok");
	test_links_follow_alias_stores();
	std::puts("links ok");
	test_a_store_then_a_branch_into_a_linked_unit_in_one_dispatch();
	std::puts("one dispatch ok");
	test_a_stuck_writer_of_another_generation_drops_the_code();
	std::puts("stuck ok");
	test_registration_failure();
	std::puts("failure ok");
	test_without_a_registry();
	std::puts("no registry ok");
	test_replaying_a_whole_page();
	test_replaying_with_an_incomplete_page_index();
	std::puts("whole-page replay ok");
	test_a_lost_history_drops_only_the_changed_pages();
	test_a_lost_history_with_an_incomplete_page_index();
	test_a_lost_history_without_a_registry();
	test_a_lost_history_with_no_memory_for_the_question();
	std::puts("lost history ok");
	test_helper_stores_reach_the_next_instruction();
	std::puts("helper stores ok");
	test_ordered_split_stores();
	std::puts("ordered split stores ok");
	test_a_remote_kernel_write_reaches_the_compiled_code();
	std::puts("remote kernel write ok");
	test_a_remote_write_after_the_target_remapped();
	std::puts("remote write after a remap ok");
	const auto now = FrameAccounting::diagnostics();
	require(now.holder_leaks == start.holder_leaks, "a holder leaked");
	require(now.unquiesced_holder_removals == start.unquiesced_holder_removals);
	require(now.unmarked_holder_removals == start.unmarked_holder_removals);
	/* The retire-all row makes one on purpose. */
	require(now.errors == start.errors + 1, "an accounting error was counted");
	std::puts("x86-64 JIT alias tests passed");
	return EXIT_SUCCESS;
}
