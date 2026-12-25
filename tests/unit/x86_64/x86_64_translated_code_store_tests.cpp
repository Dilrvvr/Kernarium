// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/x86_64/jit/jit_cache_geometry.hpp"
#include "cpu/x86_64/jit/translated_code_store.hpp"

#include <array>
#include <barrier>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <sys/mman.h>
#include <thread>

namespace {

namespace jit = uml::cpu::x86_64::jit;
using namespace FEXCore::Context;
using Page = std::array<std::uint8_t, StorePageSize>;
unsigned refused_mappings{};
bool refuse_store_mapping{};

} // namespace

extern "C" void *mmap(void *hint, std::size_t length, int protection,
	int flags, int descriptor, off_t offset)
{
	if (refuse_store_mapping && length == jit::translated_store_bytes &&
	    protection == (PROT_READ | PROT_WRITE) && flags == (MAP_PRIVATE | MAP_ANON)) {
		++refused_mappings;
		errno = ENOMEM;
		return MAP_FAILED;
	}
	static auto *real_map = reinterpret_cast<decltype(&mmap)>(dlsym(RTLD_NEXT, "mmap"));
	return real_map(hint, length, protection, flags, descriptor, offset);
}

namespace {

void require(bool condition, const char *message)
{
	if (!condition) {
		std::fprintf(stderr, "%s\n", message);
		std::exit(1);
	}
}

void proof_and_mode()
{
	jit::TranslatedCodeStore store;
	Page page{};
	page[4] = 7;
	page[31] = 11; // A peek outside the candidate prefix.
	jit::StoreRecordedBytes recorded;
	StoreReadRecord reads;
	reads.Observe(4, 7);
	reads.Observe(31, 11);
	const std::array<std::uint8_t, 64> code{};
	store.compiled({0x1004, 0, {}}, page, reads, {4, true, {}, code}, recorded);

	jit::StoreCopy copy;
	StoredCode unit;
	jit::StorePlacement placement;
	jit::StoreRequest request{0x2004, 0, {}};
	require(store.lookup(request, page, copy, unit, placement), "equal bytes missed at a shifted guest page");
	require(unit.EntryOffset == 4 && unit.SourceRIP == 0x1004 && unit.Bytes.size() == 2,
		"copy lost the entry or byte observations");
	store.placed(placement);
	page[31] ^= 1;
	require(!store.lookup(request, page, copy, unit, placement), "changed peek passed proof");
	page[31] ^= 1;
	request.mode = 1ULL << 32;
	require(!store.lookup(request, page, copy, unit, placement), "mode mismatch reused code");
	request.mode = 1;
	require(!store.lookup(request, page, copy, unit, placement), "32-bit code got 64-bit code");
	request.mode = 0;
	request.config.Words[2] = 1;
	require(!store.lookup(request, page, copy, unit, placement), "configuration mismatch reused code");
	request.config.Words[2] = 0;
	++request.rip;
	require(!store.lookup(request, page, copy, unit, placement), "misaligned entry reused code");
	reads.Observe(4, 8);
	request.rip = 0x3008;
	store.compiled(request, page, reads, {4, true, {}, code}, recorded);
	require(!store.lookup(request, page, copy, unit, placement), "torn decode entered the store");
	// Change a byte beyond the prefix after decode, then restore it.
	// A stale insertion would now have matching bytes in the same bucket.
	request = {0x4008, 1, {}};
	reads.Reset();
	reads.Observe(31, page[31]);
	page[31] ^= 1;
	store.compiled(request, page, reads, {4, true, {}, code}, recorded);
	page[31] ^= 1;
	require(!store.lookup(request, page, copy, unit, placement), "changed decoder observation was inserted");
	store.compiled(request, page, reads, {4, true, {}, code}, recorded);
	require(store.lookup(request, page, copy, unit, placement) && unit.Bytes.size() == 1 &&
		unit.Bytes.front().Offset == 31, "capture reuse retained the previous decode");
	request.mode = 0;
	require(!store.lookup(request, page, copy, unit, placement), "64-bit code got 32-bit code");
	/* A unit FEX could not place again is not kept: one without the shared
	 * stubs, or entered outside its code. */
	request = {0x5010, 0, {}};
	store.compiled(request, page, reads, {4, false, {}, code}, recorded);
	store.compiled(request, page, reads, {64, true, {}, code}, recorded);
	store.compiled(request, page, reads, {6, true, {}, code}, recorded);
	require(!store.lookup(request, page, copy, unit, placement), "a unit that cannot be placed was kept");
	store.compiled(request, page, reads, {4, true, {}, code}, recorded);
	require(store.lookup(request, page, copy, unit, placement), "a unit that can be placed was not kept");
	/* One that observed no byte would be served to any page. */
	StoreReadRecord nothing;
	nothing.Observe(4, 7);
	nothing.Read.reset();
	request = {0x6020, 0, {}};
	store.compiled(request, page, nothing, {4, true, {}, code}, recorded);
	require(!store.lookup(request, page, copy, unit, placement), "a unit with nothing to prove was kept");
	std::puts("translated store proof, mode and configuration passed");
}

void copy_out_survives_eviction()
{
	jit::TranslatedCodeStore store;
	Page page{};
	jit::StoreRecordedBytes recorded;
	StoreReadRecord reads;
	reads.Observe(20, 0);
	std::array<std::uint8_t, 45000> code{};
	code[44998] = 43;
	const jit::StoreRequest request{0x1000, 0, {}};
	store.compiled(request, page, reads, {4, true, {}, code}, recorded);
	jit::StoreCopy copy;
	StoredCode unit;
	jit::StorePlacement placement;
	require(store.lookup(request, page, copy, unit, placement), "original copy unavailable");
	std::barrier copied{2};
	std::jthread writer([&] {
		copied.arrive_and_wait();
		Page replacement{};
		jit::StoreRecordedBytes recorded;
		code[44998] = 69;
		for (unsigned i = 1; i <= 4096; ++i) {
			replacement[0] = static_cast<std::uint8_t>(i);
			replacement[1] = static_cast<std::uint8_t>(i >> 8);
			StoreReadRecord proof;
			proof.Observe(0, replacement[0]);
			proof.Observe(1, replacement[1]);
			store.compiled(request, replacement, proof, {4, true, {}, code}, recorded);
		}
	});
	copied.arrive_and_wait();
	writer.join();
	require(unit.Code[44998] == 43, "eviction corrupted an in-flight native copy");
	store.placed(placement);
	require(!store.lookup(request, page, copy, unit, placement), "pressure did not evict the original");
	std::puts("translated store copy survived eviction under concurrent use");
}

void concurrent_lookup_and_insert()
{
	jit::TranslatedCodeStore store;
	constexpr jit::StoreRequest request{0x1000, 0, {}};
	std::barrier start{2};
	std::barrier round{2};
	std::jthread writer([&] {
		Page page{};
		jit::StoreRecordedBytes recorded;
		StoreReadRecord reads;
		reads.Observe(24, 7);
		page[24] = 7;
		std::array<std::uint8_t, 45000> code{};
		for (unsigned index = 0; index < 256; ++index) {
			start.arrive_and_wait();
			code.back() = static_cast<std::uint8_t>(index);
			store.compiled({request.rip, index, {}}, page, reads, {4, true, {}, code}, recorded);
			round.arrive_and_wait();
		}
	});
	Page page{};
	page[24] = 7;
	jit::StoreCopy copy;
	StoredCode unit;
	jit::StorePlacement placement;
	for (unsigned index = 0; index < 256; ++index) {
		const jit::StoreRequest key{request.rip, index, {}};
		start.arrive_and_wait();
		if (store.lookup(key, page, copy, unit, placement))
			require(unit.Code.size() == 45000 && unit.Code.back() == index,
				"concurrent lookup returned an incomplete insertion");
		round.arrive_and_wait();
		require(store.lookup(key, page, copy, unit, placement) && unit.Code.back() == index,
			"the completed insertion was not visible");
	}
	std::puts("translated store concurrent lookup and insertion passed");
}

void refused_arena_is_unavailable()
{
	jit::JitCacheRegistry registry{false};
	require(registry.publish(400U * 1024U * 1024U, 6, jit::default_cache_budget_per_executor),
		"funded Mac plan rejected");
	refuse_store_mapping = true;
	require(registry.store() == nullptr && registry.store() == nullptr && refused_mappings == 1,
		"arena mapping refusal left a store available or retried its mmap");
	refuse_store_mapping = false;
	std::puts("translated store arena mmap refusal passed");
}

void geometry()
{
	constexpr auto mib = 1024U * 1024U;
	constexpr auto kib = 1024U;
	const auto small = jit::plan_jit_cache(88 * mib, 6, 256 * mib);
	const auto funded = jit::plan_jit_cache(272 * mib, 6, 256 * mib);
	const auto below_floor = jit::plan_jit_cache(272 * mib - 1, 6, 256 * mib);
	const auto phone = jit::plan_jit_cache(400 * mib, 6, 256 * mib);
	const auto stock = jit::plan_jit_cache(400 * mib, 6, 256 * mib, false);
	const auto many = jit::plan_jit_cache(272 * mib, 32, 256 * mib);
	const auto many_stock = jit::plan_jit_cache(272 * mib, 32, 256 * mib, false);
	require(small.geometry.code_share_bytes == 4640 * kib && small.store_bytes == 0,
		"small class paid for the store");
	require(below_floor.store_bytes == 0 && funded.geometry.code_share_bytes == 5616 * kib &&
		funded.store_bytes == 64 * mib + 768 * kib, "the first funded class changed");
	require(phone.geometry.code_share_bytes == 9392 * kib && phone.geometry.awake_spaces_per_executor == 4 &&
		phone.geometry.lookup_l1_entries == 32768 && phone.store_bytes == 64 * mib + 768 * kib,
		"400 MiB class changed geometry");
	require(stock.store_bytes == 0 && stock.geometry.code_share_bytes == 11408 * kib,
		"stock geometry did not keep the full budget");
	require(many.store_bytes == 0 && many.geometry == many_stock.geometry &&
		many_stock.geometry.executable_bytes() == 122 * mib,
		"32 carriers at the funding floor paid for the store below 70% executable room");
	require(phone.geometry.total_bytes() + phone.store_bytes <= 400 * mib,
		"the phone geometry overspent its class");
	require(!jit::plan_jit_cache(400 * mib, 0, 256 * mib).geometry.valid(),
		"invalid carrier count admitted");
	std::puts("translated store inside funded cache class");
}

} // namespace

int main()
{
	proof_and_mode();
	copy_out_survives_eviction();
	concurrent_lookup_and_insert();
	refused_arena_is_unavailable();
	geometry();
}
