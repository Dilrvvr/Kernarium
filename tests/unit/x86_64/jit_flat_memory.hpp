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

	/* Set, a refused read, write, validation or host pointer is recorded at
	 * its address, and validation refuses what a read or write would, as the
	 * guest's memory does. */
	bool records_faults{};

	/* A region of `size` bytes (a multiple of the page) at `base`. An
	 * executable one refuses stores unless `writable`. No two regions lie
	 * next to each other in host memory, so an access that leaves a region
	 * by the host addresses of its first page shows. */
	std::byte *add_region(std::uint64_t base, std::size_t size,
		bool executable, bool writable = false)
	{
		auto bytes = allocate(size);
		auto *host = bytes.get();
		regions_.push_back({base, size, executable, writable || !executable,
			std::move(bytes)});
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
		if (!held(address, destination.size()))
			return refuse(address, ::uml::memory::MemoryAccess::read);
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
		if (!held(address, source.size()) ||
			!writable_ends(address, source.size()))
			return refuse(address, ::uml::memory::MemoryAccess::write);
		for (std::size_t done = 0; done < source.size();) {
			const auto piece =
				span(address + done, source.size() - done);
			std::memcpy(piece.data(), source.data() + done,
				piece.size());
			done += piece.size();
		}
		return true;
	}

	[[nodiscard]] bool validate_access(std::uint64_t address,
		std::size_t size, ::uml::memory::MemoryAccess access) override
	{
		if (!records_faults ||
			(held(address, size) &&
				(access != ::uml::memory::MemoryAccess::write ||
					writable_ends(address, size))))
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

	/* Whether the first and the last byte of the access allow a store. */
	[[nodiscard]] bool writable_ends(std::uint64_t address,
		std::size_t size) const noexcept
	{
		return is_writable(address) &&
			(size == 0 || is_writable(address + size - 1));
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
	::uml::memory::MemoryFault fault_{};
	bool refused_{};
};

} // namespace uml::testing
