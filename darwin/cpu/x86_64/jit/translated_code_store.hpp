// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <FEXCore/Core/EmbedderCodeStore.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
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
	/* What a translation from a file unpacks to, beside its bytes. */
	std::array<FEXCore::Context::StoreSite,
		std::tuple_size_v<decltype(FEXCore::Context::StoreCompileScratch::Sites)>> sites;
	std::array<FEXCore::Context::StoreByte, FEXCore::Context::StorePageSize> observed;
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

class TranslatedCodeFiles;
struct TranslatedFilesConfig;

class TranslatedCodeStore final {
public:
	using Page = std::span<const std::uint8_t, FEXCore::Context::StorePageSize>;

	/* With `files`, a second tier keeps translations across app starts
	 * (translated_code_files.hpp), its index inside the same memory. A
	 * folder that cannot be used leaves the store as it is without. */
	explicit TranslatedCodeStore(const TranslatedFilesConfig *files = nullptr) noexcept;
	~TranslatedCodeStore();
	TranslatedCodeStore(const TranslatedCodeStore &) = delete;
	TranslatedCodeStore &operator=(const TranslatedCodeStore &) = delete;

	[[nodiscard]] bool available() const noexcept { return impl_ != nullptr; }
	[[nodiscard]] TranslatedCodeFiles *files() const noexcept { return files_.get(); }

	[[nodiscard]] bool lookup(const StoreRequest &request, Page page, StoreCopy &copy,
		FEXCore::Context::StoredCode &unit, StorePlacement &placement) noexcept;
	void compiled(const StoreRequest &request, Page page,
		const FEXCore::Context::StoreReadRecord &reads,
		const FEXCore::Context::StoreEmission &emission,
		StoreRecordedBytes &recorded) noexcept;
	void placed(StorePlacement placement) noexcept;

private:
	[[nodiscard]] bool lookup_memory(std::uint64_t hash, const StoreRequest &request, Page page,
		StoreCopy &copy, FEXCore::Context::StoredCode &unit, StorePlacement &placement) noexcept;
	bool insert(std::uint64_t hash, const StoreRequest &request,
		std::span<const FEXCore::Context::StoreByte> bytes,
		const FEXCore::Context::StoreEmission &emission) noexcept;

	struct Impl;
	Impl *impl_{};
	std::size_t bytes_{};
	std::unique_ptr<TranslatedCodeFiles> files_;
};

} // namespace uml::cpu::x86_64::jit
