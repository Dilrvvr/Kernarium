// SPDX-License-Identifier: GPL-2.0-or-later
// Checks um/crc32.h against bit-by-bit references, on buffers that begin and
// end against inaccessible pages, so a read outside them faults.
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <sys/mman.h>
#include <unistd.h>

#include <linux/unaligned.h>

#include "crc32.h"

namespace {

u32 reflected(u32 polynomial, u32 crc, const u8* p, size_t length) {
    for (; length; --length) {
        crc ^= *p++;
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1) ? polynomial : 0);
    }
    return crc;
}

u32 reference_le(u32 crc, const u8* p, size_t length) {
    return reflected(0xedb88320u, crc, p, length);
}

u32 reference_c(u32 crc, const u8* p, size_t length) {
    return reflected(0x82f63b78u, crc, p, length);
}

u32 reference_be(u32 crc, const u8* p, size_t length) {
    for (; length; --length) {
        crc ^= static_cast<u32>(*p++) << 24;
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc << 1) ^ ((crc >> 31) ? 0x04c11db7u : 0);
    }
    return crc;
}

struct Variant {
    const char* name;
    u32 (*routine)(u32, const u8*, size_t);
    u32 (*reference)(u32, const u8*, size_t);
};

constexpr Variant variants[] = {
    {"crc32_le", crc32_le_arch, reference_le},
    {"crc32_be", crc32_be_arch, reference_be},
    {"crc32c", crc32c_arch, reference_c},
};

int failures;

void compare(const u8* p, size_t length) {
    for (const Variant& variant : variants) {
        for (u32 seed : {0u, 0xffffffffu, 0x12345678u}) {
            const u32 got = variant.routine(seed, p, length);
            const u32 want = variant.reference(seed, p, length);

            if (got != want && ++failures <= 10)
                std::printf("%s length %zu at %p seed %#x: %#x, not %#x\n", variant.name, length,
                    static_cast<const void*>(p), seed, got, want);
        }
    }
}

// The published check values of the three CRCs, for the references.
bool references_are_right() {
    const u8* digits = reinterpret_cast<const u8*>("123456789");

    return ~reference_le(~0u, digits, 9) == 0xcbf43926u &&
        ~reference_c(~0u, digits, 9) == 0xe3069283u && reference_be(~0u, digits, 9) == 0x0376e6e7u;
}

} // namespace

int main() {
    const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    u8* mapping = static_cast<u8*>(
        mmap(nullptr, 3 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0));

    if (mapping == MAP_FAILED || mprotect(mapping, page, PROT_NONE) ||
        mprotect(mapping + 2 * page, page, PROT_NONE)) {
        std::perror("mapping");
        return 2;
    }
    u8* begin = mapping + page;
    u8* end = begin + page;
    u32 state = 1;
    for (u8* byte = begin; byte < end; ++byte) {
        state = state * 1103515245u + 12345u;
        *byte = static_cast<u8>(state >> 16);
    }
    if (!references_are_right()) {
        std::puts("the reference CRCs are wrong");
        return 2;
    }

    // Every offset from the start, for short lengths and a block.
    for (size_t offset = 0; offset < 8; ++offset) {
        for (size_t length = 0; length <= 16; ++length)
            compare(begin + offset, length);
        compare(begin + offset, 4096);
    }
    // Ending at the inaccessible page, which starts them at every offset.
    for (size_t length = 0; length <= 16; ++length)
        compare(end - length, length);
    for (size_t length = 4096; length < 4104; ++length)
        compare(end - length, length);

    if (crc32_optimizations_arch() !=
        (CRC32_LE_OPTIMIZATION | CRC32_BE_OPTIMIZATION | CRC32C_OPTIMIZATION)) {
        std::puts("crc32_optimizations_arch() does not report all three");
        ++failures;
    }
    if (failures)
        std::printf("%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
