// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>

/*
 * Copies between a buffer of the host's and guest memory that other vCPUs use
 * at the same time. memcpy may move a short run a byte at a time, and another
 * thread then sees a word half old and half new, which the architecture does
 * not allow of an aligned access, an instruction fetch included. Here every
 * naturally aligned 2, 4 or 8 bytes of the guest's is moved by one host load
 * or store, and every 16-aligned 16 bytes by one pair, which FEAT_LSE2 keeps
 * single-copy atomic. A whole run of 2, 4 or 8 bytes inside one 16-byte block
 * is one load or store even when it is not aligned, as FEAT_LSE2 keeps the
 * guest's own unaligned access.
 */
namespace uml::memory {
namespace detail {

/* The next piece of a run of `length` bytes at the guest's `at`. */
[[nodiscard]] inline std::size_t guest_unit(std::uintptr_t at, std::size_t length) noexcept {
    if (length <= 8U && (length & (length - 1U)) == 0U && (at & 15U) + length <= 16U)
        return length;
    std::size_t unit = 16U;
    while (unit > length || (at & (unit - 1U)) != 0U)
        unit >>= 1U;
    return unit;
}

/* One load and one store of `Value`'s width. An unaligned one is spelled out,
 * so that no build turns it into a call of memcpy. */
template <typename Value> [[nodiscard]] inline Value load_one(const std::byte* guest) noexcept {
    if constexpr (sizeof(Value) > 1U) {
        if ((reinterpret_cast<std::uintptr_t>(guest) & (sizeof(Value) - 1U)) != 0U) {
            Value value;
            if constexpr (sizeof(Value) == 2U)
                __asm__ volatile("ldrh %w0, [%1]" : "=r"(value) : "r"(guest) : "memory");
            else if constexpr (sizeof(Value) == 4U)
                __asm__ volatile("ldr %w0, [%1]" : "=r"(value) : "r"(guest) : "memory");
            else
                __asm__ volatile("ldr %0, [%1]" : "=r"(value) : "r"(guest) : "memory");
            return value;
        }
    }
    return __atomic_load_n(reinterpret_cast<const Value*>(guest), __ATOMIC_RELAXED);
}

template <typename Value> inline void store_one(std::byte* guest, Value value) noexcept {
    if constexpr (sizeof(Value) > 1U) {
        if ((reinterpret_cast<std::uintptr_t>(guest) & (sizeof(Value) - 1U)) != 0U) {
            if constexpr (sizeof(Value) == 2U)
                __asm__ volatile("strh %w1, [%0]" : : "r"(guest), "r"(value) : "memory");
            else if constexpr (sizeof(Value) == 4U)
                __asm__ volatile("str %w1, [%0]" : : "r"(guest), "r"(value) : "memory");
            else
                __asm__ volatile("str %1, [%0]" : : "r"(guest), "r"(value) : "memory");
            return;
        }
    }
    __atomic_store_n(reinterpret_cast<Value*>(guest), value, __ATOMIC_RELAXED);
}

template <typename Value> inline void load_into(std::byte* out, const std::byte* guest) noexcept {
    const Value value = load_one<Value>(guest);
    __builtin_memcpy(out, &value, sizeof value);
}

template <typename Value> inline void store_from(std::byte* guest, const std::byte* in) noexcept {
    Value value;
    __builtin_memcpy(&value, in, sizeof value);
    store_one(guest, value);
}

} // namespace detail

inline void load_from_guest(
    void* destination, const std::byte* guest, std::size_t length) noexcept {
    auto* out = static_cast<std::byte*>(destination);
    while (length != 0) {
        const auto unit = detail::guest_unit(reinterpret_cast<std::uintptr_t>(guest), length);
        switch (unit) {
        case 1:
            detail::load_into<std::uint8_t>(out, guest);
            break;
        case 2:
            detail::load_into<std::uint16_t>(out, guest);
            break;
        case 4:
            detail::load_into<std::uint32_t>(out, guest);
            break;
        case 8:
            detail::load_into<std::uint64_t>(out, guest);
            break;
        default: {
            std::uint64_t first;
            std::uint64_t second;
            __asm__ volatile("ldp %0, %1, [%2]"
                : "=r"(first), "=r"(second)
                : "r"(guest)
                : "memory");
            __builtin_memcpy(out, &first, sizeof first);
            __builtin_memcpy(out + 8, &second, sizeof second);
            break;
        }
        }
        out += unit;
        guest += unit;
        length -= unit;
    }
}

inline void store_to_guest(std::byte* guest, const void* source, std::size_t length) noexcept {
    const auto* in = static_cast<const std::byte*>(source);
    while (length != 0) {
        const auto unit = detail::guest_unit(reinterpret_cast<std::uintptr_t>(guest), length);
        switch (unit) {
        case 1:
            detail::store_from<std::uint8_t>(guest, in);
            break;
        case 2:
            detail::store_from<std::uint16_t>(guest, in);
            break;
        case 4:
            detail::store_from<std::uint32_t>(guest, in);
            break;
        case 8:
            detail::store_from<std::uint64_t>(guest, in);
            break;
        default: {
            std::uint64_t first;
            std::uint64_t second;
            __builtin_memcpy(&first, in, sizeof first);
            __builtin_memcpy(&second, in + 8, sizeof second);
            __asm__ volatile("stp %1, %2, [%0]" : : "r"(guest), "r"(first), "r"(second) : "memory");
            break;
        }
        }
        in += unit;
        guest += unit;
        length -= unit;
    }
}

} // namespace uml::memory
