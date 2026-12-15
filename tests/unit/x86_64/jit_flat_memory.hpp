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

	/* A region of `size` bytes (a multiple of the page) at `base`. */
	std::byte *add_region(std::uint64_t base, std::size_t size,
		bool executable)
	{
		auto *bytes = static_cast<std::byte *>(
			std::aligned_alloc(page_size, size));
		std::memset(bytes, 0, size);
		regions_.push_back({base, size, executable,
			std::unique_ptr<std::byte, Free>{bytes}});
		return bytes;
	}

	[[nodiscard]] bool read(std::uint64_t address,
		std::span<std::byte> destination) override
	{
		const auto *source = locate(address, destination.size());
		if (source == nullptr)
			return false;
		std::memcpy(destination.data(), source, destination.size());
		return true;
	}

	[[nodiscard]] bool write(std::uint64_t address,
		std::span<const std::byte> source) override
	{
		auto *destination = locate(address, source.size());
		if (destination == nullptr || is_executable(address))
			return false;
		std::memcpy(destination, source.data(), source.size());
		return true;
	}

	[[nodiscard]] std::byte *atomic_pointer(std::uint64_t address,
		std::size_t size, ::uml::memory::MemoryAccess access) override
	{
		if (access == ::uml::memory::MemoryAccess::write &&
			is_executable(address))
			return nullptr;
		return locate(address, size);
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
	struct Free {
		void operator()(std::byte *bytes) const noexcept { std::free(bytes); }
	};
	struct Region {
		std::uint64_t base;
		std::size_t size;
		bool executable;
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
};

} // namespace uml::testing
