// SPDX-License-Identifier: GPL-2.0-or-later
#include "translated_code_store_observer.hpp"
#include "cpu/x86_64/jit/jit_cache_geometry.hpp"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <time.h>
#include <unistd.h>

namespace uml::testing::x86_64 {
namespace {

struct TraceFile {
	std::mutex mutex;
	int fd{-1};
	bool failed{};

	TraceFile() noexcept
	{
		const auto *path = std::getenv("DARWIN_UML_X86_TRANSLATED_CODE_TRACE");
		if (path == nullptr)
			return;
		if (path[0] == '/')
			fd = ::open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
		if (fd < 0)
			std::fputs("JITMEAS X86_STORE trace unavailable\n", stderr);
	}
};

TraceFile &trace_file() noexcept
{
	// The test runner can drain a static engine during process teardown.
	[[clang::no_destroy]] static TraceFile file;
	return file;
}

} // namespace

thread_local void *current_context;
thread_local CompilationObserver current_observer;

StoreObserverScope::StoreObserverScope(void *context, CompilationObserver observer) noexcept
	: previous_context_{current_context}, previous_observer_{current_observer}
{
	current_context = context;
	current_observer = observer;
}

StoreObserverScope::~StoreObserverScope()
{
	current_context = previous_context_;
	current_observer = previous_observer_;
}

extern "C" void FEXTranslatedCodePublication(std::uint64_t entry, std::uint64_t begin,
	std::uint64_t length, bool placed) noexcept
{
	if (current_observer != nullptr)
		current_observer(current_context, entry, begin, length, placed);
}

extern "C" bool UmlX86CodeStoreMeasurementEnabled() noexcept
{
	static const bool enabled = [] {
		const auto *mode = std::getenv("DARWIN_UML_X86_TRANSLATED_CODE_STORE");
		if (mode == nullptr || std::strcmp(mode, "on") == 0)
			return true;
		if (std::strcmp(mode, "off") == 0)
			return false;
		std::fputs("JITMEAS X86_STORE arm must be on or off\n", stderr);
		std::abort();
	}();
	return enabled;
}

extern "C" bool UmlX86CodeStoreMeasurementBounded() noexcept
{
	const auto *bounded = std::getenv("DARWIN_UML_X86_TRANSLATED_CODE_BOUNDED");
	return bounded != nullptr && std::strcmp(bounded, "1") == 0;
}

extern "C" void UmlX86CodeStoreMeasurementPlan(const ::uml::cpu::x86_64::jit::JitCommittedBudget &budget) noexcept
{
	const auto &g = budget.geometry;
	std::fprintf(stderr, "JITMEAS X86_STORE ARM mode=%s carriers=%u class-bytes=%zu "
		"spaces=%zu share-bytes=%zu pool-bytes=%zu l1=%zu native-bytes=%zu rx-request-bytes=%zu "
		"rx-actual-bytes=%zu store-reserve-bytes=%zu observer-reserve-bytes=%zu\n",
		UmlX86CodeStoreMeasurementEnabled() ? "on" : "off", budget.executors, budget.total_bytes,
		g.spaces_per_executor, g.code_share_bytes, g.code_pool_bytes,
		g.lookup_l1_entries, g.total_bytes(),
		g.executable_bytes(), budget.region_bytes, budget.store_bytes, budget.observer_bytes);
	std::fputs("JITMEAS X86_STORE OBSERVER\n", stderr);
}

#if UML_X86_TRANSLATED_CODE_REFERENCE
namespace {
struct OracleTotals {
	std::atomic_uint64_t checked{}, shifted{}, differences{};
};
OracleTotals &oracle()
{
	static OracleTotals result;
	return result;
}
} // namespace

extern "C" bool FEXTranslatedCodeReferenceEnabled() noexcept
{
	const auto *enabled = std::getenv("DARWIN_UML_X86_TRANSLATED_CODE_REFERENCE");
	return enabled != nullptr && std::strcmp(enabled, "1") == 0;
}

extern "C" void UmlX86CodeStoreReferenceReport() noexcept
{
	if (!FEXTranslatedCodeReferenceEnabled())
		return;
	auto &totals = oracle();
	std::fprintf(stderr, "JITMEAS X86_STORE REFERENCE checked=%llu shifted=%llu differences=%llu\n",
		totals.checked.exchange(0), totals.shifted.exchange(0), totals.differences.exchange(0));
}

extern "C" std::uint64_t UmlX86CodeStoreChecked() noexcept
{
	return oracle().checked.load(std::memory_order_relaxed);
}

extern "C" std::uint64_t UmlX86CodeStoreDifferences() noexcept
{
	return oracle().differences.load(std::memory_order_relaxed);
}

extern "C" void FEXTranslatedCodeReferenceResult(bool equal, bool shifted, std::size_t difference) noexcept
{
	auto &totals = oracle();
	totals.checked.fetch_add(1, std::memory_order_relaxed);
	totals.shifted.fetch_add(shifted, std::memory_order_relaxed);
	totals.differences.fetch_add(!equal, std::memory_order_relaxed);
	if (!equal)
		std::fprintf(stderr, "JITMEAS X86_STORE reference difference at host offset %zu\n", difference);
}
#endif

void StoreObserver::compiled(std::uint64_t generation, std::uint64_t mode, std::uint64_t begin,
			      std::uint32_t length, std::uint16_t entry_offset,
			      std::optional<std::uint64_t> fingerprint) noexcept
{
	++translations_;
	if (!fingerprint)
		++unresolved_;
	push({.generation = generation, .mode = mode, .guest_begin = begin,
		.fingerprint = fingerprint.value_or(0), .guest_bytes = length, .entry_offset = entry_offset,
		.kind = StoreTraceKind::compiled, .flags = static_cast<std::uint8_t>(fingerprint.has_value())});
}

void StoreObserver::placed(std::uint64_t generation, std::uint64_t mode, std::uint64_t rip) noexcept
{
	++placements_;
	push({.generation = generation, .mode = mode, .guest_begin = rip, .kind = StoreTraceKind::placed});
}

void StoreObserver::push(StoreTraceRecord record) noexcept
{
	if (trace_file().fd < 0)
		return;
	record.time_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	records_[size_++] = record;
	if (size_ == records_.size())
		flush();
}

void StoreObserver::flush() noexcept
{
	auto &file = trace_file();
	std::lock_guard lock{file.mutex};
	auto bytes = std::as_bytes(std::span{records_.data(), size_});
	while (!bytes.empty() && !file.failed) {
		const auto written = ::write(file.fd, bytes.data(), bytes.size());
		if (written < 0 && errno == EINTR)
			continue;
		if (written <= 0) {
			file.failed = true;
			std::fputs("JITMEAS X86_STORE trace write failed\n", stderr);
			break;
		}
		bytes = bytes.subspan(static_cast<std::size_t>(written));
	}
	size_ = 0;
}

void StoreObserver::finish(std::uint64_t wraps) noexcept
{
	/* A footer binds the on-device totals to the offline repeat report.
	 * An interrupted or truncated trace cannot satisfy the footer check. */
	push({.generation = translations_, .mode = placements_,
		.guest_begin = unresolved_, .kind = StoreTraceKind::engine_end});
	flush();
	std::fprintf(stderr, "JITMEAS X86_STORE carrier-end translations=%llu placements=%llu unfingerprinted=%llu wraps=%llu\n",
		translations_, placements_, unresolved_, wraps);
}

} // namespace uml::testing::x86_64
