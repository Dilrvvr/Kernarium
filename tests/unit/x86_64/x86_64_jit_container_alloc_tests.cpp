// SPDX-License-Identifier: GPL-2.0-or-later
/* The translator's container allocator: the alignment and size asked for,
 * whatever a thread has given back before, and blocks freed on another thread
 * than the one that allocated them, up to the thread's end. */
#include <FEXCore/Utils/AllocatorHooks.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

namespace {

namespace allocator = FEXCore::Allocator;

int failures;
int cases;

void expect(bool condition, std::size_t alignment, std::size_t size,
	const char *what)
{
	++cases;
	if (condition)
		return;
	std::printf("FAIL alignment %zu size %zu: %s\n", alignment, size, what);
	++failures;
}

struct Block {
	std::uint8_t *bytes;
	std::size_t alignment;
	std::size_t size;
	std::uint8_t value;
};

/* Every size either side of a size class, and over-aligned requests. */
std::vector<Block> allocate()
{
	std::vector<Block> blocks;
	std::uint8_t value = 1;
	for (const std::size_t alignment : {8UL, 16UL, 64UL, 4096UL}) {
		for (std::size_t power = 1; power <= 8192; power *= 2) {
			for (const std::size_t size :
				{power - 1, power, power + 1}) {
				if (size == 0)
					continue;
				for (unsigned copy = 0; copy < 3; ++copy) {
					auto *bytes = static_cast<std::uint8_t *>(
						allocator::container_alloc(alignment, size));
					expect(bytes != nullptr, alignment, size, "no memory");
					expect(reinterpret_cast<std::uintptr_t>(bytes) %
								alignment ==
							0,
						alignment, size, "alignment");
					std::memset(bytes, value, size);
					blocks.push_back({bytes, alignment, size, value});
					++value;
				}
			}
		}
	}
	return blocks;
}

/* No block was handed out twice over another, and no one too small. */
void check_and_free(const std::vector<Block> &blocks)
{
	for (const auto &block : blocks) {
		expect(std::all_of(block.bytes, block.bytes + block.size,
			       [&](std::uint8_t byte) { return byte == block.value; }),
			block.alignment, block.size, "contents");
	}
	for (const auto &block : blocks)
		allocator::container_free(block.bytes, block.alignment, block.size);
}

} // namespace

int main()
{
	for (int round = 0; round < 3; ++round) {
		check_and_free(allocate());
		/* Freed on a thread that keeps some and then ends. */
		auto blocks = allocate();
		std::thread{[&] { check_and_free(blocks); }}.join();
		/* Allocated on a thread that has ended, freed here. */
		std::thread{[&] { blocks = allocate(); }}.join();
		check_and_free(blocks);
	}
	std::printf("container allocator checks: %d, failed: %d\n", cases,
		failures);
	return failures != 0 ? 1 : 0;
}
