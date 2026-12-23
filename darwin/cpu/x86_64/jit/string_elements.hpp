// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/* The host accesses that move the elements of REP MOVS and REP STOS.
 *
 * Another vCPU sees a naturally aligned element whole, as on x86: it is
 * loaded and stored by an access that is single-copy atomic over it, which is
 * one of the element's own size, an LD1 in lanes of that size, or a vector
 * stored to a 16-byte boundary. memmove, whose tail may go byte by byte, and a
 * vector at any other address promise nothing of the kind, and the compiler is
 * free to choose either, so the instructions are written out. */

#include <algorithm>
#include <arm_neon.h>
#include <cstddef>
#include <cstdint>

namespace uml::cpu::x86_64::jit {

/* Calls `function` with a zero of the unsigned type that holds a string
 * element of `size` bytes. */
template <typename Function> void with_element_type(std::size_t size, const Function& function) {
    switch (size) {
    case 1:
        function(std::uint8_t{});
        break;
    case 2:
        function(std::uint16_t{});
        break;
    case 4:
        function(std::uint32_t{});
        break;
    default:
        function(std::uint64_t{});
        break;
    }
}

template <typename Element>
[[gnu::always_inline]] inline Element load_element(const std::byte* source) noexcept {
    Element element;
    if constexpr (sizeof(Element) == 1)
        element = static_cast<Element>(*source);
    else if constexpr (sizeof(Element) == 2)
        asm volatile("ldrh %w0, [%1]" : "=r"(element) : "r"(source) : "memory");
    else if constexpr (sizeof(Element) == 4)
        asm volatile("ldr %w0, [%1]" : "=r"(element) : "r"(source) : "memory");
    else
        asm volatile("ldr %x0, [%1]" : "=r"(element) : "r"(source) : "memory");
    return element;
}

template <typename Element>
[[gnu::always_inline]] inline void store_element(std::byte* destination, Element element) noexcept {
    if constexpr (sizeof(Element) == 1)
        *destination = static_cast<std::byte>(element);
    else if constexpr (sizeof(Element) == 2)
        asm volatile("strh %w0, [%1]" : : "r"(element), "r"(destination) : "memory");
    else if constexpr (sizeof(Element) == 4)
        asm volatile("str %w0, [%1]" : : "r"(element), "r"(destination) : "memory");
    else
        asm volatile("str %x0, [%1]" : : "r"(element), "r"(destination) : "memory");
}

/* One element of `size` bytes, loaded by one access and stored by one. */
inline void move_element(
    std::byte* destination, const std::byte* source, std::size_t size) noexcept {
    with_element_type(
        size, [&](auto type) { store_element(destination, load_element<decltype(type)>(source)); });
}

/* The bytes of the elements from `address` up to a 16-byte boundary, at most
 * `bytes`; none where the elements are not naturally aligned: they reach no
 * boundary that way, and are owed nothing. */
template <typename Element>
[[nodiscard]] std::size_t bytes_to_boundary(const std::byte* address, std::size_t bytes) noexcept {
    const auto value = reinterpret_cast<std::uintptr_t>(address);
    if (value % sizeof(Element) != 0)
        return 0;
    return std::min<std::size_t>((0 - value) % 16, bytes);
}

/* 64 and 16 bytes, loaded in lanes of the element's size, which any address
 * of an element allows. */
#define UML_STRING_COPY_64(lanes) \
    asm volatile("ld1 {v0." lanes ", v1." lanes ", v2." lanes ", v3." lanes "}, [%1]\n\t" \
                 "stp q0, q1, [%0]\n\t" \
                 "stp q2, q3, [%0, #32]" \
        : \
        : "r"(destination), "r"(source) \
        : "v0", "v1", "v2", "v3", "memory")
#define UML_STRING_COPY_16(lanes) \
    asm volatile("ld1 {v0." lanes "}, [%1]\n\t" \
                 "str q0, [%0]" \
        : \
        : "r"(destination), "r"(source) \
        : "v0", "memory")

template <typename Element>
[[gnu::always_inline]] inline void copy_64(
    std::byte* destination, const std::byte* source) noexcept {
    if constexpr (sizeof(Element) == 1)
        UML_STRING_COPY_64("16b");
    else if constexpr (sizeof(Element) == 2)
        UML_STRING_COPY_64("8h");
    else if constexpr (sizeof(Element) == 4)
        UML_STRING_COPY_64("4s");
    else
        UML_STRING_COPY_64("2d");
}

template <typename Element>
[[gnu::always_inline]] inline void copy_16(
    std::byte* destination, const std::byte* source) noexcept {
    if constexpr (sizeof(Element) == 1)
        UML_STRING_COPY_16("16b");
    else if constexpr (sizeof(Element) == 2)
        UML_STRING_COPY_16("8h");
    else if constexpr (sizeof(Element) == 4)
        UML_STRING_COPY_16("4s");
    else
        UML_STRING_COPY_16("2d");
}

#undef UML_STRING_COPY_64
#undef UML_STRING_COPY_16

/* `count` copies of the low bytes of `value` from `destination` up: single
 * elements to a 16-byte boundary, vectors, then single elements. */
template <typename Element>
void fill_elements(std::byte* destination, std::uint64_t value, std::uint64_t count) noexcept {
    const auto element = static_cast<Element>(value);
    uint8x16_t vector;
    if constexpr (sizeof(Element) == 1)
        vector = vdupq_n_u8(element);
    else if constexpr (sizeof(Element) == 2)
        vector = vreinterpretq_u8_u16(vdupq_n_u16(element));
    else if constexpr (sizeof(Element) == 4)
        vector = vreinterpretq_u8_u32(vdupq_n_u32(element));
    else
        vector = vreinterpretq_u8_u64(vdupq_n_u64(element));

    const std::size_t bytes = count * sizeof(element);
    std::size_t at = 0;
    for (const auto head = bytes_to_boundary<Element>(destination, bytes); at < head;
        at += sizeof(element))
        store_element(destination + at, element);
    for (; bytes - at >= 64; at += 64)
        asm volatile("stp %q0, %q0, [%1]\n\t"
                     "stp %q0, %q0, [%1, #32]"
            :
            : "w"(vector), "r"(destination + at)
            : "memory");
    for (; bytes - at >= 16; at += 16)
        asm volatile("str %q0, [%1]" : : "w"(vector), "r"(destination + at) : "memory");
    for (; at < bytes; at += sizeof(element))
        store_element(destination + at, element);
}

/* A copy that does not repeat: the destination does not lead its source in the
 * direction of travel, so a block loaded whole and then stored is exact. */
template <typename Element>
void copy_apart(
    std::byte* destination, const std::byte* source, std::size_t bytes, bool backward) noexcept {
    const auto single = [&](std::size_t at) {
        store_element(destination + at, load_element<Element>(source + at));
    };
    if (!backward) {
        std::size_t at = 0;
        for (const auto head = bytes_to_boundary<Element>(destination, bytes); at < head;
            at += sizeof(Element))
            single(at);
        for (; bytes - at >= 64; at += 64)
            copy_64<Element>(destination + at, source + at);
        for (; bytes - at >= 16; at += 16)
            copy_16<Element>(destination + at, source + at);
        for (; at < bytes; at += sizeof(Element))
            single(at);
        return;
    }
    /* From the top down, the boundary below the destination's end first. */
    const auto end = reinterpret_cast<std::uintptr_t>(destination) + bytes;
    std::size_t above = end % sizeof(Element) == 0 ? std::min<std::size_t>(end % 16, bytes) : 0;
    std::size_t left = bytes;
    for (; above != 0; above -= sizeof(Element)) {
        left -= sizeof(Element);
        single(left);
    }
    while (left >= 64) {
        left -= 64;
        copy_64<Element>(destination + left, source + left);
    }
    while (left >= 16) {
        left -= 16;
        copy_16<Element>(destination + left, source + left);
    }
    while (left != 0) {
        left -= sizeof(Element);
        single(left);
    }
}

/* A copy whose destination overlaps its source in the direction of travel:
 * each element is loaded and then stored, in the string's order, which a
 * destination nearer than an element's size shows. */
template <typename Element>
[[gnu::noinline]] void copy_repeating(
    std::byte* destination, const std::byte* source, std::uint64_t count, bool backward) noexcept {
    const auto move = [&](std::uint64_t index) {
        const auto at = index * sizeof(Element);
        store_element(destination + at, load_element<Element>(source + at));
    };
    if (!backward) {
        for (std::uint64_t index = 0; index < count; ++index)
            move(index);
    } else {
        for (std::uint64_t index = count; index-- > 0;)
            move(index);
    }
}

} // namespace uml::cpu::x86_64::jit
