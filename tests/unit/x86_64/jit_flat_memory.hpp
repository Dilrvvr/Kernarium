// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/* A guest address space of flat, page-aligned regions, for the x86-64 JIT
 * tests that need a program and a stack and nothing else: a region is
 * readable and writable through the engine's software TLB, and the ones
 * marked executable hold the code the engine fetches. */
#include "memory/guest_address_space.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <span>
#include <vector>

namespace uml::testing {

class FlatMemory final : public ::uml::memory::GuestAddressSpace {
public:
	static constexpr std::size_t page_size = 4096;

	/* Set, a refused read, write, validation or host pointer is recorded at
	 * its address, and validation refuses what a read or write would, as the
	 * guest's memory does. */
	bool records_faults{};

	/* A region of `size` bytes (a multiple of the page) at `base`. An
	 * executable one refuses stores unless `writable`. */
	std::byte *add_region(std::uint64_t base, std::size_t size,
		bool executable, bool writable = false)
	{
		auto *bytes = static_cast<std::byte *>(
			std::aligned_alloc(page_size, size));
		std::memset(bytes, 0, size);
		regions_.push_back({base, size, executable, writable || !executable,
			std::unique_ptr<std::byte, Free>{bytes}});
		return bytes;
	}

	/* The region at `base` refuses stores from here on. */
	void refuse_stores(std::uint64_t base) noexcept
	{
		for (auto &region : regions_)
			if (region.base == base)
				region.writable = false;
	}

	[[nodiscard]] bool read(std::uint64_t address,
		std::span<std::byte> destination) override
	{
		const auto *source = locate(address, destination.size());
		if (source == nullptr)
			return refuse(address, ::uml::memory::MemoryAccess::read);
		std::memcpy(destination.data(), source, destination.size());
		return true;
	}

	[[nodiscard]] bool write(std::uint64_t address,
		std::span<const std::byte> source) override
	{
		auto *destination = locate(address, source.size());
		if (destination == nullptr || !is_writable(address))
			return refuse(address, ::uml::memory::MemoryAccess::write);
		std::memcpy(destination, source.data(), source.size());
		return true;
	}

	[[nodiscard]] bool validate_access(std::uint64_t address,
		std::size_t size, ::uml::memory::MemoryAccess access) override
	{
		if (!records_faults ||
			(locate(address, size) != nullptr &&
				(access != ::uml::memory::MemoryAccess::write || is_writable(address))))
			return true;
		return refuse(address, access);
	}

	[[nodiscard]] ::uml::memory::MemoryFault last_fault() const noexcept override
	{
		return fault_;
	}

	[[nodiscard]] bool has_fault() const noexcept override
	{
		return refused_;
	}

	[[nodiscard]] std::byte *atomic_pointer(std::uint64_t address,
		std::size_t size, ::uml::memory::MemoryAccess access) override
	{
		auto *bytes = access != ::uml::memory::MemoryAccess::write || is_writable(address) ?
			locate(address, size) : nullptr;
		if (bytes == nullptr)
			refuse(address, access);
		return bytes;
	}

	[[nodiscard]] bool is_executable(std::uint64_t address) noexcept override
	{
		for (const auto &region : regions_)
			if (region.executable && address >= region.base &&
				address - region.base < region.size)
				return true;
		return false;
	}

private:
	/* Returns false, for a refused access to return. */
	bool refuse(std::uint64_t address,
		::uml::memory::MemoryAccess access) noexcept
	{
		if (records_faults) {
			fault_ = {address, access};
			refused_ = true;
		}
		return false;
	}

	[[nodiscard]] bool is_writable(std::uint64_t address) const noexcept
	{
		for (const auto &region : regions_)
			if (address >= region.base &&
				address - region.base < region.size)
				return region.writable;
		return true;
	}

	struct Free {
		void operator()(std::byte *bytes) const noexcept { std::free(bytes); }
	};
	struct Region {
		std::uint64_t base;
		std::size_t size;
		bool executable;
		bool writable;
		std::unique_ptr<std::byte, Free> bytes;
	};

	[[nodiscard]] std::byte *locate(std::uint64_t address,
		std::size_t size) noexcept
	{
		for (auto &region : regions_)
			if (address >= region.base &&
				address - region.base <= region.size &&
				size <= region.size - (address - region.base))
				return region.bytes.get() + (address - region.base);
		return nullptr;
	}

	std::vector<Region> regions_;
	::uml::memory::MemoryFault fault_{};
	bool refused_{};
};

} // namespace uml::testing
