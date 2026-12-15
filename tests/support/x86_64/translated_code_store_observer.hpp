// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace uml::cpu::x86_64::jit {
struct JitCommittedBudget;
}

extern "C" bool UmlX86CodeStoreMeasurementEnabled() noexcept;
extern "C" bool UmlX86CodeStoreMeasurementBounded() noexcept;
extern "C" void UmlX86CodeStoreMeasurementPlan(
	const uml::cpu::x86_64::jit::JitCommittedBudget &) noexcept;
#if UML_X86_TRANSLATED_CODE_REFERENCE
extern "C" void UmlX86CodeStoreReferenceReport() noexcept;
#endif

namespace uml::testing::x86_64 {

using CompilationObserver = void (*)(void *, std::uint64_t, std::uint64_t,
	std::uint64_t, bool) noexcept;

class StoreObserverScope final {
public:
	StoreObserverScope(void *context, CompilationObserver observer) noexcept;
	~StoreObserverScope();
	StoreObserverScope(const StoreObserverScope &) = delete;
	StoreObserverScope &operator=(const StoreObserverScope &) = delete;

private:
	void *previous_context_;
	CompilationObserver previous_observer_;
};

enum class StoreTraceKind : std::uint8_t { compiled = 1, placed, engine_end };

struct StoreTraceRecord {
	std::uint64_t time_ns{};
	std::uint64_t generation{};
	std::uint64_t mode{};
	std::uint64_t guest_begin{};
	std::uint64_t fingerprint{};
	std::uint32_t guest_bytes{};
	std::uint16_t entry_offset{};
	StoreTraceKind kind{};
	std::uint8_t flags{};
};
static_assert(sizeof(StoreTraceRecord) == 48);

class StoreObserver final {
public:
	void compiled(std::uint64_t generation, std::uint64_t mode, std::uint64_t begin,
		      std::uint32_t length, std::uint16_t entry_offset,
		      std::optional<std::uint64_t> fingerprint) noexcept;
	void placed(std::uint64_t generation, std::uint64_t mode, std::uint64_t rip) noexcept;
	void finish(std::uint64_t wraps) noexcept;

private:
	void push(StoreTraceRecord record) noexcept;
	void flush() noexcept;

	std::array<StoreTraceRecord, 256> records_;
	std::size_t size_{};
	std::uint64_t translations_{};
	std::uint64_t placements_{};
	std::uint64_t unresolved_{};
};
static_assert(sizeof(StoreObserver) <= 16U * 1024U);

} // namespace uml::testing::x86_64
