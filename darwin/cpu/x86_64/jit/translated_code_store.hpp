// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <FEXCore/Core/EmbedderCodeStore.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace uml::cpu::x86_64::jit {

inline constexpr std::size_t translated_store_bytes = 64U * 1024U * 1024U;
inline constexpr std::size_t translated_store_carrier_bytes = 128U * 1024U;
inline constexpr std::size_t translated_unit_bytes = 64U * 1024U;

struct StoreRequest {
	std::uint64_t rip;
	std::uint64_t mode;
	FEXCore::Context::StoreConfiguration config;
};

struct StorePlacement {
	std::uint64_t hash{};
	std::uint64_t ticket{};
};

struct StoreCopy {
	alignas(FEXCore::Context::StoreSite) std::array<std::byte, translated_unit_bytes> bytes;
};

using StoreRecordedBytes = std::array<FEXCore::Context::StoreByte, FEXCore::Context::StorePageSize>;

// A carrier owns one scratch area across its address-space contexts. The
// compile, copy-out and insertion all finish before its next dispatch.
// Stack painting on x86 smoke and code-write guests reached 5.8 KiB of the
// 64 KiB task stack in both funding arms, an 11x margin.
struct StoreScratch {
	StoreCopy copy;
	FEXCore::Context::StoreCompileScratch compile;
	StoreRecordedBytes recorded;
};
static_assert(sizeof(StoreScratch) <= translated_store_carrier_bytes);

class TranslatedCodeStore final {
public:
	using Page = std::span<const std::uint8_t, FEXCore::Context::StorePageSize>;

	TranslatedCodeStore() noexcept;
	~TranslatedCodeStore();
	TranslatedCodeStore(const TranslatedCodeStore &) = delete;
	TranslatedCodeStore &operator=(const TranslatedCodeStore &) = delete;

	[[nodiscard]] bool available() const noexcept { return impl_ != nullptr; }

	[[nodiscard]] bool lookup(const StoreRequest &request, Page page, StoreCopy &copy,
		FEXCore::Context::StoredCode &unit, StorePlacement &placement) noexcept;
	void compiled(const StoreRequest &request, Page page,
		const FEXCore::Context::StoreReadRecord &reads,
		const FEXCore::Context::StoreEmission &emission,
		StoreRecordedBytes &recorded) noexcept;
	void placed(StorePlacement placement) noexcept;

private:
	struct Impl;
	Impl *impl_{};
};

} // namespace uml::cpu::x86_64::jit
