// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/* A guest address space of flat, page-aligned regions, for the x86-64 JIT
 * tests that need a program and a stack and nothing else: a region is
 * readable and writable through the engine's software TLB, and the ones
 * marked executable hold the code the engine fetches. */
#include "memory/guest_address_space.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <span>
#include <vector>

namespace uml::testing {

class FlatMemory : public ::uml::memory::GuestAddressSpace {
public:
	static constexpr std::size_t page_size = 4096;

	/* A region of `size` bytes (a multiple of the page) at `base`. No two
	 * regions lie next to each other in host memory, so an access that
	 * leaves a region by the host addresses of its first page shows. */
	std::byte *add_region(std::uint64_t base, std::size_t size,
		bool executable)
	{
		auto bytes = allocate(size);
		auto *host = bytes.get();
		regions_.push_back({base, size, executable, std::move(bytes)});
		return host;
	}

	/* Other host memory, zeroed, for the region at `base`. The old memory
	 * stays, so a translation that still uses it reads what it held. */
	std::byte *replace_region(std::uint64_t base)
	{
		for (auto &region : regions_)
			if (region.base == base) {
				auto bytes = allocate(region.size);
				auto *host = bytes.get();
				replaced_.push_back(std::move(region.bytes));
				region.bytes = std::move(bytes);
				return host;
			}
		return nullptr;
	}

	[[nodiscard]] bool read(std::uint64_t address,
		std::span<std::byte> destination) override
	{
		if (!held(address, destination.size()))
			return false;
		for (std::size_t done = 0; done < destination.size();) {
			const auto piece = span(address + done,
				destination.size() - done);
			std::memcpy(destination.data() + done, piece.data(),
				piece.size());
			done += piece.size();
		}
		return true;
	}

	[[nodiscard]] bool write(std::uint64_t address,
		std::span<const std::byte> source) override
	{
		if (!held(address, source.size()) || is_executable(address) ||
			(!source.empty() &&
				is_executable(address + source.size() - 1)))
			return false;
		for (std::size_t done = 0; done < source.size();) {
			const auto piece =
				span(address + done, source.size() - done);
			std::memcpy(piece.data(), source.data() + done,
				piece.size());
			done += piece.size();
		}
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

	[[nodiscard]] static std::unique_ptr<std::byte, Free> allocate(
		std::size_t size)
	{
		auto *bytes = static_cast<std::byte *>(
			std::aligned_alloc(page_size, size + page_size));
		std::memset(bytes, 0, size + page_size);
		return std::unique_ptr<std::byte, Free>{bytes};
	}

	/* The host memory of up to `size` bytes at `address`, to the end of its
	 * region; empty when no region holds `address`. */
	[[nodiscard]] std::span<std::byte> span(std::uint64_t address,
		std::size_t size) noexcept
	{
		for (auto &region : regions_)
			if (address >= region.base &&
				address - region.base < region.size)
				return {region.bytes.get() + (address - region.base),
					std::min<std::size_t>(size,
						region.size - (address - region.base))};
		return {};
	}

	/* Whether regions hold every byte: one access may run from a region
	 * into the next. */
	[[nodiscard]] bool held(std::uint64_t address, std::size_t size) noexcept
	{
		for (std::size_t done = 0; done < size;) {
			const auto piece = span(address + done, size - done);
			if (piece.empty())
				return false;
			done += piece.size();
		}
		return true;
	}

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
	std::vector<std::unique_ptr<std::byte, Free>> replaced_;
};

} // namespace uml::testing
