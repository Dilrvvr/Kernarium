// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/x86_64/jit/fex_engine.hpp"

#include "code_memory.hpp"
#include "string_elements.hpp"
#include "translated_code_store.hpp"
#include "cpu/jit_memory/executable_memory.hpp"
#include "cpu/x86_64/code_page_digest.hpp"
#include "cpu/x86_64/code_page_registry.hpp"
#include "cpu/x86_64/cpuid.hpp"
#include "cpu/x86_64/timestamp.hpp"
#include "cpu/x86_64/decoder.hpp"
#include "cpu/x86_64/fp_model.hpp"
#include "cpu/x86_64/segments.hpp"
#include "cpu/x86_64/split_operand_lock.hpp"
#include "platform/x86_jit_figures.hpp"

#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/CodeCache.h>
#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/EmbedderCodePool.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/Core/X86Enums.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/fextl/memory.h>
#include <FEXCore/HLE/SourcecodeResolver.h>
#include <FEXCore/HLE/SyscallHandler.h>
#include <FEXCore/Utils/AllocatorHooks.h>
#include <FEXCore/Utils/LogManager.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <iterator>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace uml::cpu::x86_64::jit {
namespace {

using ::uml::memory::GuestAddressSpace;
using ::uml::memory::MemoryAccess;
namespace Core = ::FEXCore::Core;
namespace X86State = ::FEXCore::X86State;

constexpr std::uint64_t guest_page_size = 4096;
constexpr std::uint64_t guest_page_mask = ~(guest_page_size - 1);
constexpr std::size_t tlb_entries = std::size_t{1} << Core::EMBEDDER_TLB_BITS;
/* A dispatch never starts more guest instructions than this, which bounds
 * how far unbalanced calls and returns can move the call-return stack from
 * its middle: one 16-byte record per instruction at most. */
constexpr std::int64_t maximum_dispatch_budget = 64 * 1024;
constexpr std::size_t callret_size = Core::InternalThreadState::CALLRET_STACK_SIZE;
/* One in this many requests to the translated code store is timed: a read
 * of the thread's CPU time costs many times what counting does. */
constexpr std::uint64_t timed_store_requests = 64;
static_assert(callret_size / 2 >= maximum_dispatch_budget * 16,
	"a dispatch cannot leave the call-return stack");
/* The address spaces one vCPU keeps translations for at once, in each store
 * ordering and floating-point mode it runs them in, is
 * FexEngineOptions::maximum_spaces, `default_maximum_spaces` if the options
 * state none. */
/* A debugger-prepared region is a fixed budget, so no code buffer grows into
 * it and no lookup cache is left to its default. These are the sizes a
 * process that sets none gets; the runtime's geometry sets them. */
constexpr std::uint32_t region_code_pool_bytes = 8U * 1024U * 1024U;
/* The least pool, four segments of the granule executable memory is served
 * in, and the pool in use before it has proved too small. */
constexpr std::uint32_t minimum_code_pool_bytes = 4U * 16U * 1024U;
constexpr std::uint32_t default_code_pool_start_bytes = 4U * 1024U * 1024U;
constexpr std::uint32_t region_lookup_l1_entries = 64U * 1024U;

/* A space key bit above the floating-point mode: a compatibility-mode space
 * whose ES, SS or DS has a base or a limit (Context::SetEmbedderSegmented),
 * which runs only the single instructions the host's segment model checked. */
constexpr std::uint32_t space_segmented = 1U << 31;

/* Two more key bits of a compatibility-mode space: which of FS and GS may
 * refuse an access (checked_segments). A translation checks only those, so an
 * access through a flat segment costs nothing, but in the code a space
 * translated before its key lost a bit (FexEngine::Impl::narrow). */
constexpr std::uint32_t space_checks_shift = 29;
constexpr std::uint32_t space_checks = 3U << space_checks_shift;

constexpr std::uint64_t user_rflags_mask = 0x0000'0000'003f'7fd5ULL;

/* UML_X86_FATAL_TRACE, which the gadget runtime also reads, sends FEXCore's
 * own messages and every #UD to stderr. Diagnostic only: the guest console
 * shares stderr. */
[[nodiscard]] bool trace_enabled() noexcept
{
	static const bool enabled = [] {
		const auto *value = std::getenv("UML_X86_FATAL_TRACE");
		return value != nullptr && value[0] != '\0' && value[0] != '0';
	}();
	return enabled;
}

void fex_message(LogMan::DebugLevels level, const char *message)
{
	/* An assertion message precedes FEXCore's trap, which is all that is
	 * left of it otherwise. */
	if (level == LogMan::ASSERT || trace_enabled())
		std::fprintf(stderr, "Darwin x86 JIT: FEXCore: %s\n", message);
}

[[noreturn]] void fex_throw(const char *message)
{
	std::fprintf(stderr, "Darwin x86 JIT: fatal FEXCore assertion: %s\n", message);
	std::abort();
}

/* FEXCore reads its configuration from one process-wide layer when a context
 * is built; the execution mode and store ordering are among those values, so
 * building contexts is serialized. */
std::mutex &context_build_lock()
{
	static std::mutex lock;
	return lock;
}

void initialize_fex_once()
{
	static std::once_flag once;
	std::call_once(once, [] {
		LogMan::Msg::InstallHandler(fex_message);
		LogMan::Throw::InstallHandler(fex_throw);
		/* FEXCore maps no executable memory of its own on Apple: the one
		 * owner in this process serves its code buffers. */
		if (::uml::cpu::jit_memory::debugger_route()) {
			/* A region is a fixed budget written through an alias the
			 * process is charged for: the engine's CodeMemory sits between
			 * FEXCore and the owner (code_memory.hpp). */
			namespace hooks = ::uml::cpu::x86_64::jit::code_memory_hooks;
			FEXCore::Allocator::SetExecutableMemoryHooks({
				.Allocate = &hooks::allocate,
				.Free = &hooks::release,
				.SetWritable = &hooks::set_writable,
				.WritableAlias = &hooks::writable_alias,
				.InvalidateInstructionCache = &hooks::invalidate_instruction_cache,
			});
		} else {
			FEXCore::Allocator::SetExecutableMemoryHooks({
				.Allocate = &::uml::cpu::jit_memory::allocate,
				.Free = &::uml::cpu::jit_memory::release,
				.SetWritable = &::uml::cpu::jit_memory::set_writable,
				.WritableAlias = &::uml::cpu::jit_memory::writable_alias,
				.InvalidateInstructionCache = &::uml::cpu::jit_memory::invalidate_instruction_cache,
			});
		}
		FEXCore::Config::Initialize();
		using FEXCore::Config::Set;
		namespace C = FEXCore::Config;
		/* One block per guest basic block: the block entry is where the
		 * dispatch budget is spent. */
		Set(C::CONFIG_MULTIBLOCK, "0");
		Set(C::CONFIG_MAXINST, "500");
		/* Full 80-bit x87 is a product requirement. */
		Set(C::CONFIG_X87REDUCEDPRECISION, "0");
		Set(C::CONFIG_IS64BIT_MODE, "1");
		/* No second-level lookup cache: its reservation and backing are
		 * address space and memory the engine never uses. */
		Set(C::CONFIG_DISABLEL2CACHE, "1");
	});
}

[[nodiscard]] FEXCore::HostFeatures fex_host_features(
	const ::uml::platform::HostCapabilities &host)
{
	using ::uml::platform::ArmFeature;
	FEXCore::HostFeatures features{};
	/* The data cache line is 4 << DCacheLineLog2 bytes: 64. */
	features.DCacheLineLog2 = 4;
	features.SupportsAES = host.has(ArmFeature::aes);
	features.SupportsCRC = host.has(ArmFeature::crc32);
	features.SupportsAtomics = host.has(ArmFeature::lse);
	features.SupportsRCPC = host.has(ArmFeature::lrcpc);
	features.SupportsTSOImm9 = host.has(ArmFeature::lrcpc2);
	/* FEAT_RNG: no Apple core reports it through sysctl. */
	features.SupportsRAND = false;
	/* AVX and AVX2 run as pairs of 128-bit operations on hosts without
	 * 256-bit SVE. */
	features.ProcessFeatures.SupportsAVX = true;
	features.SupportsSHA = host.has(ArmFeature::sha1) && host.has(ArmFeature::sha256);
	features.SupportsPMULL_128Bit = host.has(ArmFeature::pmull);
	features.SupportsCSSC = host.has(ArmFeature::cssc);
	features.SupportsFCMA = host.has(ArmFeature::fcma);
	features.SupportsFlagM = host.has(ArmFeature::flag_m);
	features.SupportsFlagM2 = host.has(ArmFeature::flag_m2);
	features.SupportsRPRES = host.has(ArmFeature::rpres);
	features.SupportsFRINTTS = host.has(ArmFeature::frintts);
	/* VPDPBUSD and VPDPBUSDS lower to one USDOT with I8MM, three SDOTs with
	 * DotProd, and a long NEON sequence without either. */
	features.SupportsDotProd = host.has(ArmFeature::dotprod);
	features.SupportsI8MM = host.has(ArmFeature::i8mm);
	features.SupportsECV = host.has(ArmFeature::ecv);
	features.SupportsWFXT = host.has(ArmFeature::wfxt);
	features.SupportsMOPS = host.has(ArmFeature::mops);
	/* CLZERO is an AMD instruction that the guest's CPUID does not report,
	 * so it raises #UD, as on an Intel host. */
	features.SupportsCLZERO = false;
	/* The prefix builds FEXCore and its SoftFloat without preserve_all, so
	 * fallbacks use the ordinary call ABI. */
	features.SupportsPreserveAllABI = false;
	features.SupportsAFP = false;
	features.SupportsFloatExceptions = false;
	features.SupportsCacheMaintenanceOps = false;
	features.SupportsCPUIndexInTPIDRRO = false;
	features.ProcessFeatures.HostType = FEXCore::HostFeatures::HostTypeEnum::Linux;
	features.CPUMIDRs.assign(8, 0x610f0000U);
	return features;
}

[[nodiscard]] __uint128_t guest_cpuid(void *, std::uint64_t function, std::uint64_t leaf)
{
	const auto result = cpuid(static_cast<std::uint32_t>(function), static_cast<std::uint32_t>(leaf));
	const std::uint64_t low = result.eax | (static_cast<std::uint64_t>(result.ebx) << 32U);
	const std::uint64_t high = result.ecx | (static_cast<std::uint64_t>(result.edx) << 32U);
	return (static_cast<__uint128_t>(high) << 64U) | low;
}

[[nodiscard]] std::uint64_t guest_xgetbv(void *, std::uint32_t function)
{
	/* XCR0 enables x87, SSE and AVX, as CPUID leaf 13 reports. */
	return function == 0 ? cpuid(13, 0).eax : 0;
}

/* RDRAND and RDSEED, which CPUID advertises: the host CSPRNG's output, as
 * the gadget engine gives, which carries nothing of the host's own state into
 * the guest and never fails. */
[[nodiscard]] std::uint64_t guest_random() noexcept
{
	std::uint64_t value{};
	arc4random_buf(&value, sizeof(value));
	return value;
}

/* A physical-order x87 register's full tag, from its contents: valid, zero,
 * or special (NaN, infinity, denormal, unnormal). */
[[nodiscard]] constexpr std::uint16_t x87_tag_for(const X87Register &value) noexcept
{
	const auto exponent = value.sign_exponent & 0x7fffU;
	if (exponent == 0x7fffU)
		return 2;
	if (exponent == 0)
		return value.significand == 0 ? 1 : 2;
	return (value.significand >> 63U) != 0 ? 0 : 2;
}

/* FEXCore's code map of what an engine compiled, keyed as the host sees code:
 * not by a guest path, which it never learns, but by the content digest of
 * the 4 KiB page a block's entry lies in (code_page_digest.hpp), with the
 * entry's offset in the page. The embedder names the file FEXCore writes the
 * block under as that digest, so the map's library records carry it as their
 * name; tests/perf/symbolize_x86_guest_samples.py finds the page among the
 * files of an image. Every context of the engine appends its blocks to the
 * one file, which CodeMapWriter does in whole records. */
class CodeMapRecorder final : public FEXCore::CodeMapOpener {
public:
	/* The map is a regular file, appended to without following a link and
	 * opened without waiting for a reader: a path that names a pipe or a
	 * device records nothing instead of stopping the vCPU that opens it. */
	[[nodiscard]] static std::unique_ptr<CodeMapRecorder> open(
		const char *path, std::size_t page_limit) noexcept
	{
		if (path == nullptr || *path == '\0')
			return nullptr;
		const int fd = ::open(path,
			O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK,
			0644);
		if (fd < 0)
			return nullptr;
		struct stat status{};
		const int flags = ::fcntl(fd, F_GETFL);
		if (::fstat(fd, &status) != 0 || !S_ISREG(status.st_mode) || flags < 0 ||
		    ::fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) != 0) {
			::close(fd);
			return nullptr;
		}
		try {
			return std::unique_ptr<CodeMapRecorder>{
				new CodeMapRecorder{fd, page_limit}};
		} catch (...) {
			::close(fd);
			return nullptr;
		}
	}

	~CodeMapRecorder() override
	{
		note_refusals();
		::close(fd_);
	}
	CodeMapRecorder(const CodeMapRecorder &) = delete;
	CodeMapRecorder &operator=(const CodeMapRecorder &) = delete;

	/* Each writer owns a descriptor of its own, which it closes. */
	int OpenCodeMapFile() override { return ::fcntl(fd_, F_DUPFD_CLOEXEC, 0); }

	/* The file FEXCore records blocks of this page under; null when the
	 * recorder already names as many contents as it keeps (the blocks of a
	 * page that keeps changing would otherwise add an entry each). */
	[[nodiscard]] const FEXCore::ExecutableFileInfo *file_of(std::uint64_t digest)
	{
		const auto found = files_.find(digest);
		if (found != files_.end())
			return found->second.get();
		if (files_.size() >= page_limit_) {
			++refused_;
			return nullptr;
		}
		auto info = std::make_unique<FEXCore::ExecutableFileInfo>();
		info->FileId = digest;
		char name[17];
		std::snprintf(name, sizeof(name), "%016llx",
			static_cast<unsigned long long>(digest));
		info->Filename.assign(name, 16);
		return files_.emplace(digest, std::move(info)).first->second.get();
	}

private:
	CodeMapRecorder(int fd, std::size_t page_limit) noexcept
		: fd_{fd}, page_limit_{page_limit}
	{
	}

	/* The refusals the map would otherwise hide: a library record of file id
	 * 0, which no page has (a digest is never 0), named "refused N" for the
	 * N contents it did not name. FEXCore's record layout: the {-1, -1}
	 * entry, the id, and the name with its NUL, padded to four bytes. */
	void note_refusals() noexcept
	{
		if (refused_ == 0)
			return;
		try {
			std::string name = "refused " + std::to_string(refused_);
			std::string record(12 + 8 + name.size() + 1, '\0');
			record.append((4 - record.size() % 4) % 4, '\0');
			std::memset(record.data(), 0xff, 12);
			std::memcpy(record.data() + 20, name.c_str(), name.size());
			(void)::write(fd_, record.data(), record.size());
		} catch (...) {
		}
	}

	int fd_;
	std::size_t page_limit_;
	std::uint64_t refused_{};
	std::unordered_map<std::uint64_t, std::unique_ptr<FEXCore::ExecutableFileInfo>> files_;
};

struct Space;

class EmbeddedSyscallHandler final : public FEXCore::HLE::SyscallHandler,
	public FEXCore::Context::EmbedderCodeStore {
public:
	explicit EmbeddedSyscallHandler(Space &space) noexcept
		: space_{space}
	{
	}

	void HandleSyscall(Core::CpuStateFrame *) override
	{
		/* Embedded SYSCALL leaves the dispatch; this is never reached. */
	}

	/* The decoder asks for each guest page before it reads its bytes. */
	FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
		Core::InternalThreadState *, uint64_t address) override;

	/* FEXCore asks once a block is compiled, for the code map the engine may
	 * be recording (CodeMapRecorder). */
	std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
		Core::InternalThreadState *, uint64_t address) override;

	FEXCore::Context::StoreCompileScratch &Scratch() noexcept override;
	void Begin(std::uint64_t rip, FEXCore::Context::StoreConfiguration config) noexcept override;
	bool Lookup(TranslatedCodeStore::Page page, FEXCore::Context::StoredCode &unit) noexcept override;
	void Compiled(TranslatedCodeStore::Page page, const FEXCore::Context::StoreReadRecord &reads,
		const FEXCore::Context::StoreEmission *emission) noexcept override;
	bool ReadyToPublish() noexcept override;
	void Placed() noexcept override;
	void End() noexcept override;

private:
	[[nodiscard]] bool pending_store_writer() const noexcept;
	Space &space_;
	StoreRequest store_request_{};
	StorePlacement store_placement_{};
	std::optional<::uml::memory::ExtendedCodePageStamp> store_stamp_;
	/* The thread's CPU time when a timed request began, 0 otherwise. */
	std::uint64_t timed_from_{};
};

/* FEXCore's call-return prediction stack, which generated code addresses
 * through x25 without a bounds check, between guard pages. */
class CallRetStack final {
public:
	CallRetStack() = default;
	CallRetStack(const CallRetStack &) = delete;
	CallRetStack &operator=(const CallRetStack &) = delete;
	~CallRetStack()
	{
		if (data_ != nullptr)
			::uml::cpu::jit_memory::release_guarded(data_, callret_size);
	}

	[[nodiscard]] bool reserve() noexcept
	{
		data_ = ::uml::cpu::jit_memory::reserve_guarded(callret_size);
		return data_ != nullptr;
	}

	[[nodiscard]] void *data() const noexcept { return data_; }

	[[nodiscard]] std::uint64_t middle() const noexcept
	{
		return reinterpret_cast<std::uint64_t>(data_) + callret_size / 2;
	}

private:
	void *data_{};
};

/* One guest address space in one execution mode, store ordering and
 * floating-point mode, as this vCPU runs it. */
struct Space final {
	unsigned long generation{};
	ExecutionMode mode{};
	/* x86 orders every store before every later one and every load before
	 * every later access. FEXCore emulates that with acquire loads and
	 * release stores, at about 30% on memory-bound code, so a space orders
	 * them only while another agent may observe its memory (the guest
	 * kernel's mm-shared mark, which it works out for each dispatch). */
	bool orders_stores{};
	/* Core::EMBEDDER_FP_MODE_* bits every translation assumes. */
	std::uint32_t fp_mode{};
	std::uint64_t last_use{};
	std::uint64_t mapping_sequence{};
	std::uint64_t code_sequence{};
	FexEngine::Impl *engine{};
	std::unique_ptr<EmbeddedSyscallHandler> syscalls;
	/* The end of the thread's software TLB, which lies below its state
	 * (FEXCore's Embedder.TLB); null until the thread exists. */
	Core::EmbedderTLBEntry *tlb_end{};
	fextl::unique_ptr<FEXCore::Context::Context> context;
	Core::InternalThreadState *thread{};
	/* The pages of this address space that any translator holds code for.
	 * The guest runs READ_IMPLIES_EXEC, so "executable" says nothing about
	 * code: only a store to a page the registry holds publishes. Without a
	 * registry every store to an executable page does. */
	std::shared_ptr<CodePageRegistry> registry;
	CodePageRegistry::Participant participant;
	/* The pages this space counted in the registry, and the ones the pool
	 * just gave up, kept for their storage. */
	std::unordered_set<std::uint64_t> code_pages;
	fextl::vector<std::uint64_t> given_up_pages;
	/* Allocation failure can leave translated pages out of the set until
	 * the next complete code-cache clear. */
	bool code_pages_incomplete{};
	/* The segments of the pool given up for this space's units that are
	 * counted for the session record. */
	std::uint64_t wraps_seen{};
	/* The pages of the software TLB and lookup cache are given back: nothing
	 * of them is named, and another thread's retirement writes nothing. */
	std::atomic<bool> resting{};
	/* A participant the registry could not settle a page against, as the
	 * join and the odd epoch it did not leave, with the pages of this space
	 * that depend on it. The compile that registered such a page goes on,
	 * and its code is cached; the space drops the pages' code at every
	 * hand-over until the participant has moved (`settle_stuck`). */
	struct StuckRecord final {
		std::shared_ptr<CodePageRegistry> registry;
		std::uint64_t serial{};
		std::uint64_t epoch{};
		std::vector<std::uint64_t> pages;
	};
	std::vector<StuckRecord> stuck;
	/* A record could not be made: the next hand-over drops all code. */
	bool stuck_lost{};
	/* Code page registrations that failed or were refused since one
	 * last succeeded. At the limit the space takes the failed-space outcome:
	 * the kernel resolves the fetch fault each one reports whenever the page
	 * is executable, so without a bound a refusal could repeat for good. */
	std::uint64_t consecutive_failures{};
	bool failed{};
	FexEngine::Diagnostics *diagnostics{};
	/* The engine's count of spaces with records, so a hand-over with none
	 * costs one load. */
	std::size_t *stuck_spaces{};
	/* The engine's count of pages invalidated for a stuck participant. */
	std::uint64_t *escalation_invalidations{};
	/* The locked operand across a granule whose copy the bounce buffer
	 * holds while this thread holds the split-operand lock. */
	std::uint64_t split_address{};
	std::size_t split_size{};
	/* The locked operand in guest code whose change the COMMIT call after
	 * its op publishes (Embedder.PublishAfter). */
	std::uint64_t publish_address{};
	std::size_t publish_size{};
	/* The dispatch ended at a fault of a gather element. */
	bool gather_fault{};
	/* The guest address of the last code fetch this dispatch found no
	 * executable page for, which a fetch fault names. */
	std::optional<std::uint64_t> fetch_fault;
	/* The exceptions of an instruction's low part, which its high part
	 * settles (Embedder.FPPending), and the #XM or #MF a dispatch ended
	 * at: its vector and error code. */
	FpSteps pending_fp;
	std::uint8_t fp_fault_vector{};
	std::uint32_t fp_fault_error{};
	/* The dispatch runs an instruction again whose checks settle all its
	 * exceptions (Core::EMBEDDER_EXIT_FP_RETRY). */
	bool fp_retrying{};

	/* A compat32 address wraps at 4 GiB, segment base and offset alike,
	 * as the hardware forms it. */
	[[nodiscard]] std::uint64_t linear(std::uint64_t address) const noexcept
	{
		return mode == ExecutionMode::compat32 ? static_cast<std::uint32_t>(address) : address;
	}

	Space() = default;
	Space(const Space &) = delete;
	Space &operator=(const Space &) = delete;
	~Space()
	{
		drop_stuck();
		release_code_pages();
		/* After leave() no other thread retires an entry of the TLB. */
		if (registry)
			registry->leave(participant);
		if (thread != nullptr)
			context->DestroyThread(thread);
		thread = nullptr;
		tlb_end = nullptr;
		context.reset();
	}

	static void retire_write_translation(void *context, std::uint64_t page) noexcept
	{
		auto &space = *static_cast<Space *>(context);
		/* A resting space's table is empty, and a store would make a page
		 * of it resident again. `resting` changes under change_tlb, which
		 * no call of this runs beside. */
		if (space.resting.load(std::memory_order_relaxed))
			return;
		if (page == CodePageRegistry::all_pages) {
			for (std::size_t index = 0; index < tlb_entries; ++index)
				std::atomic_ref<std::uint64_t>{space.tlb_entry(index).WriteTag}
					.store(0, std::memory_order_relaxed);
			return;
		}
		std::atomic_ref<std::uint64_t>{space.tlb_entry(page >> 12U).WriteTag}
			.store(0, std::memory_order_relaxed);
	}

	void join_registry() noexcept
	{
		try {
			registry = CodePageRegistry::acquire(generation);
			registry->join(participant, &Space::retire_write_translation, this);
		} catch (...) {
			registry.reset();
		}
	}

	/* `change` clears the whole software TLB, gives its pages back or takes
	 * it into use again: it runs while no other vCPU's registration stores
	 * into it. */
	template <class Change>
	void change_tlb(Change &&change) noexcept
	{
		if (registry)
			registry->without_retirement(change);
		else
			change();
	}

	void flush_tlb() noexcept
	{
		if (resting.load(std::memory_order_relaxed))
			return;
		change_tlb([this]() noexcept {
			std::memset(static_cast<void *>(tlb_end - tlb_entries), 0,
				sizeof(Core::EmbedderTLBEntry) * tlb_entries);
		});
	}

	/* The entry translated code reads for guest page number `page`. */
	[[nodiscard]] Core::EmbedderTLBEntry &tlb_entry(std::uint64_t page) noexcept
	{
		return tlb_end[-1 - static_cast<std::ptrdiff_t>(page & (tlb_entries - 1))];
	}

	void retire_tlb_range(std::uint64_t address, std::uint64_t length) noexcept
	{
		if (length == 0 || resting.load(std::memory_order_relaxed))
			return;
		const auto first = address >> 12U;
		const auto last = (address + length - 1) >> 12U;
		if (last - first >= tlb_entries) {
			flush_tlb();
			return;
		}
		for (auto page = first; page <= last; ++page) {
			auto &entry = tlb_entry(page);
			if (entry.ReadTag == ~page)
				entry.ReadTag = 0;
			if (std::atomic_ref<std::uint64_t>{entry.WriteTag}.load(std::memory_order_relaxed) == ~page)
				std::atomic_ref<std::uint64_t>{entry.WriteTag}.store(0, std::memory_order_relaxed);
		}
	}

	/* Registers `page` before the decoder reads it (defined after the
	 * engine). False when no code may be compiled from it now. */
	[[nodiscard]] bool hold_code_page(std::uint64_t page) noexcept;
	[[nodiscard]] bool refuse_code_page() noexcept;

	[[nodiscard]] bool has_stuck() const noexcept
	{
		return !stuck.empty() || stuck_lost;
	}

	void drop_stuck() noexcept
	{
		if (has_stuck() && stuck_spaces != nullptr)
			--*stuck_spaces;
		stuck.clear();
		stuck_lost = false;
	}

	/* Remembers that `page` depends on the participants `settlement` waited
	 * out. Allocation failing here costs a full drop of this space's code at
	 * the next hand-over, which is exact. */
	void note_stuck(std::uint64_t page, const std::shared_ptr<CodePageRegistry> &waited,
		const CodePageRegistry::Settlement &settlement) noexcept
	{
		const bool had = has_stuck();
		try {
			for (const auto &member : settlement.stuck) {
				auto record = std::find_if(stuck.begin(), stuck.end(), [&](const StuckRecord &held) {
					return held.registry == waited && held.serial == member.serial &&
						held.epoch == member.epoch;
				});
				if (record == stuck.end()) {
					stuck.push_back({waited, member.serial, member.epoch, {}});
					record = std::prev(stuck.end());
				}
				if (std::find(record->pages.begin(), record->pages.end(), page) == record->pages.end())
					record->pages.push_back(page);
			}
		} catch (...) {
			stuck_lost = true;
		}
		if (!had && has_stuck() && stuck_spaces != nullptr)
			++*stuck_spaces;
	}

	/* At a hand-over, before the run: drops the code that depends on a
	 * participant that was stuck inside the engine when it was compiled.
	 * The participant's stores may land after the compile read its bytes
	 * and publish nothing; a vCPU that saw one reaches a hand-over, and the
	 * code compiled after the drop reads the bytes after the store. The
	 * record goes only once the participant has moved: the drop comes first,
	 * so that nothing compiled before the store survives the move. */
	void settle_stuck() noexcept
	{
		if (stuck_lost) {
			lose_code();
			return;
		}
		for (auto record = stuck.begin(); record != stuck.end();) {
			for (const auto page : record->pages) {
				invalidate_code(page, guest_page_size);
				if (escalation_invalidations != nullptr)
					++*escalation_invalidations;
			}
			if (record->registry->left_or_moved(record->serial, record->epoch))
				record = stuck.erase(record);
			else
				++record;
		}
		if (stuck.empty() && stuck_spaces != nullptr)
			--*stuck_spaces;
	}

	/* Gives back the pages for which the pool no longer holds a translation
	 * of this space: it dropped them as it gave segments up. */
	/* How many of the pages the space counted the pool's turns emptied. */
	std::size_t release_given_up_pages() noexcept
	{
		context->TakeEmbedderEmptiedCodePages(thread, given_up_pages);
		std::size_t released = 0;
		for (const auto page : given_up_pages)
			released += release_code_page(page) ? 1U : 0U;
		given_up_pages.clear();
		return released;
	}

	/* Gives the software TLB's and lookup cache's pages back, and takes them
	 * again, empty. */
	void rest() noexcept
	{
		change_tlb([this]() noexcept {
			resting.store(true, std::memory_order_relaxed);
			context->SetEmbedderThreadResting(thread, true);
		});
	}

	void wake() noexcept
	{
		if (!resting.load(std::memory_order_relaxed))
			return;
		context->SetEmbedderThreadResting(thread, false);
		change_tlb([this]() noexcept {
			resting.store(false, std::memory_order_relaxed);
		});
	}

	bool release_code_page(std::uint64_t page) noexcept
	{
		if (code_pages.erase(page) == 0)
			return false;
		if (registry)
			registry->remove(page);
		return true;
	}

	/* Counts the segments of the pool given up for this space's units that
	 * are not yet counted. */
	void count_wraps() noexcept;

	void release_code_pages() noexcept
	{
		if (registry)
			for (const auto page : code_pages)
				registry->remove(page);
		code_pages.clear();
		code_pages_incomplete = false;
	}

	void invalidate_code(std::uint64_t address, std::uint64_t length) noexcept
	{
		if (length == 0)
			return;
		{
			std::unique_lock lock{context->GetCodeInvalidationMutex()};
			context->InvalidateCodeBuffersCodeRange(address, length);
			context->InvalidateThreadCachedCodeRange(thread, address, length);
		}
		/* FEXCore drops every translation of a page the range covers
		 * whole, and its decoder asks for the page again before it next
		 * translates it. */
		const auto first = (address + guest_page_size - 1) & guest_page_mask;
		const auto end = (address + length) & guest_page_mask;
		if (end > first && (end - first) / guest_page_size >= code_pages.size()) {
			for (auto it = code_pages.begin(); it != code_pages.end();) {
				if (*it < first || *it >= end) {
					++it;
					continue;
				}
				if (registry)
					registry->remove(*it);
				it = code_pages.erase(it);
			}
		} else {
			for (auto page = first; page < end; page += guest_page_size)
				release_code_page(page);
		}
	}

	/* Gives back the registry entries nobody holds once they pass what the
	 * engine's pool is charged for (CodePageRegistry::trim_idle). Every clear
	 * does it: the pages the space counted were just released, and the entries
	 * they leave idle would otherwise grow with every page the guest ever ran,
	 * by a program that changes its code past the bounded change history as
	 * much as by one that runs more code than the pool holds. */
	void trim_registry() noexcept;

	/* Drops every translation of this space; in a pool its code dies where it
	 * is, and the pool's other spaces keep theirs. */
	void clear_code() noexcept
	{
		context->ClearCodeCache(thread, false);
		release_code_pages();
		trim_registry();
		drop_stuck();
	}

	/* `clear_code` for a space whose translations are lost: counted, unless
	 * it had none. */
	void lose_code() noexcept;

	/* Takes `key`, the floating-point mode and the check bits. A check
	 * compares the descriptor's bounds, which admit every offset where a
	 * segment needs none, so translations made under more checks stay. */
	void set_checks(std::uint32_t key) noexcept
	{
		fp_mode = key;
		context->SetEmbedderSegmentChecks((key & space_checks) >> space_checks_shift);
	}

	/* Makes this space another address space's: its generation is gone, so
	 * nothing it translated, held or cached is anyone's now, and what the
	 * context itself is -- its dispatcher, its mode, its store order and
	 * floating-point mode -- is what the new generation needs. */
	void retarget(unsigned long next) noexcept
	{
		release_code_pages();
		if (registry)
			registry->leave(participant);
		registry.reset();
		clear_code();
		flush_tlb();
		generation = next;
		mapping_sequence = 0;
		code_sequence = 0;
		consecutive_failures = 0;
		failed = false;
		split_address = 0;
		split_size = 0;
		gather_fault = false;
		fetch_fault.reset();
		pending_fp = {};
		fp_fault_vector = 0;
		fp_fault_error = 0;
		fp_retrying = false;
	}

	[[nodiscard]] std::uint64_t code_changes() const noexcept
	{
		return registry ? registry->changes() : 0;
	}

	/* Whether a store to the guest page holding `address` may change a
	 * translation some translator of this address space holds. */
	[[nodiscard]] bool stores_publish(GuestAddressSpace &memory, std::uint64_t address) const;

	/* The page's own part of the question: a translator of this address
	 * space holds code at this location. Its frame's holders elsewhere are
	 * the rest (a fill reads them with the fill's own settling). A space with
	 * no registry cannot be retired from a holder's registration, so every
	 * store it makes publishes, a non-executable page's included: a write
	 * entry filled before a holder existed would outlive it. */
	[[nodiscard]] bool publishes_by_page(GuestAddressSpace &memory, std::uint64_t address) const
	{
		return !registry || (memory.is_executable(address) && registry->holds(address));
	}
};

} // namespace

struct FexEngine::Impl final {
	/* The executable memory of the spaces, on the region route. Declared
	 * before them, so it outlives them: their blocks go back to it. */
	CodeMemory code_memory;
	const bool region_route;
	FEXCore::HostFeatures host_features;
	TranslatedCodeStore *const translated_store;
	/* The space writers keep a reference to this recorder. */
	std::unique_ptr<CodeMapRecorder> code_map;
	const std::unique_ptr<StoreScratch> store_scratch;
#if UML_X86_TRANSLATED_CODE_MEASUREMENT
	::uml::testing::x86_64::StoreObserver store_observer;
#endif
	FEXCore::SignalDelegator signal_delegator;
	/* The spaces with participants stuck inside the engine to settle. After
	 * the spaces' own storage is released, so declared before them. */
	std::size_t stuck_spaces{};
	FexEngine::Diagnostics diagnostics;
	/* The call-return stack of every space: each dispatch starts it from its
	 * middle, and only one space runs at a time. */
	CallRetStack callret;
	/* One pool of translated code for every space; null where each has
	 * FEXCore's own buffer. Made with the first space. */
	fextl::shared_ptr<FEXCore::Context::EmbedderCodePool> pool;
	/* This engine's counts for the session record, and its requests to the
	 * store, some of which are timed (`timed_store_requests`). */
	::uml::platform::X86JitCounters &figures{::uml::platform::claimX86JitCounters()};
	std::uint64_t store_requests{};
	std::vector<std::unique_ptr<Space>> spaces;
	/* The held pages of the space being handed over, and which of them
	 * changed: kept for their storage. */
	std::vector<std::uint64_t> asked_pages;
	std::vector<std::uint8_t> changed_pages;
	std::uint64_t clock{};
	/* Valid during run(). */
	GuestAddressSpace *memory{};
	void *execution_context{};
	const ::uml::cpu::InterruptToken *interrupt{};
	/* RFLAGS.TF was set on entry: a repeated string instruction steps one
	 * element at a time. */
	bool stepping{};
	const std::uint32_t code_bytes_per_node;
	/* Code-buffer restarts, wraps and splits of the spaces already released. */
	std::uint64_t released_restarts{};
	std::uint64_t released_wraps{};
	std::uint64_t released_splits{};
	const std::uint32_t code_pool_bytes;
	const std::uint32_t code_pool_start_bytes;
	const std::uint32_t lookup_l1_entries;
	const std::size_t maximum_spaces;
	const std::size_t awake_spaces;
	bool (*const generation_live)(unsigned long) noexcept;
	std::uint64_t recycled{};
	std::uint64_t evicted{};
	/* The most pages the spaces count together at a dispatch boundary, 0 for
	 * no limit, and how often one gave all its pages back for it. */
	const std::size_t maximum_tracked_pages;
	std::uint64_t code_page_reclaims{};
	std::uint64_t released_code_pages{};

	[[nodiscard]] static std::size_t checked_maximum_spaces(const FexEngineOptions &options) noexcept
	{
		if (options.maximum_spaces > maximum_spaces_limit) {
			/* Checked in release builds too: a count taken unchecked could
			 * ask the region for more contexts than it holds. */
			std::fprintf(stderr, "Darwin x86 JIT: an engine keeps at most %zu address spaces\n",
				maximum_spaces_limit);
			std::abort();
		}
		return options.maximum_spaces != 0 ? options.maximum_spaces : default_maximum_spaces;
	}

	[[nodiscard]] static std::uint32_t checked_code_pool_bytes(const FexEngineOptions &options) noexcept
	{
		const auto bytes = options.code_pool_bytes != 0 ? options.code_pool_bytes :
			::uml::cpu::jit_memory::debugger_route() ? region_code_pool_bytes : 0U;
		/* Checked in release builds too, as the number of spaces is. */
		if (bytes != 0 && (bytes < minimum_code_pool_bytes ||
			bytes > FEXCore::Context::EmbedderCodePool::MaximumBytes ||
			bytes % ::uml::cpu::jit_memory::host_page_bytes != 0)) {
			std::fprintf(stderr, "Darwin x86 JIT: a code pool is at least %u KiB and "
				"at most %zu MiB, in whole 16 KiB pages\n",
				minimum_code_pool_bytes >> 10U,
				FEXCore::Context::EmbedderCodePool::MaximumBytes >> 20U);
			std::abort();
		}
		return bytes;
	}

	/* Segments of 128 KiB, or a quarter of a pool too small for four of them. */
	[[nodiscard]] FEXCore::Context::EmbedderCodePool::Options pool_shape() const noexcept
	{
		const auto quarter = code_pool_bytes / 4 / ::uml::cpu::jit_memory::host_page_bytes *
			::uml::cpu::jit_memory::host_page_bytes;
		const auto segment = std::min<std::size_t>(code_pool_segment_bytes, quarter);
		return {.Bytes = code_pool_bytes / segment * segment,
			.SegmentBytes = segment,
			.StartBytes = code_pool_start_bytes != 0 ? code_pool_start_bytes :
				default_code_pool_start_bytes};
	}

	/* `space` is about to run: wakes it, and rests the least recently run
	 * spaces beyond the ones that keep their tables. */
	void wake(Space &space) noexcept
	{
		space.wake();
		for (;;) {
			std::size_t awake = 0;
			Space *oldest = nullptr;
			for (auto &held : spaces) {
				if (held->resting.load(std::memory_order_relaxed))
					continue;
				++awake;
				if (held.get() != &space &&
					(oldest == nullptr || held->last_use < oldest->last_use))
					oldest = held.get();
			}
			if (awake <= awake_spaces || oldest == nullptr)
				return;
			oldest->rest();
		}
	}

	/* Counts no more the pages whose code the pool gave up, and gives back
	 * the registry entries that leaves idle: a long run would keep one for
	 * every page the guest ever ran. */
	void release_given_up(Space &space) noexcept
	{
		const auto released = space.release_given_up_pages();
		if (released == 0)
			return;
		released_code_pages += released;
		space.trim_registry();
	}

	/* At a boundary where `space` runs no code and compiles none, before a
	 * dispatch: gives back the pages whose code the pool gave up, and when the
	 * spaces together still count more pages than the pool is charged for,
	 * everything the ones with the most translated, so no page is left counted
	 * for code that is gone or held without its code. */
	void reclaim_code_pages(Space &space) noexcept
	{
		space.count_wraps();
		release_given_up(space);
		if (maximum_tracked_pages == 0)
			return;
		const auto counted = [&] {
			std::size_t pages = 0;
			for (const auto &held : spaces)
				pages += held->code_pages.size();
			return pages;
		};
		if (counted() <= maximum_tracked_pages)
			return;
		for (auto &held : spaces)
			release_given_up(*held);
		while (counted() > maximum_tracked_pages) {
			const auto largest = std::max_element(spaces.begin(), spaces.end(),
				[](const auto &left, const auto &right) {
					return left->code_pages.size() < right->code_pages.size();
				});
			(*largest)->lose_code();
			++code_page_reclaims;
		}
	}

	Impl(const ::uml::platform::HostCapabilities &host, const FexEngineOptions &options)
		: code_memory{2 * checked_maximum_spaces(options) + 2},
		  region_route{::uml::cpu::jit_memory::debugger_route()},
		host_features{fex_host_features(host)},
		translated_store{options.translated_store},
		  code_map{CodeMapRecorder::open(options.code_map_path != nullptr ?
			  options.code_map_path : std::getenv("DARWIN_UML_X86_JIT_CODE_MAP"),
			  options.code_map_page_limit)},
		  store_scratch{translated_store && translated_store->available() && !code_map ?
			  new (std::nothrow) StoreScratch : nullptr},
		  code_bytes_per_node{options.code_bytes_per_node},
		  code_pool_bytes{checked_code_pool_bytes(options)},
		  code_pool_start_bytes{options.code_pool_start_bytes},
		  lookup_l1_entries{options.lookup_l1_entries != 0 ? options.lookup_l1_entries :
			  ::uml::cpu::jit_memory::debugger_route() ? region_lookup_l1_entries : 0U},
		  maximum_spaces{checked_maximum_spaces(options)},
		  awake_spaces{options.awake_spaces != 0 ?
			  std::min(options.awake_spaces, maximum_spaces) : maximum_spaces},
		  generation_live{options.generation_live},
		  maximum_tracked_pages{code_pool_bytes != 0 ?
			  maximum_tracked_pages_for(code_pool_bytes) : 0U}
	{
		if (store_scratch)
			::uml::platform::noteX86JitTimed();
	}

	/* The scope every call that may allocate, write or free executable
	 * memory runs in; none off the region route. */
	[[nodiscard]] CodeMemoryScope memory_scope() noexcept
	{
		return CodeMemoryScope{region_route ? &code_memory : nullptr};
	}

	[[nodiscard]] bool gone(const Space &space) const noexcept
	{
		return generation_live != nullptr && !generation_live(space.generation);
	}

	[[nodiscard]] static std::uint64_t restarts(const Space &space) noexcept
	{
		return space.thread != nullptr ? space.thread->CurrentFrame->Embedder.CodeBufferRestarts : 0;
	}

	[[nodiscard]] static std::uint64_t wraps(const Space &space) noexcept
	{
		return space.thread != nullptr ? space.thread->CurrentFrame->Embedder.CodeBufferWraps : 0;
	}

	[[nodiscard]] static std::uint64_t splits(const Space &space) noexcept
	{
		return space.thread != nullptr ? space.thread->CurrentFrame->Embedder.CodeBufferSplits : 0;
	}

	/* The space for `generation` and `mode` with `orders_stores` in
	 * floating-point mode `fp_mode`, or with `any` in any ordering and mode. */
	[[nodiscard]] Space *find(unsigned long generation, ExecutionMode mode, bool orders_stores,
		std::uint32_t fp_mode, bool any = false) noexcept
	{
		for (auto &space : spaces)
			if (space->generation == generation && space->mode == mode &&
				(any || (space->orders_stores == orders_stores && space->fp_mode == fp_mode)))
				return space.get();
		return nullptr;
	}

	/* The address space's space that differs from `key` only in checking more
	 * of FS and GS, now of that key: a process that sets up its TLS keeps the
	 * space it started in. */
	[[nodiscard]] Space *narrow(unsigned long generation, ExecutionMode mode, bool orders_stores,
		std::uint32_t key) noexcept
	{
		for (auto &space : spaces)
			if (space->generation == generation && space->mode == mode && space->orders_stores == orders_stores &&
				(space->fp_mode & ~space_checks) == (key & ~space_checks) &&
				(key & ~space->fp_mode & space_checks) == 0) {
				space->set_checks(key);
				return space.get();
			}
		return nullptr;
	}

	[[nodiscard]] Space *create(unsigned long generation, ExecutionMode mode, bool orders_stores,
		std::uint32_t fp_mode) noexcept;
	void publish_code_write(Space &space, std::uint64_t address, std::size_t size) noexcept;
	void apply_code_changes(Space &space, const AddressSpaceChanges &changes) noexcept;
	[[nodiscard]] bool drop_changed_pages(
		Space &space, const AddressSpaceChanges &changes) noexcept;
};

namespace {

bool Space::refuse_code_page() noexcept
{
	++consecutive_failures;
	if (diagnostics != nullptr) {
		++diagnostics->registration_failures;
		diagnostics->consecutive_registration_failures = consecutive_failures;
	}
	if (consecutive_failures >= FexEngine::registration_failure_limit && !failed) {
		failed = true;
		if (diagnostics != nullptr)
			++diagnostics->failed_spaces;
		std::fputs("Darwin x86 JIT: registering the frames of an address "
			"space failed too often in a row\n", stderr);
	}
	return false;
}

bool Space::hold_code_page(std::uint64_t page) noexcept
{
	/* A compile runs between two guest instructions, with no store translated
	 * and pending, so neither registration below need wait for this
	 * participant to leave the engine: the epoch is even for both, because a
	 * registration that owes a writer waits for every participant inside the
	 * engine, and two vCPUs each waiting with an odd epoch would wait for
	 * each other until the deadline. */
	const bool inside = (participant.engine_epoch.load(std::memory_order_relaxed) & 1U) != 0;
	if (inside)
		participant.engine_epoch.fetch_add(1, std::memory_order_release);
	const struct Reenter final {
		Space &space;
		bool inside;
		~Reenter()
		{
			if (inside)
				space.participant.engine_epoch.fetch_add(1, std::memory_order_seq_cst);
		}
	} reenter{*this, inside};
	/* A frame holder catches stores through other mappings. A settled
	 * registry hold is also required for a sibling's store at this VA. */
	if (!registry)
		return refuse_code_page();
	auto registration = register_frame(
		*engine->memory, engine->execution_context, &participant, page);
	if (diagnostics != nullptr)
		++diagnostics->frame_registrations;
	if (registration.status == FrameRegistration::failed ||
		registration.status == FrameRegistration::refused)
		return refuse_code_page();
	if (!code_pages.contains(page)) {
		if (!registry->add(page, &participant).settled) {
			registry->remove(page);
			/* An expired epoch can refuse every retry immediately. Pause
			 * before reporting the retryable fault, with our epoch even
			 * and the registry unlocked. The Mach wait allows hibernate
			 * to suspend this thread while it sleeps. */
			mach_timebase_info_data_t base{};
			(void)mach_timebase_info(&base);
			const auto deadline = mach_absolute_time() +
				1'000'000ULL * base.denom / base.numer;
			while (mach_wait_until(deadline) == KERN_ABORTED &&
			       mach_absolute_time() < deadline) {
			}
			return false;
		}
		try {
			code_pages.insert(page);
		} catch (...) {
			/* The count can never be returned: the page stays held,
			 * which costs publications, not correctness. */
			code_pages_incomplete = true;
		}
	}
	consecutive_failures = 0;
	if (diagnostics != nullptr)
		diagnostics->consecutive_registration_failures = 0;
	/* A frame registration can still owe an alias writer. Its pending
	 * stores are handled by the existing hand-over invalidation. */
	for (const auto &wait : registration.stuck)
		note_stuck(page, wait.registry, wait.settlement);
	if (registration.stuck_lost) {
		const bool had = has_stuck();
		stuck_lost = true;
		if (!had && stuck_spaces != nullptr)
			++*stuck_spaces;
	}
	return true;
}

bool Space::stores_publish(GuestAddressSpace &memory, std::uint64_t address) const
{
	if (publishes_by_page(memory, address))
		return true;
	::uml::memory::FrameFill frame;
	return memory.frame_fill(address, engine->execution_context, frame) && frame.other_holder;
}

FEXCore::HLE::ExecutableRangeInfo EmbeddedSyscallHandler::QueryGuestExecutableRange(
	Core::InternalThreadState *, uint64_t address)
{
	auto *memory = space_.engine->memory;
	const auto page = address & guest_page_mask;
	if (memory == nullptr || !memory->is_executable(page)) {
		space_.fetch_fault = address;
		return {};
	}
	auto *host = memory->atomic_pointer(page, 1, MemoryAccess::execute);
	if (host == nullptr) {
		space_.fetch_fault = address;
		return {};
	}
	if (!space_.hold_code_page(page)) {
		space_.fetch_fault = address;
		return {};
	}
	return {page, guest_page_size, false, reinterpret_cast<const uint8_t *>(host)};
}

#if UML_X86_TRANSLATED_CODE_MEASUREMENT
void observe_store_publication(void *context, std::uint64_t entry, std::uint64_t begin,
	std::uint64_t length, bool placed) noexcept
{
	auto &space = *static_cast<Space *>(context);
	const auto mode = (static_cast<std::uint64_t>(space.fp_mode) << 2) |
		(static_cast<std::uint64_t>(space.orders_stores) << 1) |
		static_cast<std::uint64_t>(space.mode == ExecutionMode::compat32);
	auto &observer = space.engine->store_observer;
	if (placed) {
		observer.placed(space.generation, mode, entry);
		return;
	}
	if (length == 0 || length > UINT16_MAX || begin + length < begin || entry < begin ||
	    entry >= begin + length) {
		observer.compiled(space.generation, mode, entry, 0, 0, std::nullopt);
		return;
	}
	std::uint64_t fingerprint = 14695981039346656037ULL;
	for (auto cursor = begin; cursor < begin + length;) {
		const auto linear = space.linear(cursor);
		const auto count = std::min(begin + length - cursor, guest_page_size - (linear & (guest_page_size - 1)));
		const auto *memory = reinterpret_cast<const unsigned char *>(space.engine->memory->atomic_pointer(
			linear, count, MemoryAccess::execute));
		if (memory == nullptr) {
			observer.compiled(space.generation, mode, begin, length, entry - begin, std::nullopt);
			return;
		}
		for (std::size_t i = 0; i < count; ++i)
			fingerprint = (fingerprint ^ __atomic_load_n(memory + i, __ATOMIC_RELAXED)) * 1099511628211ULL;
		cursor += count;
	}
	observer.compiled(space.generation, mode, begin, length, entry - begin, fingerprint);
}
#endif

FEXCore::Context::StoreCompileScratch &EmbeddedSyscallHandler::Scratch() noexcept
{
	return space_.engine->store_scratch->compile;
}

void EmbeddedSyscallHandler::Begin(std::uint64_t rip, FEXCore::Context::StoreConfiguration config) noexcept
{
	const auto mode = (static_cast<std::uint64_t>(space_.fp_mode) << 2) |
		(static_cast<std::uint64_t>(space_.orders_stores) << 1) |
		static_cast<std::uint64_t>(space_.mode == ExecutionMode::compat32);
	store_request_ = {rip, mode, config};
	store_stamp_.reset();
	timed_from_ = ++space_.engine->store_requests % timed_store_requests == 0 ?
		clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) : 0;
}

bool EmbeddedSyscallHandler::pending_store_writer() const noexcept
{
	const auto page = store_request_.rip & guest_page_mask;
	return space_.stuck_lost || std::ranges::any_of(space_.stuck, [page](const auto &record) {
		return std::ranges::find(record.pages, page) != record.pages.end();
	});
}

bool EmbeddedSyscallHandler::Lookup(TranslatedCodeStore::Page page,
	FEXCore::Context::StoredCode &unit) noexcept
{
	// FEX has taken the destination's executable frame and registry holds.
	auto &engine = *space_.engine;
	::uml::memory::ExtendedCodePageStamp stamp;
	if (pending_store_writer() ||
	    !engine.memory->extended_code_page_stamp(store_request_.rip, engine.execution_context, stamp))
		return false;
	store_stamp_ = stamp;
	return engine.translated_store->lookup(store_request_, page, engine.store_scratch->copy, unit, store_placement_);
}

bool EmbeddedSyscallHandler::ReadyToPublish() noexcept
{
	auto &engine = *space_.engine;
	::uml::memory::ExtendedCodePageStamp current;
	return store_stamp_ && !space_.fetch_fault && !pending_store_writer() &&
		engine.memory->extended_code_page_stamp(store_request_.rip, engine.execution_context, current) &&
		current.stamp == store_stamp_->stamp && current.epoch == store_stamp_->epoch;
}

void EmbeddedSyscallHandler::Compiled(TranslatedCodeStore::Page page,
	const FEXCore::Context::StoreReadRecord &reads, const FEXCore::Context::StoreEmission *emission) noexcept
{
	auto &engine = *space_.engine;
	if (emission && ReadyToPublish())
		engine.translated_store->compiled(store_request_, page, reads, *emission,
			engine.store_scratch->recorded);
}

void EmbeddedSyscallHandler::Placed() noexcept
{
	++space_.engine->diagnostics.translated_code_placements;
	space_.engine->figures.placed.fetch_add(1, std::memory_order_relaxed);
	space_.engine->translated_store->placed(store_placement_);
}

void EmbeddedSyscallHandler::End() noexcept
{
	store_stamp_.reset();
	if (timed_from_ == 0)
		return;
	space_.engine->figures.timedNs.fetch_add(
		(clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - timed_from_) * timed_store_requests,
		std::memory_order_relaxed);
	timed_from_ = 0;
}

std::optional<FEXCore::ExecutableFileSectionInfo> EmbeddedSyscallHandler::LookupExecutableFileSection(
	Core::InternalThreadState *, uint64_t address)
{
	/* FEXCore asks here once for every block it compiles to keep, with the
	 * store or without, and for nothing else: a placed one never comes here,
	 * and neither does a single instruction run, which is counted where it
	 * is dispatched. */
	space_.engine->figures.made.fetch_add(1, std::memory_order_relaxed);
	auto *recorder = space_.engine->code_map.get();
	auto *memory = space_.engine->memory;
	if (recorder == nullptr || memory == nullptr)
		return std::nullopt;
	const auto page = address & guest_page_mask;
	const auto *host = memory->atomic_pointer(page, code_page_size,
		MemoryAccess::execute);
	if (host == nullptr)
		return std::nullopt;
	/* The page's content names the file: the block's offset in the page is
	 * what the map records. */
	const auto digest = code_page_digest(
		std::span<const std::byte, code_page_size>{host, code_page_size});
	try {
		const auto *file = recorder->file_of(digest);
		if (file == nullptr)
			return std::nullopt;
		return FEXCore::ExecutableFileSectionInfo{
			*file, page, page, page + guest_page_size};
	} catch (...) {
		return std::nullopt;
	}
}

/* An exit from inside a unit: RIP names the instruction it stopped at, and
 * that instruction and the rest of its unit, whose entry charged the budget
 * for them, have not retired. A missed access passes no RIP but miss_return,
 * the host address its miss path returns to. */
struct ExitAt final {
	std::uint64_t rip;
	std::uint64_t unretired;
	std::uint64_t miss_return{};
};

void record_exit(Core::CpuStateFrame &frame, ExitAt at) noexcept
{
	/* The word before the return address is the missed instruction's, which
	 * the unit's RIP entries name. Only an exit pays for reading them, never
	 * a miss that resumes. */
	frame.State.rip = at.miss_return == 0 ? at.rip :
		frame.Thread->CTX->RestoreRIPFromHostPC(frame.Thread, at.miss_return - 4);
	frame.Embedder.Unretired += static_cast<std::int64_t>(at.unretired);
}

void record_fault(Core::CpuStateFrame &frame, FaultInfo fault, ExitAt at) noexcept
{
	frame.Embedder.FaultAddress = fault.address;
	frame.Embedder.FaultAccess = static_cast<std::uint32_t>(fault.access);
	frame.Embedder.ExitReason = Core::EMBEDDER_EXIT_MEMORY_FAULT;
	record_exit(frame, at);
}

void record_fault(Core::CpuStateFrame &frame, GuestAddressSpace &memory,
	std::uint64_t address, MemoryAccess access, ExitAt at) noexcept
{
	if (memory.has_fault()) {
		const auto fault = memory.last_fault();
		record_fault(frame, {fault.address, fault.access}, at);
	} else {
		record_fault(frame, {address, access}, at);
	}
}

void record_unsupported(Core::CpuStateFrame &frame, std::uint64_t address, ExitAt at) noexcept
{
	frame.Embedder.FaultAddress = address;
	frame.Embedder.ExitReason = Core::EMBEDDER_EXIT_UNSUPPORTED;
	record_exit(frame, at);
}

/* The bytes of a guest range before it wraps: all of them, but for a
 * compat32 access that runs past 4 GiB and goes on at 0. */
[[nodiscard]] std::size_t bytes_before_wrap(ExecutionMode mode, std::uint64_t address,
	std::size_t size) noexcept
{
	constexpr std::uint64_t end = std::uint64_t{1} << 32;
	return mode == ExecutionMode::compat32 && address < end && size > end - address ?
		static_cast<std::size_t>(end - address) : size;
}

[[nodiscard]] bool validate_guest(ExecutionMode mode, GuestAddressSpace &memory,
	std::uint64_t address, std::size_t size, MemoryAccess access)
{
	const auto first = bytes_before_wrap(mode, address, size);
	return memory.validate_access(address, first, access) &&
		(first == size || memory.validate_access(0, size - first, access));
}

[[nodiscard]] bool read_guest(ExecutionMode mode, GuestAddressSpace &memory,
	std::uint64_t address, std::span<std::byte> data)
{
	const auto first = bytes_before_wrap(mode, address, data.size());
	return memory.read(address, data.first(first)) &&
		(first == data.size() || memory.read(0, data.subspan(first)));
}

/* A range that wraps is checked whole before either part is written, so a
 * refused page leaves memory as it was. */
[[nodiscard]] bool write_guest(ExecutionMode mode, GuestAddressSpace &memory,
	std::uint64_t address, std::span<const std::byte> data)
{
	const auto first = bytes_before_wrap(mode, address, data.size());
	if (first == data.size())
		return memory.write(address, data);
	return validate_guest(mode, memory, address, data.size(), MemoryAccess::write) &&
		memory.write(address, data.first(first)) &&
		memory.write(0, data.subspan(first));
}

/* A publishing store into the guest code of the unit running now, unless
 * that unit is one instruction: the unit would go on to run what the store
 * replaces, or run it again after a loop back to its entry. The store has
 * not happened; run() runs its instruction again as a unit of its own, after
 * which the dispatch fetches afresh. */
[[nodiscard]] bool part_ends_unit(Space &space, GuestAddressSpace &memory,
	std::uint64_t address, std::size_t size)
{
	bool publishes = false;
	for (auto page = address & guest_page_mask; page < address + size; page += guest_page_size)
		publishes = publishes || space.stores_publish(memory, page);
	if (!publishes || space.context->IsCurrentBlockSingleInst(space.thread))
		return false;
	if (space.context->IsAddressInCurrentBlock(space.thread, address, size))
		return true;
	/* The same frame at another address of this address space: a holder
	 * there that lies in the unit would run the old bytes after the store. */
	for (auto page = address & guest_page_mask; page < address + size; page += guest_page_size) {
		const auto begin = std::max(page, address);
		const auto length = std::min<std::uint64_t>(page + guest_page_size, address + size) - begin;
		std::array<std::uint64_t, 32> own;
		::uml::memory::FramePublication holders;
		if (!memory.frame_own_holders(begin, length, space.engine->execution_context, own.data(),
			own.size(), holders))
			continue;
		if (holders.overflow)
			return true;
		for (std::size_t index = 0; index < holders.own_count; ++index)
			if (space.context->IsAddressInCurrentBlock(space.thread, own[index], length))
				return true;
	}
	return false;
}

[[nodiscard]] bool store_ends_unit(Space &space, GuestAddressSpace &memory,
	std::uint64_t address, std::size_t size)
{
	const auto first = bytes_before_wrap(space.mode, address, size);
	return part_ends_unit(space, memory, address, first) ||
		(first != size && part_ends_unit(space, memory, 0, size - first));
}

/* Publishes a store that has landed, each page of it that asks for that. */
void publish_store(Space &space, GuestAddressSpace &memory, std::uint64_t address,
	std::size_t size) noexcept
{
	const auto first = bytes_before_wrap(space.mode, address, size);
	for (auto page = address & guest_page_mask; page < address + first; page += guest_page_size)
		if (space.stores_publish(memory, page))
			space.engine->publish_code_write(space, std::max(page, address),
				std::min<std::uint64_t>(page + guest_page_size, address + first) - std::max(page, address));
	if (first != size && space.stores_publish(memory, 0))
		space.engine->publish_code_write(space, 0, size - first);
}

void record_code_write(Core::CpuStateFrame &frame, ExitAt at) noexcept
{
	frame.Embedder.ExitReason = Core::EMBEDDER_EXIT_CODE_WRITE;
	record_exit(frame, at);
}

/* Makes a store whose bytes the cold path put in the bounce buffer
 * (Core::EMBEDDER_ACCESS_VALUE), as its own instruction would: after every
 * access before it, which an ordered space's release store promises and an
 * unordered space loses nothing by, and in one access where x86 makes it
 * single-copy atomic. */
void store_from_bounce(std::byte *to, const std::byte *from, std::size_t size) noexcept
{
	std::atomic_thread_fence(std::memory_order_release);
	std::uint64_t low{};
	std::uint64_t high{};
	std::memcpy(&low, from, std::min<std::size_t>(size, 8));
	if (size > 8)
		std::memcpy(&high, from + 8, std::min<std::size_t>(size - 8, 8));
	switch (size) {
	case 1:
		__asm__ volatile("strb %w1, [%0]" : : "r"(to), "r"(low) : "memory");
		return;
	case 2:
		__asm__ volatile("strh %w1, [%0]" : : "r"(to), "r"(low) : "memory");
		return;
	case 4:
		__asm__ volatile("str %w1, [%0]" : : "r"(to), "r"(low) : "memory");
		return;
	case 8:
		__asm__ volatile("str %1, [%0]" : : "r"(to), "r"(low) : "memory");
		return;
	case 16:
		/* FEAT_LSE2, which the engine requires, makes it single-copy
		 * atomic when aligned, as x86 does an aligned SSE store. */
		__asm__ volatile("stp %1, %2, [%0]" : : "r"(to), "r"(low), "r"(high) : "memory");
		return;
	default:
		std::memcpy(to, from, size);
		return;
	}
}

/* A locked operand across a 16-byte granule, which no exclusive access
 * covers: as in the gadget engine, an ordinary load and store under the
 * process-wide split-operand lock, which makes it atomic against every other
 * such operand on any vCPU, in either engine. The first call loads the
 * operand into the bounce buffer, checks it for the store, and returns the
 * copy with the lock held; the op runs on the copy, and the COMMIT call stores
 * it back and unlocks. A fault in the first call leaves memory unchanged.
 *
 * x86's LOCK is a full barrier and the lock's acquire and release are not, so
 * a fence stands before the one and after the other. */
uintptr_t split_operand(Core::CpuStateFrame &frame, Space &space, GuestAddressSpace &memory,
	std::uint64_t address, std::size_t size, std::uint64_t info, ExitAt at)
{
	auto *bounce = reinterpret_cast<std::byte *>(frame.Embedder.Bounce);
	/* The op ran on the operand itself, in guest code, and has landed. */
	if ((info & Core::EMBEDDER_ACCESS_COMMIT) != 0 && frame.Embedder.PublishAfter != 0) {
		frame.Embedder.PublishAfter = 0;
		space.engine->publish_code_write(space, space.publish_address, space.publish_size);
		return 1;
	}
	if ((info & Core::EMBEDDER_ACCESS_COMMIT) != 0) {
		const auto stored = space.split_address;
		const auto length = space.split_size;
		/* The run holds the address space's execution gate, so the mapping
		 * checked for this store has not changed. */
		const bool written = write_guest(space.mode, memory, stored,
			std::span<const std::byte>{bounce, length});
		if (written)
			publish_store(space, memory, stored, length);
		split_operand_lock.unlock();
		std::atomic_thread_fence(std::memory_order_seq_cst);
		if (!written) {
			record_fault(frame, memory, stored, MemoryAccess::write, at);
			return 0;
		}
		return 1;
	}
	if (size > sizeof(frame.Embedder.Bounce)) {
		record_unsupported(frame, address, at);
		return 0;
	}
	if (store_ends_unit(space, memory, address, size)) {
		record_code_write(frame, at);
		return 0;
	}
	std::atomic_thread_fence(std::memory_order_seq_cst);
	split_operand_lock.lock();
	/* A locked operand faults as a write, on the first byte its pages refuse
	 * in operand order: the write check comes before the copy, so a lower
	 * page's refusal wins over a higher page's. */
	if (!validate_guest(space.mode, memory, address, size, MemoryAccess::write) ||
	    !read_guest(space.mode, memory, address, std::span<std::byte>{bounce, size})) {
		split_operand_lock.unlock();
		const auto refused = memory.has_fault() ? memory.last_fault().address : address;
		record_fault(frame, {refused, MemoryAccess::write}, at);
		return 0;
	}
	space.split_address = address;
	space.split_size = size;
	return reinterpret_cast<uintptr_t>(bounce);
}

void fill_read_entry(Space &space, std::uint64_t address, const std::byte *pointer) noexcept
{
	const auto page = address >> 12U;
	auto &entry = space.tlb_entry(page);
	entry.ReadDelta = reinterpret_cast<std::uint64_t>(pointer) - address;
	entry.ReadTag = ~page;
}

/* Fills the write entry of `address`'s page, whose byte there is at
 * `pointer`, unless a store to the page owes a publication: false then, and
 * no entry.
 *
 * A page some translator holds code for never gets a write entry, so each
 * store to it comes to the miss handler and publishes once it has landed: a
 * vCPU that took a publication made before the store and translated the page
 * again would keep the old bytes. The registry is shared with the other
 * vCPUs, one of which may be adding this very page, so the entry is settled
 * like a sequence lock: fill, then re-read the change count, and take the
 * entry back if it moved. The adder retires this entry after its own count
 * bump, so either it sees the fill or the fill sees the bump. */
[[nodiscard]] bool fill_write_entry(Space &space, GuestAddressSpace &memory,
	std::uint64_t address, const std::byte *pointer)
{
	const auto page = address >> 12U;
	const auto delta = reinterpret_cast<std::uint64_t>(pointer) - address;
	auto &entry = space.tlb_entry(page);
	for (;;) {
		const auto changes = space.code_changes();
		/* A frame that a translator holds at another address owes this
		 * store a publication whatever this page holds: it is read with
		 * the fill and settled like the registry's count. */
		::uml::memory::FrameFill fill;
		const bool framed = memory.frame_fill(address, space.engine->execution_context, fill);
		if (space.publishes_by_page(memory, address) || (framed && fill.other_holder))
			return false;
		std::atomic_ref<std::uint64_t>{entry.WriteDelta}.store(delta, std::memory_order_relaxed);
		std::atomic_ref<std::uint64_t>{entry.WriteTag}.store(~page, std::memory_order_relaxed);
		std::atomic_thread_fence(std::memory_order_seq_cst);
		if (space.code_changes() == changes && (!framed || memory.frame_fill_unchanged(fill)))
			return true;
		std::atomic_ref<std::uint64_t>{entry.WriteTag}.store(0, std::memory_order_relaxed);
	}
}

/* Completes an ordered load or store that crosses a 16-byte granule within
 * one page on the host bytes its software TLB entry names, filling the entry
 * when it has none. A write entry stands only while no store to its page owes
 * a publication, so such a store asks nothing about code. False when the page
 * refuses the access or a store there owes a publication.
 *
 * The bounce buffer holds a store's bytes and takes a load's, and the
 * access's own release or acquire instruction then runs on it. The copy adds
 * what that instruction cannot: a store after every access before it, and a
 * load before every access after it. */
[[nodiscard]] bool ordered_split_in_page(Space &space, GuestAddressSpace &memory,
	std::uint64_t address, std::size_t size, bool store, bool writes, std::byte *bounce)
{
	const auto page = address >> 12U;
	auto &entry = space.tlb_entry(page);
	std::byte *host = nullptr;
	/* Another vCPU retires a write entry; only this one fills either. */
	if (!writes) {
		if (entry.ReadTag == ~page)
			host = reinterpret_cast<std::byte *>(address + entry.ReadDelta);
	} else if (std::atomic_ref<std::uint64_t>{entry.WriteTag}.load(std::memory_order_relaxed) == ~page) {
		host = reinterpret_cast<std::byte *>(address +
			std::atomic_ref<std::uint64_t>{entry.WriteDelta}.load(std::memory_order_relaxed));
	}
	if (host == nullptr) {
		host = memory.atomic_pointer(address, size, writes ? MemoryAccess::write : MemoryAccess::read);
		if (host == nullptr)
			return false;
		if (!writes)
			fill_read_entry(space, address, host);
		else if (!fill_write_entry(space, memory, address, host))
			return false;
	}
	if (store) {
		store_from_bounce(host, bounce, size);
	} else {
		std::memcpy(bounce, host, size);
		std::atomic_thread_fence(std::memory_order_acquire);
	}
	return true;
}

/* Returns the host address of a guest access the software TLB missed, or 0
 * after recording why the dispatch must end. */
uintptr_t translate_miss(Core::CpuStateFrame *frame, std::uint64_t address, std::uint64_t info)
{
	auto &space = *reinterpret_cast<Space *>(frame->Embedder.HostContext);
	auto &engine = *space.engine;
	auto &memory = *engine.memory;
	/* The backend forms a compat32 address in 64 bits; the TLB holds only
	 * wrapped ones, so an access past 4 GiB always comes here. The COMMIT
	 * call passes the bounce address, which is no guest address. */
	if ((info & Core::EMBEDDER_ACCESS_COMMIT) == 0)
		address = space.linear(address);
	const auto size = static_cast<std::size_t>(info & Core::EMBEDDER_ACCESS_SIZE_MASK);
	const bool store = (info & Core::EMBEDDER_ACCESS_WRITE) != 0;
	const bool writes = (info & (Core::EMBEDDER_ACCESS_WRITE | Core::EMBEDDER_ACCESS_ATOMIC |
		Core::EMBEDDER_ACCESS_READ_WRITE)) != 0;
	const bool atomic = (info & Core::EMBEDDER_ACCESS_ATOMIC) != 0;
	const bool ordered = (info & Core::EMBEDDER_ACCESS_ORDERED) != 0;
	const bool granule_split = (address & 15U) + size > 16U;
	const auto access = writes ? MemoryAccess::write : MemoryAccess::read;
	const ExitAt at{0, info >> Core::EMBEDDER_ACCESS_UNRETIRED_SHIFT, frame->Embedder.MissReturn};

	/* The COMMIT call passes the bounce address, which is no guest
	 * address; it is recognised by its flag alone. */
	if ((info & Core::EMBEDDER_ACCESS_COMMIT) != 0 || (atomic && granule_split))
		return split_operand(*frame, space, memory, address, size, info, at);

	/* An ordered (TSO) access across a granule completes through the bounce
	 * buffer: x86 makes no single-copy promise for it, and LDAPR/STLR would
	 * raise an alignment fault. */
	const bool ordered_split = ordered && granule_split;
	if (!ordered_split && (address & ~guest_page_mask) + size <= guest_page_size) {
		auto *pointer = memory.atomic_pointer(address, size, access);
		if (pointer == nullptr) {
			record_fault(*frame, memory, address, access, at);
			return 0;
		}
		if (!writes) {
			fill_read_entry(space, address, pointer);
			return reinterpret_cast<uintptr_t>(pointer);
		}
		if (fill_write_entry(space, memory, address, pointer))
			return reinterpret_cast<uintptr_t>(pointer);
		/* The page's stores publish. */
		if (store_ends_unit(space, memory, address, size)) {
			record_code_write(*frame, at);
			return 0;
		}
		/* A store the cold path left in the bounce buffer lands here, and
		 * the store's own code then writes the bounce buffer again. */
		if ((info & Core::EMBEDDER_ACCESS_VALUE) != 0) {
			store_from_bounce(pointer, reinterpret_cast<std::byte *>(frame->Embedder.Bounce), size);
			engine.publish_code_write(space, address, size);
			return reinterpret_cast<uintptr_t>(frame->Embedder.Bounce);
		}
		/* A locked op runs on the operand in the cold path, whose COMMIT
		 * call then publishes. */
		if (atomic) {
			space.publish_address = address;
			space.publish_size = size;
			frame->Embedder.PublishAfter = 1;
			return reinterpret_cast<uintptr_t>(pointer);
		}
		/* The load of a read-modify-write publishes nothing: its store
		 * comes here again. Every store's own access hands over its bytes,
		 * so a write access without them is a probe, which stores nothing
		 * (CLZERO, which would be another, is not decoded). */
		return reinterpret_cast<uintptr_t>(pointer);
	}

	/* A plain access across two guest pages completes through the bounce
	 * buffer, with the address space's own fault order. */
	if (atomic || size > sizeof(frame->Embedder.Bounce)) {
		record_unsupported(*frame, address, at);
		return 0;
	}
	auto *bounce = reinterpret_cast<std::byte *>(frame->Embedder.Bounce);
	if (ordered_split && (address & ~guest_page_mask) + size <= guest_page_size &&
		ordered_split_in_page(space, memory, address, size, store, writes, bounce))
		return reinterpret_cast<uintptr_t>(bounce);
	if (ordered)
		std::atomic_thread_fence(std::memory_order_seq_cst);
	if (store) {
		if (store_ends_unit(space, memory, address, size)) {
			record_code_write(*frame, at);
			return 0;
		}
		if (!write_guest(space.mode, memory, address, std::span<const std::byte>{bounce, size})) {
			record_fault(*frame, memory, address, MemoryAccess::write, at);
			return 0;
		}
		publish_store(space, memory, address, size);
	} else {
		/* The load of a read-modify-write checks its store first. */
		if ((info & Core::EMBEDDER_ACCESS_READ_WRITE) != 0) {
			if (!validate_guest(space.mode, memory, address, size, MemoryAccess::write)) {
				record_fault(*frame, memory, address, MemoryAccess::write, at);
				return 0;
			}
			if (store_ends_unit(space, memory, address, size)) {
				record_code_write(*frame, at);
				return 0;
			}
		}
		if (!read_guest(space.mode, memory, address, std::span<std::byte>{bounce, size})) {
			record_fault(*frame, memory, address, MemoryAccess::read, at);
			return 0;
		}
	}
	if (ordered)
		std::atomic_thread_fence(std::memory_order_seq_cst);
	return reinterpret_cast<uintptr_t>(bounce);
}

/* The TLB-miss helper the backend's shared stub calls. */
uintptr_t embedder_tlb_miss(Core::CpuStateFrame *frame, std::uint64_t address, std::uint64_t info)
{
	const auto host = translate_miss(frame, address, info);
	if (host == 0 && (info & Core::EMBEDDER_ACCESS_GATHER) != 0 &&
		frame->Embedder.ExitReason == Core::EMBEDDER_EXIT_MEMORY_FAULT)
		reinterpret_cast<Space *>(frame->Embedder.HostContext)->gather_fault = true;
	return host;
}

static_assert(static_cast<unsigned>(FpKind::rsqrt) == Core::EMBEDDER_FP_RSQRT &&
	static_cast<unsigned>(FpKind::narrow) == Core::EMBEDDER_FP_NARROW &&
	static_cast<unsigned>(FpKind::half_narrow) == Core::EMBEDDER_FP_HALF_NARROW &&
	fp_fma_negate_odd_addends == Core::EMBEDDER_FP_FMA_NEGATE_ODD_ADDENDS &&
	fp_cmp_vex == Core::EMBEDDER_FP_CMP_VEX && fp_comis_quiet == Core::EMBEDDER_FP_COMIS_QUIET &&
	fp_to_int_truncate == Core::EMBEDDER_FP_TO_INT_TRUNCATE && fp_to_int64 == Core::EMBEDDER_FP_TO_INT64 &&
	fp_from_int64 == Core::EMBEDDER_FP_FROM_INT64,
	"the model's kinds and flags are FEXCore's");

constexpr std::uint8_t simd_error_vector = 19;

/* While a dispatch runs, the host's FPSR accumulates the guest's MXCSR
 * exception flags: the dispatch clears it as it starts and folds it into
 * MXCSR as it ends, FEXCore's translations fold it into the MXCSR STMXCSR,
 * FXSAVE and XSAVE store, and LDMXCSR, FXRSTOR and XRSTOR clear it. Under
 * Core::EMBEDDER_FP_MODE_CHECK_ALL the helper settles every instruction's
 * flags into MXCSR instead, and FPSR's are not the guest's. */
[[nodiscard]] std::uint64_t read_fpsr() noexcept
{
	std::uint64_t value;
	asm volatile("mrs %0, fpsr" : "=r"(value));
	return value;
}

void write_fpsr(std::uint64_t value) noexcept
{
	asm volatile("msr fpsr, %0" : : "r"(value));
}

/* FPSR's IOC, DZC, OFC, UFC and IXC as MXCSR's IE, ZE, OE, UE and PE. IDC
 * is not DE: with FPCR.AH clear the host raises it for an input FPCR.FZ
 * flushes, where DAZ raises nothing. */
[[nodiscard]] constexpr std::uint32_t mxcsr_flags_for_fpsr(std::uint64_t fpsr) noexcept
{
	return static_cast<std::uint32_t>((fpsr & 0x1U) | ((fpsr & 0x1eU) << 1U));
}

/* Puts FPSR back to `value` as the scope ends. */
struct FpsrRestore final {
	std::uint64_t value;

	explicit FpsrRestore(std::uint64_t initial) noexcept : value(initial) {}
	FpsrRestore(const FpsrRestore &) = delete;
	FpsrRestore &operator=(const FpsrRestore &) = delete;
	~FpsrRestore()
	{
		if (read_fpsr() != value)
			write_fpsr(value);
	}
};

/* The cold path of an EmbedderFPCheck op: x86's result for the operation the
 * descriptor names, from the sources and host result in FPScratch, and the
 * flags it raises, which the host may lack, such as an FTZ flush's. While
 * MXCSR unmasks an exception, the check settles the instruction's
 * exceptions too, after its high part if it has two: it faults with #XM,
 * leaving its destination alone, or raises the flags of the masked ones.
 * Under the special checks a part that no test sent here holds flags of
 * masked exceptions in FPSR: when its high part faults, the instruction
 * runs again with checks that send every part here.
 *
 * The model computes with host arithmetic, whose flags are not the guest's:
 * FPSR goes back to the guest's as the helper returns, and when it abandons
 * the instruction, to its value before the instruction, whose computation
 * may have raised flags x86's fault never does. Under DAZ without FTZ,
 * FPCR.FZ flushes a result x86 keeps, raising underflow where the result is
 * exact, and every flushed result comes here: FPSR goes back to its value
 * before the part of the instruction the check covers, whose flags the
 * model's replace. */
std::uint64_t embedder_fp(Core::CpuStateFrame *frame, std::uint64_t descriptor, std::uint64_t guest_rip)
{
	FpsrRestore fpsr{read_fpsr()};
	FpOperation operation{};
	operation.kind = static_cast<FpKind>(descriptor & 0xffU);
	operation.element_bytes = 2U << ((descriptor >> Core::EMBEDDER_FP_ELEMENT_SHIFT) & 3U);
	operation.lanes = static_cast<std::uint32_t>((descriptor >> Core::EMBEDDER_FP_LANES_SHIFT) & 0xfU);
	operation.immediate = static_cast<std::uint8_t>(descriptor >> Core::EMBEDDER_FP_IMM_SHIFT);
	operation.flags = static_cast<std::uint8_t>(descriptor >> 24U);
	FpValues values{};
	auto *scratch = frame->Embedder.FPScratch;
	std::memcpy(values.sources.data(), scratch, sizeof(values.sources));
	std::memcpy(values.result.data(), scratch + Core::EMBEDDER_FP_SCRATCH_RESULT, values.result.size());
	const auto mxcsr = frame->State.mxcsr;
	auto steps = x86_fp_compute(operation, mxcsr, values);
	std::memcpy(scratch + Core::EMBEDDER_FP_SCRATCH_RESULT, values.result.data(), values.result.size());
	const auto unmasked = ~(mxcsr >> 7U) & 0x3fU;
	if ((mxcsr & (mxcsr_denormals_are_zero | mxcsr_flush_to_zero)) == mxcsr_denormals_are_zero &&
		(unmasked & 0x32U) == 0 && operation.kind != FpKind::rcp && operation.kind != FpKind::rsqrt)
		fpsr.value = frame->Embedder.FPSRPart;
	if (unmasked == 0) {
		frame->State.mxcsr = mxcsr | x86_fp_settle(steps, mxcsr).flags;
		return 0;
	}
	auto &space = *reinterpret_cast<Space *>(frame->Embedder.HostContext);
	if (frame->Embedder.FPPending != 0) {
		steps |= space.pending_fp;
		space.pending_fp = {};
		frame->Embedder.FPPending = 0;
	}
	if ((descriptor & Core::EMBEDDER_FP_PART_LOW) != 0) {
		space.pending_fp = steps;
		frame->Embedder.FPPending = 1;
		return 0;
	}
	const auto outcome = x86_fp_settle(steps, mxcsr);
	if (outcome.fault && (descriptor & Core::EMBEDDER_FP_PART_HIGH) != 0 && (unmasked & 0x32U) == 0 &&
		!space.fp_retrying) {
		frame->Embedder.ExitReason = Core::EMBEDDER_EXIT_FP_RETRY;
		record_exit(*frame, {guest_rip, descriptor >> Core::EMBEDDER_FP_UNRETIRED_SHIFT});
		fpsr.value = frame->Embedder.FPSRBefore;
		return 1;
	}
	frame->State.mxcsr = mxcsr | outcome.flags;
	if (!outcome.fault)
		return 0;
	space.fp_fault_vector = simd_error_vector;
	space.fp_fault_error = frame->State.mxcsr;
	frame->Embedder.ExitReason = Core::EMBEDDER_EXIT_FP_FAULT;
	record_exit(*frame, {guest_rip, descriptor >> Core::EMBEDDER_FP_UNRETIRED_SHIFT});
	fpsr.value = frame->Embedder.FPSRBefore;
	return 1;
}

/* REP MOVS and REP STOS: element by element in page-bounded chunks. On a
 * fault RCX, RSI and RDI hold the progress made and RIP the instruction, so
 * the guest restarts it where it stopped, as on x86. The backend passes each
 * operand as segment base plus offset, and the spilled state still holds the
 * offsets, so the registers take the progress without the bases. A compat32
 * count is ECX, and its operands wrap at 4 GiB. */
std::uint64_t run_string(Core::CpuStateFrame *frame, Space &space, const Core::EmbedderStringOp *op_pointer)
{
	auto &engine = *space.engine;
	auto &memory = *engine.memory;
	auto &op = *const_cast<Core::EmbedderStringOp *>(op_pointer);
	auto &gregs = frame->State.gregs;
	const std::size_t element = op.ElementSize;
	const bool backward = (static_cast<std::uint64_t>(op.Direction) & 2U) != 0;
	const bool copy = op.IsCopy != 0;
	const bool compat32 = space.mode == ExecutionMode::compat32;
	const auto dest_base = op.Dest - gregs[X86State::REG_RDI];
	const auto src_base = copy ? op.Src - gregs[X86State::REG_RSI] : 0;
	if (compat32)
		op.Count = static_cast<std::uint32_t>(op.Count);
	const ExitAt at{op.GuestRIP, op.Unretired};
	/* Under RFLAGS.AC a misaligned first element raises #AC before any
	 * moves, as in the gadget engine; the rest keep its alignment. */
	if ((space.fp_mode & Core::EMBEDDER_FP_MODE_ALIGNMENT) != 0 && op.Count != 0 &&
		((space.linear(op.Dest) | (copy ? space.linear(op.Src) : 0U)) & (element - 1U)) != 0) {
		frame->Embedder.ExitReason = Core::EMBEDDER_EXIT_ALIGNMENT_FAULT;
		record_exit(*frame, at);
		return 1;
	}
	/* An operand's register, from its segment address. */
	const auto offset = [&](std::uint64_t address, std::uint64_t base) {
		const auto value = address - base;
		return compat32 ? static_cast<std::uint32_t>(value) : value;
	};

	const auto save_progress = [&] {
		gregs[X86State::REG_RCX] = op.Count;
		gregs[X86State::REG_RDI] = offset(op.Dest, dest_base);
		if (copy)
			gregs[X86State::REG_RSI] = offset(op.Src, src_base);
	};
	const auto fail = [&](std::uint64_t address, MemoryAccess access) {
		record_fault(*frame, memory, address, access, at);
		save_progress();
		return std::uint64_t{1};
	};
	/* A chunk's pages refuse at the element the instruction is at, which
	 * downwards is not the chunk's low end: the address the memory was
	 * asked for, and records, is not the one to report. */
	const auto fail_element = [&](std::uint64_t address, MemoryAccess access) {
		record_fault(*frame, {address, access}, at);
		save_progress();
		return std::uint64_t{1};
	};
	/* Stops before elements that would store into the running unit's code,
	 * with the progress made, as between elements. */
	const auto code_write = [&] {
		record_code_write(*frame, at);
		save_progress();
		return std::uint64_t{1};
	};

	std::array<std::byte, 8> value{};
	std::memcpy(value.data(), &op.Value, sizeof(op.Value));
	/* Work between checks, in bytes. A long string spends the dispatch
	 * budget as it goes, though it retires once, and stops between elements,
	 * with RF, when the budget is gone or the kernel has an interrupt for
	 * this vCPU. */
	const std::uint64_t check_bytes = engine.stepping ? element : 64 * 1024;
	const auto charge = static_cast<std::int64_t>(std::max<std::uint64_t>(check_bytes / 64, 1));
	std::uint64_t since_check = 0;
	while (op.Count != 0) {
		if (since_check >= check_bytes) {
			since_check = 0;
			frame->Embedder.Budget -= charge;
			frame->Embedder.Unretired += charge;
			const bool interrupted = engine.interrupt != nullptr && engine.interrupt->state_pending();
			if (engine.stepping || interrupted || frame->Embedder.Budget <= 0) {
				frame->Embedder.ExitReason = Core::EMBEDDER_EXIT_YIELD;
				record_exit(*frame, at);
				save_progress();
				return 1;
			}
		}
		const auto dest_address = space.linear(op.Dest);
		const auto src_address = space.linear(op.Src);
		/* Elements that fit in the current page of each operand, walking
		 * in the string's direction. */
		const auto room = [&](std::uint64_t address) -> std::uint64_t {
			const auto page_offset = address & ~guest_page_mask;
			if (page_offset + element > guest_page_size)
				return 0;
			return backward ? page_offset / element + 1 : (guest_page_size - page_offset) / element;
		};
		std::uint64_t chunk = std::min<std::uint64_t>(op.Count, room(dest_address));
		if (copy)
			chunk = std::min(chunk, room(src_address));
		chunk = std::min<std::uint64_t>(chunk, std::max<std::uint64_t>(check_bytes / element, 1));
		if (chunk == 0) {
			/* One element, of which an operand straddles a page boundary.
			 * That one moves through the address space's checked copy; the
			 * other, in one page, is loaded or stored whole. */
			std::array<std::byte, 8> bytes{};
			if (copy && room(src_address) != 0) {
				const auto *src = memory.atomic_pointer(src_address, element, MemoryAccess::read);
				if (src == nullptr)
					return fail_element(src_address, MemoryAccess::read);
				move_element(bytes.data(), src, element);
			} else if (copy && !read_guest(space.mode, memory, src_address, std::span{bytes.data(), element})) {
				return fail(src_address, MemoryAccess::read);
			}
			std::byte *dest = nullptr;
			if (room(dest_address) != 0) {
				dest = memory.atomic_pointer(dest_address, element, MemoryAccess::write);
				if (dest == nullptr)
					return fail_element(dest_address, MemoryAccess::write);
			}
			if (store_ends_unit(space, memory, dest_address, element))
				return code_write();
			const auto *moved = copy ? bytes.data() : value.data();
			if (dest != nullptr)
				move_element(dest, moved, element);
			else if (!write_guest(space.mode, memory, dest_address, std::span{moved, element}))
				return fail(dest_address, MemoryAccess::write);
			publish_store(space, memory, dest_address, element);
			const auto step = backward ? -static_cast<std::int64_t>(element) : static_cast<std::int64_t>(element);
			op.Dest += step;
			if (copy)
				op.Src += step;
			--op.Count;
			since_check += element;
			continue;
		}
		const auto bytes = chunk * element;
		const auto low_dest = backward ? dest_address + element - bytes : dest_address;
		/* The source first: x86 loads an element before it stores it, so
		 * where both operands refuse, the fault is the load's, and the
		 * destination's pages are not asked for. */
		const std::byte *src = nullptr;
		if (copy) {
			const auto low_src = backward ? src_address + element - bytes : src_address;
			src = memory.atomic_pointer(low_src, bytes, MemoryAccess::read);
			if (src == nullptr)
				return fail_element(src_address, MemoryAccess::read);
		}
		auto *dest = memory.atomic_pointer(low_dest, bytes, MemoryAccess::write);
		if (dest == nullptr)
			return fail_element(dest_address, MemoryAccess::write);
		if (store_ends_unit(space, memory, low_dest, bytes))
			return code_write();
		/* Overlap in the direction of travel repeats a pattern on x86. */
		const bool repeats =
			copy && (backward ? (dest < src && dest + bytes > src) : (dest > src && dest < src + bytes));
		if (copy && !repeats) {
			if (element == 1)
				std::memmove(dest, src, bytes);
			else
				with_element_type(element, [&](auto type) {
					copy_apart<decltype(type)>(dest, src, bytes, backward);
				});
		} else if (copy && (space.orders_stores ||
				dest != (backward ? src - element : src + element))) {
			with_element_type(element, [&](auto type) {
				copy_repeating<decltype(type)>(dest, src, chunk, backward);
			});
		} else {
			/* STOS, or a copy whose pattern is one element long where no
			 * stores are ordered: each is a fill, the copy's with the first
			 * element it reads. A fill neither keeps the string's direction
			 * nor stores each byte once, which another agent would see. */
			auto filler = op.Value;
			if (copy)
				with_element_type(element, [&](auto type) {
					filler = load_element<decltype(type)>(backward ? src + bytes - element : src);
				});
			if (element == 1)
				std::memset(dest, static_cast<std::uint8_t>(filler), bytes);
			else
				with_element_type(element, [&](auto type) {
					fill_elements<decltype(type)>(dest, filler, chunk);
				});
		}
		/* Published once the elements have landed. */
		if (space.stores_publish(memory, low_dest))
			engine.publish_code_write(space, low_dest, bytes);
		const auto step = static_cast<std::int64_t>(bytes);
		op.Dest += backward ? -step : step;
		if (copy)
			op.Src += backward ? -step : step;
		op.Count -= chunk;
		since_check += bytes;
	}
	/* The backend subtracts each base again from what it reads back. */
	op.Dest = dest_base + offset(op.Dest, dest_base);
	if (copy)
		op.Src = src_base + offset(op.Src, src_base);
	return 0;
}

/* The string helper the backend calls. x86 may reorder the elements of one
 * string instruction but orders the instruction as a whole against the
 * accesses around it, which in a space that orders stores the host's
 * plain copy needs a barrier on each side for. */
std::uint64_t embedder_string(Core::CpuStateFrame *frame, const Core::EmbedderStringOp *op_pointer)
{
	auto &space = *reinterpret_cast<Space *>(frame->Embedder.HostContext);
	if (!space.orders_stores)
		return run_string(frame, space, op_pointer);
	std::atomic_thread_fence(std::memory_order_seq_cst);
	const auto stopped = run_string(frame, space, op_pointer);
	std::atomic_thread_fence(std::memory_order_seq_cst);
	return stopped;
}

/* The host FPCR for a guest MXCSR: RC as RMode and DAZ as FZ, as the
 * maintained series' LDMXCSR sets it when embedded. FZ flushes denormal
 * inputs as DAZ does; the translations' checks apply FTZ, after rounding,
 * and undo FZ's flush of a result x86 keeps. FEXCore applies MXCSR only when
 * the guest loads it, so a dispatch must start from the guest's own value,
 * not from whatever the thread's last guest left behind. */
[[nodiscard]] std::uint64_t fpcr_for_mxcsr(std::uint32_t mxcsr) noexcept
{
	constexpr std::array<std::uint64_t, 4> rounding{0, 2, 1, 3};
	auto value = rounding[(mxcsr >> 13U) & 3U] << 22U;
	if ((mxcsr & mxcsr_denormals_are_zero) != 0)
		value |= 1ULL << 24U;
	return value;
}

/* The x87 control word's exception masks, and the status word's ES and B,
 * which show an unmasked exception pending. */
constexpr std::uint16_t x87_exception_masks = 0x3fU;
constexpr std::uint16_t x87_status_pending = 0x8080U;
constexpr std::uint8_t x87_error_vector = 16;

/* The elements of a repeated string instruction the segment model moves
 * before it yields, as the gadget engine's repeat budget bounds its own. */
constexpr std::uint64_t string_step_elements = 4096;

/* The floating-point mode a translation for `cpu` assumes. */
[[nodiscard]] std::uint32_t fp_mode_for(const CpuState &cpu) noexcept
{
	/* Unmasked: invalid operation, division by zero or overflow, which a
	 * value shows, and a denormal operand, underflow or precision. */
	const auto unmasked = ~(cpu.mxcsr >> 7U) & 0x3fU;
	const auto checks = (unmasked & 0x32U) != 0 ? Core::EMBEDDER_FP_MODE_CHECK_ALL :
		unmasked != 0 ? Core::EMBEDDER_FP_MODE_CHECK_SPECIAL : 0U;
	/* And the x87 control word unmasking any exception, and RFLAGS.AC. */
	const auto x87 = (~cpu.x87_control & x87_exception_masks) != 0 ? Core::EMBEDDER_FP_MODE_X87 : 0U;
	const auto alignment = (cpu.rflags & rflags_alignment_check) != 0 ? Core::EMBEDDER_FP_MODE_ALIGNMENT : 0U;
	return ((cpu.mxcsr & mxcsr_denormals_are_zero) != 0 ? Core::EMBEDDER_FP_MODE_DAZ : 0U) |
		((cpu.mxcsr & mxcsr_flush_to_zero) != 0 ? Core::EMBEDDER_FP_MODE_FTZ : 0U) | checks | x87 | alignment;
}

[[nodiscard]] std::uint64_t read_fpcr() noexcept
{
	std::uint64_t value;
	asm volatile("mrs %0, fpcr" : "=r"(value));
	return value;
}

void write_fpcr(std::uint64_t value) noexcept
{
	asm volatile("msr fpcr, %0" : : "r"(value));
}

void load_state(Space &space, const CpuState &cpu) noexcept
{
	auto *thread = space.thread;
	auto &state = thread->CurrentFrame->State;
	std::copy(cpu.registers.begin(), cpu.registers.end(), std::begin(state.gregs));
	state.rip = cpu.rip;
	/* RF only suppresses instruction breakpoints, which this engine has
	 * none of, and is gone once the first instruction completes. */
	space.context->SetFlagsFromCompactedEFLAGS(thread,
		static_cast<std::uint32_t>(cpu.rflags & user_rflags_mask & ~rflags_resume));

	std::array<__uint128_t, 16> low{};
	std::array<__uint128_t, 16> high{};
	for (std::size_t index = 0; index < cpu.vectors.size(); ++index) {
		std::memcpy(&low[index], cpu.vectors[index].data(), 16);
		std::memcpy(&high[index], cpu.vectors[index].data() + 16, 16);
	}
	space.context->SetXMMRegistersFromState(thread, low.data(), high.data());
	state.mxcsr = cpu.mxcsr;

	std::uint8_t abridged = 0;
	for (std::size_t index = 0; index < cpu.x87.size(); ++index) {
		state.mm[index][0] = cpu.x87[index].significand;
		state.mm[index][1] = cpu.x87[index].sign_exponent;
		if (((cpu.x87_tag >> (index * 2U)) & 3U) != 3U)
			abridged |= static_cast<std::uint8_t>(1U << index);
	}
	state.AbridgedFTW = abridged;
	state.FCW = cpu.x87_control;
	for (unsigned bit = 0; bit < 8; ++bit)
		state.flags[X86State::X87FLAG_IE_LOC + bit] = (cpu.x87_status >> bit) & 1U;
	state.flags[X86State::X87FLAG_C0_LOC] = (cpu.x87_status >> 8U) & 1U;
	state.flags[X86State::X87FLAG_C1_LOC] = (cpu.x87_status >> 9U) & 1U;
	state.flags[X86State::X87FLAG_C2_LOC] = (cpu.x87_status >> 10U) & 1U;
	state.flags[X86State::X87FLAG_C3_LOC] = (cpu.x87_status >> 14U) & 1U;
	state.flags[X86State::X87FLAG_B_LOC] = (cpu.x87_status >> 15U) & 1U;
	state.flags[X86State::X87FLAG_TOP_LOC] = cpu.x87_top & 7U;

	/* Embedded FEXCore decodes by the space's execution mode, as the gadget
	 * engine does, and leaves every selector load, far transfer and IRET to
	 * the host's segment model, so the selectors are only data. A
	 * compatibility-mode override of ES, CS, SS or DS adds that segment's
	 * base, which a segmented space also adds by default. */
	state.es_idx = cpu.segment_selectors[0];
	state.cs_idx = cpu.segment_selectors[1];
	state.ss_idx = cpu.segment_selectors[2];
	state.ds_idx = cpu.segment_selectors[3];
	state.fs_idx = cpu.segment_selectors[4];
	state.gs_idx = cpu.segment_selectors[5];
	const bool compat = cpu.execution_mode == ExecutionMode::compat32;
	state.es_cached = compat ? cpu.segments[0].base : 0;
	state.cs_cached = compat ? cpu.segments[1].base : 0;
	state.ss_cached = compat ? cpu.segments[2].base : 0;
	state.ds_cached = compat ? cpu.segments[3].base : 0;
	state.fs_cached = cpu.fs_base;
	state.gs_cached = cpu.gs_base;
	/* FS's and GS's inline checks, and whether the host runs one
	 * instruction it checked itself. */
	auto &embedder = thread->CurrentFrame->Embedder;
	for (std::size_t index = 0; index < 2; ++index) {
		embedder.SegmentChecks[index].Low = cpu.segments[4 + index].check_low;
		embedder.SegmentChecks[index].Span = cpu.segments[4 + index].check_span;
	}
	embedder.SegmentBypass = cpu.segment_bypass;
	embedder.TimestampFaults = cpu.timestamp_faults;
}

void save_state(Space &space, CpuState &cpu) noexcept
{
	auto *thread = space.thread;
	auto &state = thread->CurrentFrame->State;
	std::copy(std::begin(state.gregs), std::end(state.gregs), cpu.registers.begin());
	cpu.rip = state.rip;
	const auto flags = space.context->ReconstructCompactedEFLAGS(thread, false, nullptr, 0);
	/* Every instruction that completes clears RF; the runtime sets it again
	 * for a fault. */
	cpu.rflags = ((flags & user_rflags_mask) & ~rflags_resume) | 2U;
	cpu.deferred_flags = {};

	std::array<__uint128_t, 16> low{};
	std::array<__uint128_t, 16> high{};
	space.context->ReconstructXMMRegisters(thread, low.data(), high.data());
	for (std::size_t index = 0; index < cpu.vectors.size(); ++index) {
		std::memcpy(cpu.vectors[index].data(), &low[index], 16);
		std::memcpy(cpu.vectors[index].data() + 16, &high[index], 16);
	}
	cpu.mxcsr = state.mxcsr;

	std::uint16_t tag = 0;
	for (std::size_t index = 0; index < cpu.x87.size(); ++index) {
		cpu.x87[index].significand = state.mm[index][0];
		cpu.x87[index].sign_exponent = static_cast<std::uint16_t>(state.mm[index][1]);
		cpu.mmx[index] = cpu.x87[index].significand;
		const std::uint16_t entry = (state.AbridgedFTW >> index) & 1U ? x87_tag_for(cpu.x87[index]) : 3U;
		tag = static_cast<std::uint16_t>(tag | (entry << (index * 2U)));
	}
	cpu.x87_tag = tag;
	cpu.x87_control = state.FCW;
	std::uint16_t status = 0;
	for (unsigned bit = 0; bit < 8; ++bit)
		status = static_cast<std::uint16_t>(status | ((state.flags[X86State::X87FLAG_IE_LOC + bit] & 1U) << bit));
	status = static_cast<std::uint16_t>(status | ((state.flags[X86State::X87FLAG_C0_LOC] & 1U) << 8U));
	status = static_cast<std::uint16_t>(status | ((state.flags[X86State::X87FLAG_C1_LOC] & 1U) << 9U));
	status = static_cast<std::uint16_t>(status | ((state.flags[X86State::X87FLAG_C2_LOC] & 1U) << 10U));
	status = static_cast<std::uint16_t>(status | ((state.flags[X86State::X87FLAG_C3_LOC] & 1U) << 14U));
	status = static_cast<std::uint16_t>(status | ((state.flags[X86State::X87FLAG_B_LOC] & 1U) << 15U));
	cpu.x87_top = state.flags[X86State::X87FLAG_TOP_LOC] & 7U;
	status = static_cast<std::uint16_t>(status | (cpu.x87_top << 11U));
	cpu.x87_status = status;

	cpu.segment_selectors = {state.es_idx, state.cs_idx, state.ss_idx, state.ds_idx, state.fs_idx, state.gs_idx};
	cpu.fs_base = state.fs_cached;
	cpu.gs_base = state.gs_cached;
}

/* An AVX2 gather that faults has, on x86, gathered every enabled element
 * before the faulting one, clearing the mask element of each element before
 * it, enabled or not, widened the sign of each mask element from it on to
 * the whole element, and zeroed the destination and mask above the elements
 * it has; the guest restarts it with what remains. The backend gathers into a temporary and leaves the
 * state as it was before the instruction, so the host redoes the elements
 * in order up to the first that faults, as the gadget engine does, with the
 * backend's address arithmetic: base plus displacement plus the scaled,
 * sign-extended index, wrapped to the address size, then the segment base, and
 * in compatibility mode wrapped at 4 GiB. If no element faults now, the state
 * and the fault stay as the dispatch left them. */
void complete_gather(CpuState &cpu, GuestAddressSpace &memory, ::uml::cpu::FaultInfo &fault) noexcept
{
	const auto decoded = decode(memory, cpu.rip, cpu.execution_mode);
	if (decoded.status != DecodeStatus::decoded || decoded.instruction.operation != Operation::vector_gather)
		return;
	const auto &instruction = decoded.instruction;
	const auto &operand = instruction.auxiliary.memory;
	const auto shape = gather_shape(instruction);
	const auto data = shape.data;
	const auto count = shape.count;
	auto &destination = cpu.vectors[instruction.destination.reg.index];
	auto &mask = cpu.vectors[instruction.source.reg.index];
	const auto saved_destination = destination;
	const auto saved_mask = mask;
	const auto segment = operand_segment(operand);
	const bool compat32 = cpu.execution_mode == ExecutionMode::compat32;
	const std::uint64_t segment_base = segment == SegmentRegister::fs ? cpu.fs_base :
		segment == SegmentRegister::gs ? cpu.gs_base :
		compat32 ? cpu.segments[static_cast<std::size_t>(segment)].base : 0;
	for (std::size_t element = 0; element < count; ++element) {
		if (!gather_enabled(cpu, instruction, element)) {
			std::memset(mask.data() + element * data, 0, data);
			continue;
		}
		std::uint64_t address = segment_base + gather_offset(cpu, instruction, element);
		if (compat32)
			address = static_cast<std::uint32_t>(address);
		std::array<std::byte, 8> value{};
		if (!read_guest(cpu.execution_mode, memory, address, std::span<std::byte>{value.data(), data})) {
			for (std::size_t rest = element; rest < count; ++rest)
				std::memset(mask.data() + rest * data, gather_enabled(cpu, instruction, rest) ? 0xff : 0, data);
			const auto gathered = static_cast<std::ptrdiff_t>(count * data);
			std::fill(destination.begin() + gathered, destination.end(), std::byte{});
			std::fill(mask.begin() + gathered, mask.end(), std::byte{});
			fault.address = memory.has_fault() ? memory.last_fault().address : address;
			fault.access = MemoryAccess::read;
			return;
		}
		std::memcpy(destination.data() + element * data, value.data(), data);
		std::memset(mask.data() + element * data, 0, data);
	}
	destination = saved_destination;
	mask = saved_mask;
}

} // namespace

Space *FexEngine::Impl::create(unsigned long generation, ExecutionMode mode, bool orders_stores,
	std::uint32_t fp_mode) noexcept
{
	initialize_fex_once();
	/* A space of a generation that is gone can never run again: one made for
	 * the same mode, order and floating-point mode becomes the new
	 * generation's without building a context, whatever it checked of FS and
	 * GS, and when the engine is full another gone space is the one to
	 * release. */
	Space *spare = nullptr;
	std::vector<std::unique_ptr<Space>>::iterator departed = spaces.end();
	for (auto it = spaces.begin(); it != spaces.end(); ++it) {
		auto &space = **it;
		if (!gone(space))
			continue;
		if (space.mode == mode && space.orders_stores == orders_stores &&
			(space.fp_mode & ~space_checks) == (fp_mode & ~space_checks) &&
			(spare == nullptr || space.last_use < spare->last_use))
			spare = &space;
		if (departed == spaces.end() || space.last_use < (*departed)->last_use)
			departed = it;
	}
	if (spare != nullptr) {
		spare->retarget(generation);
		spare->set_checks(fp_mode);
		spare->last_use = ++clock;
		++recycled;
		return spare;
	}
	if (spaces.size() >= maximum_spaces) {
		auto oldest = departed != spaces.end() ? departed :
			std::min_element(spaces.begin(), spaces.end(),
				[](const auto &left, const auto &right) { return left->last_use < right->last_use; });
		released_restarts += restarts(**oldest);
		released_wraps += wraps(**oldest);
		released_splits += splits(**oldest);
		(*oldest)->count_wraps();
		/* A gone address space's space takes nothing that would be used
		 * again with it. */
		if (departed == spaces.end())
			figures.evicted.fetch_add(1, std::memory_order_relaxed);
		spaces.erase(oldest);
		++evicted;
	}
	if (code_pool_bytes != 0 && !pool) {
		pool = FEXCore::Context::EmbedderCodePool::Create(pool_shape());
		if (!pool)
			return nullptr;
	}
	std::unique_ptr<Space> space;
	try {
		space = std::make_unique<Space>();
		space->syscalls = std::make_unique<EmbeddedSyscallHandler>(*space);
		spaces.reserve(spaces.size() + 1);
	} catch (...) {
		return nullptr;
	}
	space->generation = generation;
	space->mode = mode;
	space->orders_stores = orders_stores;
	space->fp_mode = fp_mode;
	/* A space made for a mode the address space is about to run counts as
	 * used, so making the next one never evicts it. */
	space->last_use = ++clock;
	space->engine = this;
	space->stuck_spaces = &stuck_spaces;
	space->escalation_invalidations = &diagnostics.escalation_invalidations;
	space->diagnostics = &diagnostics;
	if (callret.data() == nullptr && !callret.reserve())
		return nullptr;
	{
		std::lock_guard lock{context_build_lock()};
		using FEXCore::Config::Set;
		namespace C = FEXCore::Config;
		Set(C::CONFIG_IS64BIT_MODE, mode == ExecutionMode::long64 ? "1" : "0");
		const auto *tso = orders_stores ? "1" : "0";
		Set(C::CONFIG_TSOENABLED, tso);
		Set(C::CONFIG_VECTORTSOENABLED, tso);
		Set(C::CONFIG_STACKTSOENABLED, tso);
		Set(C::CONFIG_MEMCPYSETTSOENABLED, tso);
		space->context = FEXCore::Context::Context::CreateNewContext(host_features);
		if (!space->context)
			return nullptr;
		space->context->SetSignalDelegator(&signal_delegator);
		space->context->SetSyscallHandler(space->syscalls.get());
		space->context->EnableEmbedding();
		space->context->SetEmbedderTSCScale(timestamp_shift());
		space->context->SetEmbedderFPMode(fp_mode & ~(space_segmented | space_checks));
		space->context->SetEmbedderSegmented((fp_mode & space_segmented) != 0);
		space->context->SetEmbedderSegmentChecks((fp_mode & space_checks) >> space_checks_shift);
		/* The map describes each destination file/page, even if another
		 * file emitted identical code. Profile through the compiler. */
		if (store_scratch)
			space->context->SetEmbedderCodeStore(space->syscalls.get());
		if (pool)
			space->context->SetEmbedderCodePool(pool);
		space->context->SetEmbedderLookupCacheL1Entries(lookup_l1_entries);
		if (!space->context->InitCore())
			return nullptr;
		if (code_map != nullptr)
			space->context->SetCodeMapWriter(
				fextl::make_unique<FEXCore::CodeMapWriter>(*code_map));
		space->thread = space->context->CreateThread();
	}
	if (space->thread == nullptr)
		return nullptr;
	auto *frame = space->thread->CurrentFrame;
	space->thread->CallRetStackBase = callret.data();
	frame->State.callret_sp = callret.middle();
	auto &pointers = frame->Pointers;
	pointers.CPUIDObj = 0;
	pointers.CPUIDFunction = reinterpret_cast<uint64_t>(&guest_cpuid);
	pointers.XCRFunction = reinterpret_cast<uint64_t>(&guest_xgetbv);
	pointers.EmbedderTLBMissHelper = reinterpret_cast<uint64_t>(&embedder_tlb_miss);
	pointers.EmbedderStringHelper = reinterpret_cast<uint64_t>(&embedder_string);
	pointers.EmbedderRandomHelper = reinterpret_cast<uint64_t>(&guest_random);
	pointers.EmbedderFPHelper = reinterpret_cast<uint64_t>(&embedder_fp);
	space->tlb_end = reinterpret_cast<Core::EmbedderTLBEntry *>(frame->Embedder.TLB);
	frame->Embedder.HostContext = reinterpret_cast<uint64_t>(space.get());
	frame->Embedder.CodeSizePerNode = code_bytes_per_node;
	spaces.push_back(std::move(space));
	return spaces.back().get();
}

void FexEngine::Impl::publish_code_write(Space &space, std::uint64_t address, std::size_t size) noexcept
{
	if (size == 0)
		return;
	/* A page whose frame a translator holds at another address publishes at
	 * every holder, in each holder's own generation, and cools this space's
	 * blocks at the holders' addresses in its own; every other page
	 * publishes as it always did. */
	std::uint64_t plain_begin = 0;
	std::uint64_t plain_end = 0;
	/* A load of FS or GS can move this run to a sibling space without a
	 * hand-over, so the siblings' translations go with the writer's. */
	const auto invalidate = [&](std::uint64_t at, std::uint64_t length) {
		for (auto &held : spaces)
			if (held->generation == space.generation && held->mode == space.mode)
				held->invalidate_code(at, length);
	};
	for (auto page = address & guest_page_mask; page < address + size; page += guest_page_size) {
		const auto begin = std::max(page, address);
		const auto length = std::min<std::uint64_t>(page + guest_page_size, address + size) - begin;
		std::array<std::uint64_t, 32> own;
		::uml::memory::FramePublication done;
		if (memory->publish_frame_store(begin, length, execution_context, own.data(), own.size(), done)) {
			if (done.overflow)
				invalidate(0, std::uint64_t{1} << 47);
			for (std::size_t index = 0; index < done.own_count; ++index)
				invalidate(own[index], length);
			continue;
		}
		memory->invalidate_code(page, execution_context);
		if (plain_end == 0)
			plain_begin = page;
		plain_end = page + guest_page_size;
	}
	if (plain_end != 0)
		invalidate(plain_begin, plain_end - plain_begin);
}

FexEngine::FexEngine(const ::uml::platform::HostCapabilities &host, FexEngineOptions options) noexcept
{
	try {
		impl_ = std::make_unique<Impl>(host, options);
	} catch (...) {
		impl_.reset();
	}
}

FexEngine::~FexEngine()
{
	/* The spaces free their blocks into the engine's CodeMemory, which gives
	 * them back to the owner as it ends. The scope ends with the spaces, while
	 * the CodeMemory it points at is alive: its destructor flushes the pages
	 * the spaces wrote, and Impl, which holds CodeMemory, dies after it. */
	if (impl_) {
#if UML_X86_TRANSLATED_CODE_MEASUREMENT
		impl_->store_observer.finish(code_buffer_wraps());
#endif
		{
			const auto scope = impl_->memory_scope();
			impl_->spaces.clear();
			impl_->pool.reset();
		}
		impl_.reset();
	}
}

std::uint64_t FexEngine::code_buffer_restarts() const noexcept
{
	if (!impl_)
		return 0;
	auto total = impl_->released_restarts;
	for (const auto &space : impl_->spaces)
		total += Impl::restarts(*space);
	return total;
}

std::uint64_t FexEngine::code_buffer_wraps() const noexcept
{
	if (!impl_)
		return 0;
	auto total = impl_->released_wraps;
	for (const auto &space : impl_->spaces)
		total += Impl::wraps(*space);
	return total;
}

std::uint64_t FexEngine::code_buffer_splits() const noexcept
{
	if (!impl_)
		return 0;
	auto total = impl_->released_splits;
	for (const auto &space : impl_->spaces)
		total += Impl::splits(*space);
	return total;
}

std::size_t FexEngine::code_pool_limit_bytes() const noexcept
{
	return impl_ && impl_->pool ? impl_->pool->LimitBytes() : 0;
}

std::uint64_t FexEngine::recycled_spaces() const noexcept
{
	return impl_ ? impl_->recycled : 0;
}

std::size_t FexEngine::space_count() const noexcept
{
	return impl_ ? impl_->spaces.size() : 0;
}

std::size_t FexEngine::awake_space_count() const noexcept
{
	if (!impl_)
		return 0;
	return static_cast<std::size_t>(std::count_if(impl_->spaces.begin(), impl_->spaces.end(),
		[](const auto &space) { return !space->resting.load(std::memory_order_relaxed); }));
}

std::uint64_t FexEngine::evicted_spaces() const noexcept
{
	return impl_ ? impl_->evicted : 0;
}

CodeMemoryCounters FexEngine::code_memory_counters() const noexcept
{
	return impl_ ? impl_->code_memory.counters() : CodeMemoryCounters{};
}

FexEngine::CodePageStorage FexEngine::code_page_storage() const noexcept
{
	CodePageStorage storage;
	if (!impl_)
		return storage;
	storage.reclaims = impl_->code_page_reclaims;
	storage.released_pages = impl_->released_code_pages;
	std::vector<const CodePageRegistry *> counted;
	for (const auto &space : impl_->spaces) {
		storage.space_pages += space->code_pages.size();
		if (!space->registry ||
			std::find(counted.begin(), counted.end(), space->registry.get()) != counted.end())
			continue;
		counted.push_back(space->registry.get());
		storage.registry_entries += space->registry->retained_entries();
	}
	return storage;
}

void Space::count_wraps() noexcept
{
	const auto wraps = FexEngine::Impl::wraps(*this);
	if (wraps == wraps_seen)
		return;
	engine->figures.wrapped.fetch_add(wraps - wraps_seen, std::memory_order_relaxed);
	wraps_seen = wraps;
}

void Space::lose_code() noexcept
{
	if (!code_pages.empty() || code_pages_incomplete)
		engine->figures.lost.fetch_add(1, std::memory_order_relaxed);
	clear_code();
}

void Space::trim_registry() noexcept
{
	const auto limit = engine->maximum_tracked_pages;
	if (registry && limit != 0)
		registry->trim_idle(limit);
}

std::size_t FexEngine::maximum_tracked_pages() const noexcept
{
	return impl_ ? impl_->maximum_tracked_pages : 0;
}

std::size_t FexEngine::lookup_l1_entries() const noexcept
{
	return impl_ ? impl_->lookup_l1_entries : 0;
}

bool FexEngine::consumed_sequences(unsigned long generation, ExecutionMode mode,
	std::uint64_t &mapping_sequence, std::uint64_t &code_sequence) const noexcept
{
	if (!impl_)
		return false;
	const auto *space = impl_->find(generation, mode, false, 0, true);
	if (space == nullptr)
		return false;
	mapping_sequence = space->mapping_sequence;
	code_sequence = space->code_sequence;
	return true;
}

FexEngine::Diagnostics FexEngine::diagnostics() const noexcept
{
	return impl_ ? impl_->diagnostics : Diagnostics{};
}

void FexEngine::settle_stuck_participants(unsigned long generation, ExecutionMode mode) noexcept
{
	if (!impl_ || impl_->stuck_spaces == 0)
		return;
	const auto scope = impl_->memory_scope();
	for (auto &held : impl_->spaces)
		if (held->generation == generation && held->mode == mode && held->has_stuck())
			held->settle_stuck();
}

void FexEngine::Impl::apply_code_changes(
	Space &space, const AddressSpaceChanges &changes) noexcept
{
	bool named = changes.all_code;
	for (const auto &range : changes.code_ranges)
		named = named || range.length == 0;
	const bool holds = !space.code_pages.empty() || space.code_pages_incomplete;
	if (named) {
		diagnostics.whole_drops_named += holds;
		space.lose_code();
		return;
	}
	if (changes.code_history_lost) {
		if (!drop_changed_pages(space, changes))
			space.lose_code();
		return;
	}
	for (const auto &range : changes.code_ranges) {
		if (space.registry && !space.code_pages_incomplete &&
		    range.length == guest_page_size &&
		    (range.address & guest_page_mask) == range.address &&
		    !space.code_pages.contains(range.address))
			continue;
		++diagnostics.replayed_code_ranges;
		space.invalidate_code(range.address, range.length);
	}
}

/* The history cannot name what changed, but it may still say which of the
 * pages this space holds code for did: those go, and every other translation
 * stays. False when the whole translation has to go: the pages cannot be told
 * apart, or so many changed that dropping the space's whole translation is
 * the cheaper way. The count is bounded too, as each page costs a pass of its
 * own over the thread's caches. */
bool FexEngine::Impl::drop_changed_pages(
	Space &space, const AddressSpaceChanges &changes) noexcept
{
	const bool holds = !space.code_pages.empty() || space.code_pages_incomplete;
	int count = -1;
	/* The held set is complete only with a registry and no lost insert. */
	if (changes.changed_pages != nullptr && space.registry &&
	    !space.code_pages_incomplete) {
		try {
			asked_pages.assign(space.code_pages.begin(), space.code_pages.end());
			changed_pages.assign(asked_pages.size(), 0);
			count = changes.changed_pages(changes.changed_pages_context,
				space.code_sequence, asked_pages.data(), asked_pages.size(),
				changed_pages.data());
		} catch (const std::bad_alloc &) {
		}
	}
	if (count < 0) {
		diagnostics.whole_drops_unknown += holds;
		return false;
	}
	const auto marked = static_cast<std::size_t>(count);
	if (2 * marked > asked_pages.size() || marked > selective_page_limit) {
		++diagnostics.whole_drops_broad;
		return false;
	}
	for (std::size_t index = 0; index < asked_pages.size(); ++index)
		if (changed_pages[index] != 0)
			space.invalidate_code(asked_pages[index], guest_page_size);
	diagnostics.selective_drops += !asked_pages.empty();
	diagnostics.selective_pages_dropped += marked;
	diagnostics.selective_pages_kept += asked_pages.size() - marked;
	figures.kept.fetch_add(asked_pages.size() - marked, std::memory_order_relaxed);
	return true;
}

void FexEngine::apply_changes(unsigned long generation, ExecutionMode mode,
	const AddressSpaceChanges &changes, bool orders_stores) noexcept
{
	if (!impl_)
		return;
	const auto scope = impl_->memory_scope();
	bool found = false;
	/* Every ordering's and floating-point mode's space translates the same
	 * memory. */
	for (auto &held : impl_->spaces) {
		auto *space = held.get();
		if (space->generation != generation || space->mode != mode)
			continue;
		found = true;
		/* A mapping change that leaves a translation wrong is a code
		 * change too, so the mapping history tells only which TLB
		 * entries to retire. */
		if (changes.all_mappings) {
			space->flush_tlb();
		} else {
			for (const auto &range : changes.mapping_ranges)
				space->retire_tlb_range(range.address, range.length);
		}
		impl_->apply_code_changes(*space, changes);
		space->mapping_sequence = changes.mapping_sequence;
		space->code_sequence = changes.code_sequence;
	}
	if (found)
		return;
	/* A new space caches nothing yet. A 32-bit process starts with FS and GS
	 * null, which its first dispatch keeps or narrows. */
	auto *space = impl_->create(generation, mode, orders_stores,
		mode == ExecutionMode::compat32 ? space_checks : 0U);
	if (space == nullptr)
		return;
	space->mapping_sequence = changes.mapping_sequence;
	space->code_sequence = changes.code_sequence;
}

JitRunResult FexEngine::run(CpuState &cpu, GuestAddressSpace &memory, const JitRunRequest &request) noexcept
{
	/* Selector loads, far transfers, IRET and the segment inspections are
	 * the shared segment model's (segments.hpp), as is the exact check of a
	 * compatibility-mode access through a segment that a translation does
	 * not check itself: a dispatch stops at the instruction unretired, and
	 * the model completes it, or checks it for a run of it alone. A task
	 * whose ES, SS or DS has a base or a limit runs every instruction that
	 * way. */
	const bool stepping = (cpu.rflags & rflags_trap) != 0;
	const auto budget = std::max<std::size_t>(request.instruction_budget, 1);
	std::size_t retired = 0;
	bool check = false;
	/* Every write to executable memory this run makes is the engine's; the
	 * pages it wrote are given back when the run ends. */
	const CodeMemoryScope scope{impl_ && impl_->region_route ? &impl_->code_memory : nullptr};
	/* After the model retired an instruction: whether the run ends. A step
	 * ends after one, IRET may have set TF, and a far transfer that changed
	 * the execution mode needs the caller's sync of the new mode. IRET also
	 * serializes, as CPUID does, and the caller hands over the address
	 * space's code changes before the next instruction runs. */
	const auto ends = [&](JitRunResult &run, const SegmentStep &step) noexcept {
		const auto &done = step.result;
		++retired;
		run.serialized = step.instruction.operation == Operation::interrupt_ret;
		if (!stepping && !done.trap_armed && done.outcome != SegmentOutcome::retired_changed &&
			!run.serialized && retired < budget && !request.single_instruction)
			return false;
		run.execution.reason = stepping ? ::uml::cpu::ExitReason::single_step :
			::uml::cpu::ExitReason::instruction_budget;
		return true;
	};
	for (;;) {
		JitRunResult run{};
		auto &result = run.execution;
		const bool segmented = cpu.execution_mode == ExecutionMode::compat32 && !cpu.flat_segments;
		bool bypassed = false;
		if (check || segmented) {
			check = false;
			const auto step = check_segment_step(cpu, memory, request.execution_context,
				stepping || request.single_instruction ? 1U : string_step_elements);
			if (step.fetch_fault || step.result.outcome == SegmentOutcome::memory_fault) {
				result.reason = ::uml::cpu::ExitReason::memory_fault;
				result.fault = step.fault;
			} else if (step.illegal) {
				result.reason = ::uml::cpu::ExitReason::illegal_instruction;
			} else if (step.result.outcome == SegmentOutcome::fault) {
				result.reason = ::uml::cpu::ExitReason::breakpoint;
				result.syndrome = step.result.fault.vector;
				run.error_code = static_cast<std::int32_t>(step.result.fault.error);
			} else if (step.result.outcome == SegmentOutcome::yielded) {
				result.reason = stepping ? ::uml::cpu::ExitReason::single_step :
					::uml::cpu::ExitReason::instruction_budget;
			} else if (step.result.outcome != SegmentOutcome::run) {
				if (!ends(run, step))
					continue;
			} else {
				const SegmentBypass bypass{cpu};
				auto single = request;
				single.instruction_budget = 1;
				single.single_instruction = true;
				run = dispatch(cpu, memory, single);
				bypassed = true;
			}
			if (!bypassed) {
				result.retired_instructions = retired;
				return run;
			}
		} else {
			auto rest = request;
			rest.instruction_budget = budget - retired;
			run = dispatch(cpu, memory, rest);
		}
		retired += result.retired_instructions;
		result.retired_instructions = retired;
		if (run.segment_check) {
			/* Under the bypass every check passes: a run of the instruction
			 * the model checked never stops at its check again. */
			if (bypassed) {
				result.reason = ::uml::cpu::ExitReason::fatal;
				return run;
			}
			run.segment_check = false;
			check = true;
			continue;
		}
		/* The one instruction the model checked retired, and the run goes
		 * on while budget remains, unless it serialized. */
		if (bypassed && !run.segment_instruction && result.reason == ::uml::cpu::ExitReason::instruction_budget &&
			!run.serialized && !stepping && !request.single_instruction && retired < budget)
			continue;
		if (!run.segment_instruction)
			return run;
		run.segment_instruction = false;
		const auto step = run_segment_step(cpu, memory, request.execution_context);
		if (step.illegal) {
			result.reason = ::uml::cpu::ExitReason::illegal_instruction;
			return run;
		}
		if (step.fetch_fault || step.result.outcome == SegmentOutcome::memory_fault) {
			result.reason = ::uml::cpu::ExitReason::memory_fault;
			result.fault = step.fault;
			return run;
		}
		if (step.result.outcome == SegmentOutcome::fault) {
			result.reason = ::uml::cpu::ExitReason::breakpoint;
			result.syndrome = step.result.fault.vector;
			run.error_code = static_cast<std::int32_t>(step.result.fault.error);
			return run;
		}
		if (ends(run, step)) {
			result.retired_instructions = retired;
			return run;
		}
	}
}

JitRunResult FexEngine::dispatch(CpuState &cpu, GuestAddressSpace &memory, const JitRunRequest &request) noexcept
{
	JitRunResult run{};
	auto &result = run.execution;
	result.reason = ::uml::cpu::ExitReason::fatal;
	if (!impl_)
		return run;
	const auto fp_mode = fp_mode_for(cpu);
	const bool ordered = request.orders_stores;
	const bool compat32 = cpu.execution_mode == ExecutionMode::compat32;
	const auto key = fp_mode | (compat32 && !cpu.flat_segments ? space_segmented : 0U) |
		(compat32 ? checked_segments(cpu) << space_checks_shift : 0U);
	auto *space = impl_->find(request.generation, cpu.execution_mode, ordered, key);
	if (space == nullptr)
		space = impl_->narrow(request.generation, cpu.execution_mode, ordered, key);
	if (space == nullptr) {
		/* The first dispatch in this ordering or floating-point mode: a new
		 * space, which caches nothing, is as current as its siblings. */
		const auto *sibling = impl_->find(request.generation, cpu.execution_mode, false, 0, true);
		if (sibling == nullptr)
			return run;
		const auto mapping_sequence = sibling->mapping_sequence;
		const auto code_sequence = sibling->code_sequence;
		/* The kernel's mark comes and goes with the address space's
		 * sharers, so the other ordering's space stays: the next change
		 * back costs a switch, not a retranslation. */
		space = impl_->create(request.generation, cpu.execution_mode, ordered, key);
		if (space == nullptr)
			return run;
		space->mapping_sequence = mapping_sequence;
		space->code_sequence = code_sequence;
	}
	/* The registrations of this address space's frames failed too often in a
	 * row: it runs no more, as for a space that could not be made. */
	if (space->failed)
		return run;
	/* One attempt per dispatch. FEX can ask for the same page more than
	 * once while decoding a fetch fault. */
	if (!space->registry)
		space->join_registry();
	run.stores_ordered = space->orders_stores;
	space->last_use = ++impl_->clock;
	impl_->wake(*space);
	impl_->reclaim_code_pages(*space);
	impl_->memory = &memory;
	impl_->execution_context = request.execution_context;
	impl_->interrupt = request.interrupt;
	impl_->stepping = (cpu.rflags & rflags_trap) != 0;
#if UML_X86_TRANSLATED_CODE_MEASUREMENT
	const ::uml::testing::x86_64::StoreObserverScope store_observer{space, &observe_store_publication};
#endif

	auto *thread = space->thread;
	auto *frame = thread->CurrentFrame;
	load_state(*space, cpu);
	/* A step starts one instruction, and one iteration of a repeated
	 * string instruction; so does the run of one instruction the host's
	 * segment model checked. */
	const auto budget = impl_->stepping || request.single_instruction ? 1 :
		std::clamp<std::int64_t>(static_cast<std::int64_t>(request.instruction_budget), 1,
			maximum_dispatch_budget);
	frame->Embedder.Budget = budget;
	frame->Embedder.Unretired = 0;
	frame->Embedder.ExitReason = Core::EMBEDDER_EXIT_NONE;
	frame->Embedder.FPPending = 0;
	frame->Embedder.X87Raised = 0;
	frame->Embedder.FaultAddress = 0;
	frame->Embedder.FaultAccess = 0;
	frame->Embedder.PublishAfter = 0;
	frame->SynchronousFaultData = {};
	space->gather_fault = false;
	space->fetch_fault.reset();
	frame->State.callret_sp = impl_->callret.middle();

	const auto host_fpcr = read_fpcr();
	write_fpcr(fpcr_for_mxcsr(cpu.mxcsr));
	/* The guest's MXCSR flags accumulate in FPSR from here (read_fpsr). */
	write_fpsr(0);
	frame->Embedder.FPSRBefore = 0;
	frame->Embedder.FPSRPart = 0;
	/* Registrations of a page by another vCPU wait for this one to leave
	 * the engine once, so a store it translated lands first. */
	space->participant.engine_epoch.fetch_add(1, std::memory_order_seq_cst);
	/* A run of a single instruction compiles a unit of one that nothing
	 * keeps, without asking the hooks that count a compile. */
	const auto run_one = [&](std::uint32_t mode) noexcept {
		impl_->figures.made.fetch_add(1, std::memory_order_relaxed);
		space->context->ExecuteEmbedded(thread, true, mode);
	};
	if (impl_->stepping || request.single_instruction)
		impl_->figures.made.fetch_add(1, std::memory_order_relaxed);
	space->context->ExecuteEmbedded(thread, request.single_instruction, 0);
	for (;;) {
		/* A store into the running unit's own code left before it
		 * stored. Its instruction runs again as a unit of its own, whose
		 * store publishes, and the dispatch goes on from freshly fetched
		 * code. */
		if (frame->Embedder.ExitReason == Core::EMBEDDER_EXIT_CODE_WRITE) {
			/* The unit that left may have spent the whole budget: its
			 * instruction, which has not retired, gets its own back. */
			++frame->Embedder.Budget;
			--frame->Embedder.Unretired;
			run_one(0);
			continue;
		}
		/* A fault the special checks did not settle in full: the
		 * instruction, which has not retired, runs again as a unit of its
		 * own whose checks send every part to the helper. */
		if (frame->Embedder.ExitReason == Core::EMBEDDER_EXIT_FP_RETRY) {
			++frame->Embedder.Budget;
			--frame->Embedder.Unretired;
			space->fp_retrying = true;
			/* Its checks settle all its flags into MXCSR, so FPSR keeps
			 * the guest's from before it. */
			const auto fpsr = read_fpsr();
			run_one((fp_mode & ~Core::EMBEDDER_FP_MODE_CHECK_SPECIAL) | Core::EMBEDDER_FP_MODE_CHECK_ALL);
			write_fpsr(fpsr);
			space->fp_retrying = false;
			continue;
		}
		break;
	}
	const auto fpsr = read_fpsr();
	space->participant.engine_epoch.fetch_add(1, std::memory_order_release);
	write_fpcr(host_fpcr);

	/* Only instructions that completed retire: not the elements of a
	 * repeated string instruction, nor the instructions of a unit an exit
	 * left, from the one it stopped at, though both spent budget. */
	result.retired_instructions = static_cast<std::size_t>(std::max<std::int64_t>(
		budget - frame->Embedder.Budget - frame->Embedder.Unretired, 0));
	save_state(*space, cpu);
	if ((fp_mode & Core::EMBEDDER_FP_MODE_CHECK_ALL) == 0)
		cpu.mxcsr |= mxcsr_flags_for_fpsr(fpsr);
	impl_->memory = nullptr;

	switch (frame->Embedder.ExitReason) {
	case Core::EMBEDDER_EXIT_MODE:
		/* A control word load in a context without x87 checks left ES
		 * as it was: ES shows whether the new control word unmasks a
		 * flag already set, which the next waiting instruction raises. */
		if ((cpu.x87_status & ~cpu.x87_control & x87_exception_masks) != 0)
			cpu.x87_status |= x87_status_pending;
		else
			cpu.x87_status &= static_cast<std::uint16_t>(~x87_status_pending);
		[[fallthrough]];
	case Core::EMBEDDER_EXIT_BUDGET:
	case Core::EMBEDDER_EXIT_X87_EXCEPTION:
		/* A step whose instruction branched back to a block it had
		 * entered retired that instruction before the back edge ran out
		 * of budget. An instruction that changed the floating-point mode
		 * retired, and the next dispatch runs the space of the new mode;
		 * so did an x87 instruction whose unmasked exception left all
		 * but the status word alone. */
		result.reason = impl_->stepping && result.retired_instructions != 0 ?
			::uml::cpu::ExitReason::single_step : ::uml::cpu::ExitReason::instruction_budget;
		return run;
	case Core::EMBEDDER_EXIT_SERIALIZE:
		/* CPUID retired, and the caller hands over the address space's
		 * code changes before the next instruction runs. */
		run.serialized = true;
		result.reason = impl_->stepping ? ::uml::cpu::ExitReason::single_step :
			::uml::cpu::ExitReason::instruction_budget;
		return run;
	case Core::EMBEDDER_EXIT_YIELD:
		/* Stopped between the elements of a repeated string instruction:
		 * x86 shows RF in the interrupted frame, and raises #DB after each
		 * iteration under TF. */
		cpu.rflags |= rflags_resume;
		result.reason = impl_->stepping ? ::uml::cpu::ExitReason::single_step :
			::uml::cpu::ExitReason::instruction_budget;
		return run;
	case Core::EMBEDDER_EXIT_FP_FAULT:
		/* #XM or #MF, a fault at its instruction. */
		result.reason = ::uml::cpu::ExitReason::floating_point_trap;
		result.syndrome = space->fp_fault_vector;
		run.error_code = static_cast<std::int32_t>(space->fp_fault_error);
		return run;
	case Core::EMBEDDER_EXIT_X87_FAULT:
		/* #MF at a waiting instruction, with the status and control words
		 * as the gadget engine reports them. */
		result.reason = ::uml::cpu::ExitReason::floating_point_trap;
		result.syndrome = x87_error_vector;
		run.error_code = static_cast<std::int32_t>(cpu.x87_status |
			(std::uint32_t{cpu.x87_control} << 16U));
		return run;
	case Core::EMBEDDER_EXIT_ALIGNMENT_FAULT:
		/* #AC, which reports no address. */
		result.reason = ::uml::cpu::ExitReason::memory_fault;
		result.fault.address = 0;
		result.fault.access = MemoryAccess::read;
		result.fault.alignment = true;
		return run;
	case Core::EMBEDDER_EXIT_MEMORY_FAULT:
		result.reason = ::uml::cpu::ExitReason::memory_fault;
		result.fault.address = frame->Embedder.FaultAddress;
		result.fault.access = static_cast<MemoryAccess>(frame->Embedder.FaultAccess);
		if (space->gather_fault)
			complete_gather(cpu, memory, result.fault);
		return run;
	case Core::EMBEDDER_EXIT_BREAK:
		break;
	case Core::EMBEDDER_EXIT_UNSUPPORTED:
		/* An operation the embedding cannot perform yet: lane 5 owns
		 * them, and a guest that reaches one should say so. */
		std::fprintf(stderr, "Darwin x86 JIT: unsupported operation at rip=%#llx address=%#llx\n",
			static_cast<unsigned long long>(cpu.rip), static_cast<unsigned long long>(frame->Embedder.FaultAddress));
		return run;
	default:
		std::fprintf(stderr, "Darwin x86 JIT: dispatch returned without an exit at rip=%#llx\n",
			static_cast<unsigned long long>(cpu.rip));
		return run;
	}

	const auto fault = frame->SynchronousFaultData;
	switch (fault.Signal) {
	case Core::EMBEDDER_SIGNAL_SEGMENT:
		/* The host's segment model runs the instruction at RIP. */
		result.reason = ::uml::cpu::ExitReason::instruction_budget;
		run.segment_instruction = true;
		return run;
	case Core::EMBEDDER_SIGNAL_SEGMENT_CHECK:
		/* And checks the accesses of this one exactly. */
		result.reason = ::uml::cpu::ExitReason::instruction_budget;
		run.segment_check = true;
		return run;
	case Core::EMBEDDER_SIGNAL_SYSCALL:
		result.reason = ::uml::cpu::ExitReason::system_call;
		cpu.system_call_32bit = fault.TrapNo == 0x80;
		return run;
	case Core::EMBEDDER_SIGNAL_DIVIDE:
		result.reason = ::uml::cpu::ExitReason::floating_point_trap;
		result.syndrome = X86State::X86_TRAPNO_DE;
		return run;
	case Core::FAULT_SIGTRAP:
		if (fault.TrapNo == X86State::X86_TRAPNO_DB && fault.si_code == 2) {
			result.reason = ::uml::cpu::ExitReason::single_step;
			return run;
		}
		result.reason = ::uml::cpu::ExitReason::breakpoint;
		result.syndrome = fault.TrapNo;
		return run;
	case Core::FAULT_SIGSEGV:
		if (fault.TrapNo == X86State::X86_TRAPNO_PF) {
			/* An instruction fetch from a page that is not executable: the
			 * instruction's first byte, or the page its tail reaches, as
			 * the fetch found them. The page may have become executable
			 * since, as when another vCPU's fork replaced its mapping, so
			 * asking again would name the page after a present one. The
			 * block that reported it must not outlive the fault, which the
			 * kernel may resolve. */
			const auto address = space->fetch_fault ? *space->fetch_fault :
				memory.is_executable(cpu.rip) ? (cpu.rip | (guest_page_size - 1)) + 1 : cpu.rip;
			space->invalidate_code(cpu.rip, 16);
			result.reason = ::uml::cpu::ExitReason::memory_fault;
			result.fault = {address, MemoryAccess::execute};
			return run;
		}
		result.reason = ::uml::cpu::ExitReason::breakpoint;
		result.syndrome = fault.TrapNo;
		run.error_code = fault.err_code;
		return run;
	case Core::FAULT_SIGILL:
		result.reason = ::uml::cpu::ExitReason::illegal_instruction;
		if (trace_enabled())
			std::fprintf(stderr, "Darwin x86 JIT: #UD at rip=%#llx (trap %u code %u)\n",
				static_cast<unsigned long long>(cpu.rip), fault.TrapNo, fault.si_code);
		return run;
	default:
		std::fprintf(stderr, "Darwin x86 JIT: unexpected guest exception signal %u trap %u at rip=%#llx\n",
			fault.Signal, fault.TrapNo, static_cast<unsigned long long>(cpu.rip));
		return run;
	}
}

bool fex_engine_host_supported(const ::uml::platform::HostCapabilities &host) noexcept
{
	return host.has(::uml::platform::ArmFeature::lse2) && host.has(::uml::platform::ArmFeature::lse);
}

bool fex_engine_available(const ::uml::platform::HostCapabilities &host) noexcept
{
	return fex_engine_host_supported(host) && ::uml::cpu::jit_memory::available();
}

} // namespace uml::cpu::x86_64::jit
