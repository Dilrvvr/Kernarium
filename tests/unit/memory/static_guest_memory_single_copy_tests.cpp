// SPDX-License-Identifier: GPL-2.0-or-later
/* A guest's aligned access is one host access: another vCPU that runs at the
 * same time sees the old value or the new one, never bytes of both. The copy
 * rule is checked over every alignment and length, and against a second thread
 * through the engine's fetch, read and write and through a kernel's write to
 * user memory. Each row is bounded by count and by time. */
#include "memory/guest_copy.hpp"
#include "memory/static_guest_memory.hpp"
#include "require.hpp"
#include "scratch_backing.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <string_view>
#include <sys/mman.h>
#include <thread>

namespace {

using uml::memory::StaticGuestMemory;
using uml::testing::require;
using uml::testing::ScratchBacking;

/* Every byte of the two words differs, so a mix of them is neither. */
constexpr std::uint32_t first_word = 0xd503'201fU; /* NOP */
constexpr std::uint32_t second_word = 0x1400'0004U; /* B .+16 */

/* A naturally aligned 2, 4 or 8 bytes inside a run lie in one piece, the run
 * that is one access included. */
void test_every_aligned_element_of_a_run_is_in_one_piece() {
    for (std::size_t at = 0; at < 48; ++at) {
        for (std::size_t length = 1; length <= 64; ++length) {
            std::array<std::size_t, 128> piece{};
            std::uintptr_t next = at;
            std::size_t left = length;
            for (std::size_t index = 1; left != 0; ++index) {
                const auto unit = uml::memory::detail::guest_unit(next, left);
                require(unit != 0 && unit <= left);
                for (std::size_t byte = 0; byte < unit; ++byte)
                    piece[next + byte] = index;
                next += unit;
                left -= unit;
            }
            for (const std::size_t size : {2U, 4U, 8U})
                for (std::size_t start = at + size - 1 - (at + size - 1) % size;
                    start + size <= at + length; start += size)
                    require(piece[start] == piece[start + size - 1]);
        }
    }
}

/* The copies move the bytes memcpy would, and no others. */
void test_the_copies_move_exactly_the_run() {
    alignas(16) std::array<std::byte, 128> guest{};
    std::array<std::byte, 128> host{};
    std::array<std::byte, 128> expected{};
    for (std::size_t at = 0; at < 32; ++at) {
        for (std::size_t length = 0; length <= 64; ++length) {
            for (std::size_t index = 0; index < guest.size(); ++index)
                guest[index] = static_cast<std::byte>(index + 1);
            host.fill(std::byte{0xee});
            expected.fill(std::byte{0xee});
            std::memcpy(expected.data() + 3, guest.data() + at, length);
            uml::memory::load_from_guest(host.data() + 3, guest.data() + at, length);
            require(host == expected);
            for (std::size_t index = 0; index < host.size(); ++index)
                host[index] = static_cast<std::byte>(200 - index);
            expected = guest;
            std::memcpy(expected.data() + at, host.data() + 5, length);
            uml::memory::store_to_guest(guest.data() + at, host.data() + 5, length);
            require(guest == expected);
        }
    }
}

/* Runs `check` until a torn value, or until it has run `count` times and seen
 * both values, or for `limit`. Returns the torn values seen. */
template <typename Check> [[nodiscard]] std::uint64_t hunt(const char* what, Check check) {
    constexpr std::uint64_t count = 2'000'000;
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    std::uint64_t torn{}, seen_first{}, seen_second{}, runs{};
    while (torn == 0 && (runs < count || seen_first == 0 || seen_second == 0)) {
        for (unsigned turn = 0; turn < 1024; ++turn, ++runs) {
            const auto value = check();
            torn += value == 0;
            seen_first += value == 1;
            seen_second += value == 2;
        }
        if (std::chrono::steady_clock::now() >= limit)
            break;
    }
    std::printf("%s: %llu torn of %llu (%llu old, %llu new)\n", what,
        static_cast<unsigned long long>(torn), static_cast<unsigned long long>(runs),
        static_cast<unsigned long long>(seen_first), static_cast<unsigned long long>(seen_second));
    /* A run that saw one value only raced with nothing. */
    require(torn != 0 || (seen_first != 0 && seen_second != 0));
    return torn;
}

/* 1 and 2 for the two words, 0 for anything else. */
[[nodiscard]] unsigned which(std::uint32_t word) noexcept {
    return word == first_word ? 1U : word == second_word ? 2U : 0U;
}

/* Two patterns of which every byte differs, for runs of up to 16 bytes. */
using Run = std::array<std::byte, 16>;

[[nodiscard]] constexpr Run run_from(unsigned first) noexcept {
    Run run{};
    for (unsigned index = 0; index < run.size(); ++index)
        run[index] = static_cast<std::byte>(first + index);
    return run;
}

constexpr Run first_run = run_from(0x10);
constexpr Run second_run = run_from(0xa0);

/* 1 and 2 for the first `length` bytes of the two patterns, 0 otherwise. */
[[nodiscard]] unsigned which_run(const std::byte* got, std::size_t length) noexcept {
    return std::memcmp(got, first_run.data(), length) == 0 ? 1U
        : std::memcmp(got, second_run.data(), length) == 0 ? 2U
                                                           : 0U;
}

/* The other side of a race is one access of the test's own, as a vCPU's store
 * or load of 2, 4 or 16 bytes is. */
void store_once(std::byte* at, const Run& run, std::size_t length) noexcept {
    std::array<std::uint64_t, 2> value{};
    std::memcpy(value.data(), run.data(), length);
    if (length == 2)
        __asm__ volatile("strh %w1, [%0]" : : "r"(at), "r"(value[0]) : "memory");
    else if (length == 4)
        __asm__ volatile("str %w1, [%0]" : : "r"(at), "r"(value[0]) : "memory");
    else
        __asm__ volatile("stp %1, %2, [%0]" : : "r"(at), "r"(value[0]), "r"(value[1]) : "memory");
}

[[nodiscard]] Run load_once(const std::byte* at, std::size_t length) noexcept {
    std::array<std::uint64_t, 2> value{};
    if (length == 2)
        __asm__ volatile("ldrh %w0, [%1]" : "=r"(value[0]) : "r"(at) : "memory");
    else if (length == 4)
        __asm__ volatile("ldr %w0, [%1]" : "=r"(value[0]) : "r"(at) : "memory");
    else
        __asm__ volatile("ldp %0, %1, [%2]" : "=r"(value[0]), "=r"(value[1]) : "r"(at) : "memory");
    Run run{};
    std::memcpy(run.data(), value.data(), length);
    return run;
}

/* Hunts `check` while a second thread writes the two patterns in turn. */
template <typename Write, typename Check>
[[nodiscard]] std::uint64_t race(const char* what, Write write, Check check) {
    std::atomic<bool> done{false};
    std::thread writer{[&] {
        while (!done.load(std::memory_order_relaxed)) {
            write(second_run);
            write(first_run);
        }
    }};
    const auto torn = hunt(what, check);
    done = true;
    writer.join();
    return torn;
}

/* 16 bytes, and 2 and 4 bytes that cross 8 but not 16, in both directions;
 * then a kernel's write to user memory against the engine's fetch. `view` is
 * another mapping of the page at `base`. */
[[nodiscard]] std::uint64_t hunt_runs(
    StaticGuestMemory& memory, std::byte* view, unsigned long generation, unsigned long base) {
    std::uint64_t torn = 0;
    const struct {
        const char* read;
        const char* write;
        std::size_t offset;
        std::size_t length;
    } shapes[] = {
        {"read of 16 bytes", "write of 16 bytes", 32, 16},
        {"read of 2 unaligned bytes", "write of 2 unaligned bytes", 39, 2},
        {"read of 4 unaligned bytes", "write of 4 unaligned bytes", 38, 4},
    };
    for (const auto& shape : shapes) {
        std::byte* const at = view + shape.offset;
        store_once(at, first_run, shape.length);
        torn += race(
            shape.read, [&](const Run& run) { store_once(at, run, shape.length); },
            [&] {
                Run got{};
                require(memory.read(base + shape.offset, std::span{got}.first(shape.length)));
                return which_run(got.data(), shape.length);
            });
        torn += race(
            shape.write,
            [&](const Run& run) {
                require(memory.write(base + shape.offset, std::span{run}.first(shape.length)));
            },
            [&] { return which_run(load_once(at, shape.length).data(), shape.length); });
    }
    const struct {
        const char* what;
        std::size_t offset;
        std::size_t length;
    } kernel_writes[] = {
        {"kernel write of one word", 8, 4},
        {"kernel write of three words", 0, 12},
    };
    for (const auto& shape : kernel_writes) {
        const auto write = [&](const Run& run) {
            require(darwin_uml_static_vm_copy_kernel_write(
                        base + shape.offset, run.data(), shape.length) == 0);
        };
        require(darwin_uml_static_vm_activate(generation) == 0);
        write(first_run);
        torn += race(
            shape.what,
            [&](const Run& run) {
                require(darwin_uml_static_vm_activate(generation) == 0);
                write(run);
            },
            [&] {
                Run got{};
                require(memory.fetch(base + shape.offset, std::span{got}.first(shape.length)));
                /* Each word is whole; different words may differ in age. */
                unsigned age = 0;
                for (std::size_t word = 0; word < shape.length; word += 4) {
                    const bool old = std::memcmp(&got[word], &first_run[word], 4) == 0;
                    if (!old && std::memcmp(&got[word], &second_run[word], 4) != 0)
                        return 0U;
                    age |= old ? 1U : 2U;
                }
                return age;
            });
    }
    return torn;
}

void test_a_second_thread_never_sees_a_torn_word() {
    constexpr unsigned long generation = 611;
    constexpr unsigned long base = 0x1000'0000;
    constexpr unsigned long page = DARWIN_UML_GUEST_PAGE_SIZE;
    ScratchBacking backing{"uml-single-copy-XXXXXX", 4 * page};
    require(darwin_uml_static_vm_map_generation(generation, reinterpret_cast<void*>(base),
                backing.descriptor(), 0, page, PROT_READ | PROT_WRITE | PROT_EXEC, 3, 1) == 0);
    require(darwin_uml_static_vm_activate(generation) == 0);
    auto* const view = static_cast<std::uint32_t*>(
        mmap(nullptr, page, PROT_READ | PROT_WRITE, MAP_SHARED, backing.descriptor(), 0));
    require(view != MAP_FAILED);
    for (unsigned index = 0; index < 16; ++index)
        view[index] = first_word;
    /* The word at guest offset 8 is the one that changes. */
    auto* const word = view + 2;

    StaticGuestMemory memory;
    memory.set_generation(generation);
    std::uint64_t torn = 0;
    {
        std::atomic<bool> done{false};
        std::thread writer{[&] {
            while (!done.load(std::memory_order_relaxed)) {
                __atomic_store_n(word, second_word, __ATOMIC_RELAXED);
                __atomic_store_n(word, first_word, __ATOMIC_RELAXED);
            }
        }};
        /* Runs of one word, three words and two words around it; the
		 * last one starts inside the previous 8 bytes. */
        const struct {
            const char* what;
            unsigned long offset;
            std::size_t length;
            std::size_t index;
        } shapes[] = {
            {"fetch of one word", 8, 4, 0},
            {"fetch of three words", 0, 12, 2},
            {"fetch of two words", 4, 8, 1},
            {"fetch of sixteen words", 0, 64, 2},
        };
        for (const auto& shape : shapes)
            torn += hunt(shape.what, [&] {
                std::array<std::uint32_t, 16> words{};
                require(memory.fetch(base + shape.offset,
                    std::as_writable_bytes(std::span{words}).first(shape.length)));
                return which(words[shape.index]);
            });
        torn += hunt("read of one word", [&] {
            std::uint32_t value{};
            require(memory.read(base + 8, std::as_writable_bytes(std::span{&value, 1})));
            return which(value);
        });
        torn += hunt("read of a halfword", [&] {
            std::uint16_t value{};
            require(memory.read(base + 8, std::as_writable_bytes(std::span{&value, 1})));
            return value == (first_word & 0xffffU) ? 1U
                : value == (second_word & 0xffffU) ? 2U
                                                   : 0U;
        });
        done = true;
        writer.join();
    }
    /* The other side: the guest's store against a single load. */
    {
        std::atomic<bool> done{false};
        std::thread writer{[&] {
            while (!done.load(std::memory_order_relaxed))
                for (const auto value : {second_word, first_word})
                    require(memory.write(base + 8, std::as_bytes(std::span{&value, 1})));
        }};
        torn += hunt(
            "write of one word", [&] { return which(__atomic_load_n(word, __ATOMIC_RELAXED)); });
        done = true;
        writer.join();
    }
    torn += hunt_runs(memory, reinterpret_cast<std::byte*>(view), generation, base);
    require(torn == 0);
    require(munmap(view, page) == 0);
    require(darwin_uml_static_vm_destroy(generation) == 0);
}

} // namespace

int main() {
    test_every_aligned_element_of_a_run_is_in_one_piece();
    test_the_copies_move_exactly_the_run();
    test_a_second_thread_never_sees_a_torn_word();
    return 0;
}
