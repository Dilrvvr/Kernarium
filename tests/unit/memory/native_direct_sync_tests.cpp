// SPDX-License-Identifier: GPL-2.0-or-later
#include "domain_contract.hpp"
#include "native_address_space.hpp"
#include "native_window_test_support.hpp"
#include "require.hpp"
#include "scratch_backing.hpp"
#include "uml_darwin_memory.h"

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string_view>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>

namespace uml::memory::testing {

struct NativeDirectSyncAccess final {
	static bool hit(const NativeAddressSpace &space, std::uintptr_t address,
		std::uint64_t length) noexcept
	{
		return space.cached_direct_range(address, length);
	}

	static bool hit_during_write(NativeAddressSpace &space,
		std::uintptr_t address, std::uint64_t length)
	{
		const NativeAddressSpace::WriterGuard writer{space};
		return hit(space, address, length);
	}
};

} // namespace uml::memory::testing

namespace {

using uml::memory::NativeAddressSpace;
using uml::memory::testing::NativeDirectSyncAccess;
using uml::testing::require;
constexpr std::uint64_t guest_page = 4096;
constexpr int writable = PROT_READ | PROT_WRITE;

class MappingFixture final {
public:
	const std::size_t host_page = static_cast<std::size_t>(getpagesize());
	const std::uintptr_t direct =
		uml::testing::reserve_native_test_window(2 * host_page);
	const std::uintptr_t other = direct + host_page;
	const uml::testing::ScratchBacking backing{
		"uml-native-direct-sync.XXXXXX", 2 * host_page};
	NativeAddressSpace space;

	MappingFixture()
	{
		require(direct != 0, "native window reservation failed");
		require(uml::testing::release_native_test_window(
			direct, 2 * host_page), "could not release test window");
	}

	~MappingFixture()
	{
		space.retire();
		(void)munmap(reinterpret_cast<void *>(direct), 2 * host_page);
	}

	void map_direct(NativeAddressSpace &owner, std::uintptr_t slot) const
	{
		require(owner.map_direct(slot, backing.descriptor(), 0,
			host_page, writable) == 0, "could not map a direct slot");
	}

	void map_shadow(std::uintptr_t slot)
	{
		require(space.map(slot, backing.descriptor(), guest_page, guest_page,
			writable) == 0, "could not map a shadow");
	}

	void warm()
	{
		map_direct(space, direct);
		require(space.sync_direct_unless_shadow(direct, guest_page) == 0);
		require(NativeDirectSyncAccess::hit(space, direct, guest_page),
			"the locked answer did not populate the cache");
	}
};

void check_writer(std::string_view writer)
{
	MappingFixture f;
	f.map_shadow(f.other);
	f.warm();

	int result = 0;
	if (writer == "map-direct")
		f.map_direct(f.space, f.other);
	else if (writer == "protect-direct")
		result = f.space.protect_direct(f.direct, f.host_page, PROT_READ);
	else if (writer == "unmap-direct")
		result = f.space.unmap_direct(f.direct, f.host_page);
	else if (writer == "flush-direct")
		result = f.space.flush_direct(f.direct, f.host_page);
	else if (writer == "map")
		f.map_shadow(f.direct);
	else if (writer == "publish-backing")
		result = f.space.publish_backing(
			f.backing.descriptor(), guest_page, guest_page);
	else if (writer == "protect")
		result = f.space.protect(f.direct, guest_page, PROT_READ);
	else if (writer == "unmap")
		result = f.space.unmap(f.other, guest_page);
	else if (writer == "flush")
		result = f.space.flush(f.other, guest_page);
	else if (writer == "refresh")
		result = f.space.refresh(f.other, guest_page);
	else if (writer == "reload-from-backing")
		result = f.space.reload_from_backing(f.other, guest_page);
	else if (writer == "retire")
		f.space.retire();
	else
		require(false, "unknown writer");
	require(result == 0, "writer failed");
	require(!NativeDirectSyncAccess::hit(f.space, f.direct, guest_page),
		"writer left a cached verdict live");

	if (writer == "retire") {
		require(f.space.sync_direct_unless_shadow(f.direct, guest_page) == -1 &&
			errno == ESHUTDOWN, "a retired space accepted a sync");
	} else if (writer == "map" || writer == "protect") {
		require(f.space.sync_direct_unless_shadow(f.direct, guest_page) == 1,
			"the old direct answer hid a shadow");
	}
}

void check_writer_entry()
{
	MappingFixture f;
	f.warm();
	require(!NativeDirectSyncAccess::hit_during_write(
		f.space, f.direct, guest_page),
		"cached verdict survived acquisition of the writer guard");
}

void check_wrap()
{
	uml::memory::NativeDirectSyncCache<2> cache;
	constexpr unsigned host_page_shift = 14;
	constexpr std::size_t host_page = std::size_t{1} << host_page_shift;
	cache.remember(host_page, host_page_shift);
	require(cache.contains(host_page, host_page_shift));
	for (int epoch = 0; epoch < 4; ++epoch) {
		cache.advance();
		require(!cache.contains(host_page, host_page_shift),
			"old entry survived epoch tag reuse");
	}
	cache.remember(host_page, host_page_shift);
	require(cache.contains(host_page, host_page_shift), "wrapped epoch was unusable");
}

void check_ranges()
{
	MappingFixture f;
	f.warm();
	NativeAddressSpace foreign;
	require(foreign.sync_direct_unless_shadow(f.direct, guest_page) == -1 &&
		errno == EBUSY, "a foreign domain accepted a direct slot");
	require(!NativeDirectSyncAccess::hit(foreign, f.direct, guest_page));

	f.map_direct(foreign, f.other);
	require(f.space.sync_direct_unless_shadow(f.direct, guest_page) == 0);
	require(NativeDirectSyncAccess::hit(f.space, f.direct, guest_page));
	require(f.space.sync_direct_unless_shadow(
		f.other - guest_page, 2 * guest_page) == -1 && errno == EBUSY,
		"a cached first slot hid the foreign second slot");

	foreign.retire();
	require(f.space.sync_direct_unless_shadow(f.other, guest_page) == 0);
	require(!NativeDirectSyncAccess::hit(f.space, f.other, guest_page),
		"an unowned slot was cached");

	f.map_direct(f.space, f.other);
	require(f.space.sync_direct_unless_shadow(
		f.other - guest_page, 2 * guest_page) == 0);
	require(!NativeDirectSyncAccess::hit(f.space, f.direct, guest_page) &&
		!NativeDirectSyncAccess::hit(f.space, f.other, guest_page),
		"a multi-slot answer was cached");
	require(f.space.sync_direct_unless_shadow(f.other, guest_page) == 0);
	require(NativeDirectSyncAccess::hit(f.space, f.other, guest_page));
	require(f.space.sync_direct_unless_shadow(f.other, 0) == -1 && errno == EINVAL);
	require(f.space.sync_direct_unless_shadow(f.other,
		std::numeric_limits<std::uint64_t>::max()) == -1 && errno == EINVAL);
}

std::uint64_t active_domain{};
bool provide_domain(std::uint64_t &domain) noexcept
{
	domain = active_domain;
	return domain != 0;
}

void check_thread_cache()
{
	using namespace uml::memory;
	MappingFixture f;
	set_domain_provider(&provide_domain);
	active_domain = 123;
	const auto original = native_address_space();
	require(original && borrow_native_address_space() == original.get());
	f.map_direct(*original, f.direct);
	require(darwin_uml_vm_sync_from_backing(f.direct) == 0);

	active_domain = 124;
	const auto other = native_address_space();
	require(other && other != original && borrow_native_address_space() == other.get());
	require(other->sync_direct_unless_shadow(f.direct, guest_page) == -1 &&
		errno == EBUSY);
	retire_domain(active_domain);

	active_domain = 123;
	require(borrow_native_address_space() == original.get());
	active_domain = 0;
	retire_domain(123);
	/* Reuse the same key without an intervening cache lookup. Only the
	 * retirement sequence distinguishes the cached owner from its successor. */
	active_domain = 123;
	const auto replacement = native_address_space();
	require(replacement && replacement != original);
	require(darwin_uml_vm_sync_from_backing(f.direct) == 0,
		"the bridge resolved a retired owner");
	require(borrow_native_address_space() == replacement.get(),
		"the thread cache reused a retired owner");
	require(original->sync_direct_unless_shadow(f.direct, guest_page) == -1 &&
		errno == ESHUTDOWN);
	active_domain = 0;
	retire_domain(123);
	require(borrow_native_address_space() == nullptr && errno == ESRCH);
	set_domain_provider(nullptr);
}

void check_concurrent_sync()
{
	MappingFixture f;
	f.warm();
	std::atomic<unsigned> phase{};
	std::atomic<bool> done{};
	constexpr std::size_t reader_count = 4;
	constexpr unsigned checks_per_reader = 64;
	constexpr unsigned held_conversions = 128;
	constexpr unsigned racing_conversions = 128;
	struct Observation final {
		unsigned phase;
		unsigned checks;
	};
	std::array<std::atomic<Observation>, reader_count> observed{};
	std::array<std::thread, reader_count> readers;
	for (std::size_t index = 0; index < readers.size(); ++index)
		readers[index] = std::thread([&, index] {
			Observation count{};
			while (!done.load()) {
				const auto before = phase.load();
				const int result = f.space.sync_direct_unless_shadow(
					f.direct, guest_page);
				const auto after = phase.load();
				require(result == 0 || result == 1);
				if (before == after && before % 2 == 0) {
					require(result == static_cast<int>((before / 2) % 2),
						"sync disagreed with a stable mapping");
					if (count.phase != before)
						count = {before, 0};
					++count.checks;
					observed[index].store(count, std::memory_order_relaxed);
				}
			}
		});

	const auto deadline = std::chrono::steady_clock::now() +
		std::chrono::seconds{20};
	const auto await_observations = [&](unsigned expected) {
		std::array<unsigned, reader_count> checks{};
		for (std::size_t index = 0; index < observed.size(); ++index) {
			for (;;) {
				const auto sample = observed[index].load(std::memory_order_relaxed);
				if (sample.phase == expected && sample.checks >= checks_per_reader) {
					checks[index] = sample.checks;
					break;
				}
				require(std::chrono::steady_clock::now() < deadline,
					"reader missed the stable mapping phase");
				std::this_thread::yield();
			}
		}
		std::printf("phase %u %s checked %u %u %u %u\n", expected / 2,
			expected % 4 == 0 ? "direct" : "shadow",
			checks[0], checks[1], checks[2], checks[3]);
	};

	await_observations(0);
	for (unsigned i = 1; i <= held_conversions + racing_conversions; ++i) {
		phase.store(2 * i - 1);
		if (i % 2 != 0)
			f.map_shadow(f.direct);
		else
			f.map_direct(f.space, f.direct);
		phase.store(2 * i);
		require(f.space.sync_direct_unless_shadow(f.direct, guest_page) ==
			static_cast<int>(i % 2), "sync disagreed after a conversion");
		if (i <= held_conversions)
			await_observations(2 * i);
	}
	done.store(true);
	for (auto &reader : readers)
		reader.join();
}

} // namespace

int main(int argc, char **argv)
{
	require(argc == 2, "a case name is required");
	const std::string_view test{argv[1]};
	if (test == "wrap") {
		check_wrap();
		return 0;
	}

	uml::testing::NativeTestWindowScope window;
	require(window.entered(), "could not configure native test window");
	if (test == "writer-entry")
		check_writer_entry();
	else if (test == "ranges")
		check_ranges();
	else if (test == "thread-cache")
		check_thread_cache();
	else if (test == "concurrent")
		check_concurrent_sync();
	else
		check_writer(test);
}
