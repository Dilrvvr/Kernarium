// SPDX-License-Identifier: GPL-2.0-or-later
/* REP STOS and REP MOVS: the elements and registers that x86's
 * one-element-at-a-time definition leaves, over every element size, both
 * directions, unaligned starts, overlapping copies and compatibility mode's
 * wrap at 4 GiB, in long mode, under its address-size prefix and in
 * compatibility mode; a fault between two elements, which needs pages a native
 * test cannot take away; a fill or a copy over code that was translated; and
 * what a second thread sees of an element while strings move it. The JIT runs
 * them in the host, except under the prefix, where it translates the loop. */
#include "cpu/execution_types.hpp"
#include "cpu/x86_64/cpu_state.hpp"
#include "cpu/x86_64/jit/fex_engine.hpp"
#include "platform/apple/host_features.hpp"

#include "jit_flat_memory.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace x86_64 = uml::cpu::x86_64;
using Register = x86_64::Register;
using uml::cpu::ExitReason;
using uml::memory::MemoryAccess;

constexpr std::uint64_t code_base = 0x20000;
constexpr std::uint64_t function_base = 0x11000;
constexpr std::uint64_t stack_base = 0x30000;
constexpr std::uint64_t data_base = 0x100000;
constexpr std::uint64_t source_base = 0x200000;
constexpr std::uint64_t page = 4096;
constexpr unsigned long generation = 1;
/* A fill's value: every byte of each element size differs. */
constexpr std::uint64_t pattern = 0x8877665544332211;

int failures;
int cases;

void expect(bool condition, const std::string& label, const char* what, std::uint64_t got = 0,
    std::uint64_t wanted = 0) {
    ++cases;
    if (condition)
        return;
    if (++failures <= 40)
        std::printf("FAIL %s: %s (got 0x%llx, wanted 0x%llx)\n", label.c_str(), what,
            static_cast<unsigned long long>(got), static_cast<unsigned long long>(wanted));
}

/* How a program addresses its strings. */
enum class Form { long64, long64_addr32, compat32 };

constexpr Form forms[] = {Form::long64, Form::long64_addr32, Form::compat32};

const char* name_of(Form form) {
    return form == Form::long64       ? "long mode"
        : form == Form::long64_addr32 ? "long mode, 32-bit addresses"
                                      : "compatibility mode";
}

x86_64::ExecutionMode mode_of(Form form) {
    return form == Form::compat32 ? x86_64::ExecutionMode::compat32 : x86_64::ExecutionMode::long64;
}

/* The system call that ends a program: INT 0x80, which, unlike SYSCALL,
 * leaves RCX to the string instruction. */
void end_program(std::vector<std::uint8_t>& program) {
    program.insert(program.end(), {0xcd, 0x80});
}

/* REP STOS or REP MOVS of `element` bytes, between STD and CLD downwards. */
void string_instruction(
    std::vector<std::uint8_t>& program, Form form, bool copy, unsigned element, bool backward) {
    if (backward)
        program.push_back(0xfd);
    if (form == Form::long64_addr32)
        program.push_back(0x67);
    if (element == 2)
        program.push_back(0x66);
    program.push_back(0xf3);
    if (element == 8)
        program.push_back(0x48);
    program.push_back(static_cast<std::uint8_t>((copy ? 0xa4 : 0xaa) + (element == 1 ? 0 : 1)));
    if (backward)
        program.push_back(0xfc);
}

struct Machine {
    uml::testing::FlatMemory memory;
    x86_64::jit::FexEngine engine{uml::platform::apple::probed_host_capabilities(), {}};
    uml::cpu::InterruptToken interrupt{};
    Form form;
    bool orders_stores{};

    Machine(Form program_form, const std::vector<std::uint8_t>& program, bool writable_code = false)
        : form{program_form} {
        /* As the guest's memory does, also for a refused host pointer. */
        memory.records_faults = true;
        auto* code = memory.add_region(code_base, page, true, writable_code);
        std::memcpy(code, program.data(), program.size());
        std::uint64_t seen_mapping = 0;
        std::uint64_t seen_code = 0;
        if (!engine.consumed_sequences(generation, mode_of(form), seen_mapping, seen_code))
            engine.apply_changes(
                generation, mode_of(form), {.mapping_sequence = 1, .code_sequence = 1}, false);
    }

    uml::cpu::ExecutionResult run(x86_64::CpuState& cpu) {
        cpu.execution_mode = mode_of(form);
        cpu.rip = code_base;
        uml::cpu::ExecutionResult result;
        do {
            result = engine
                         .run(cpu, memory,
                             {
                                 .generation = generation,
                                 .instruction_budget = 1U << 24U,
                                 .execution_context = nullptr,
                                 .interrupt = &interrupt,
                                 .orders_stores = orders_stores,
                                 .single_instruction = false,
                             })
                         .execution;
        } while (result.reason == ExitReason::instruction_budget);
        return result;
    }
};

/* The registers a string instruction takes. Under the address-size prefix in
 * long mode the upper halves start with ones, which it ignores and, having
 * moved an element, clears. */
x86_64::CpuState state_of(
    Form form, std::uint64_t destination, std::uint64_t source, std::uint64_t count) {
    const std::uint64_t upper = form == Form::long64_addr32 ? 0xaaaaaaaa'00000000 : 0;
    x86_64::CpuState cpu{};
    cpu.gpr(Register::rax) = form == Form::compat32 ? static_cast<std::uint32_t>(pattern) : pattern;
    cpu.gpr(Register::rdi) = upper | destination;
    cpu.gpr(Register::rsi) = upper | source;
    cpu.gpr(Register::rcx) = upper | count;
    cpu.gpr(Register::rsp) = stack_base + page;
    return cpu;
}

/* The instruction's definition: each element is loaded whole, then stored,
 * from RSI and RDI upwards or downwards. */
void elements(std::vector<std::byte>& bytes, bool copy, unsigned element, bool backward,
    std::uint64_t destination, std::uint64_t source, std::uint64_t count) {
    for (std::uint64_t index = 0; index < count; ++index) {
        const auto distance = backward ? -(index * element) : index * element;
        std::byte value[8];
        if (copy)
            std::memcpy(value, bytes.data() + (source + distance - data_base), element);
        else
            std::memcpy(value, &pattern, element);
        std::memcpy(bytes.data() + (destination + distance - data_base), value, element);
    }
}

void seed(std::byte* data, std::size_t size) {
    for (std::size_t index = 0; index < size; ++index)
        data[index] = static_cast<std::byte>(index * 131 + (index >> 8) + 7);
}

constexpr std::size_t data_size = 8 * page;

/* One program run over and over, each run from the same data, against the
 * definition. */
struct Strings {
    Machine machine;
    std::byte* data;
    bool copy;
    unsigned element;
    bool backward;
    std::vector<std::byte> initial;

    Strings(Form form, bool copies, unsigned element_size, bool downwards,
        const std::vector<std::uint8_t>& program)
        : machine{form, program}, data{machine.memory.add_region(data_base, data_size, false)},
          copy{copies}, element{element_size}, backward{downwards}, initial(data_size) {
        seed(initial.data(), initial.size());
    }

    /* Skips a run whose strings would leave the data. */
    void check(std::uint64_t destination, std::uint64_t source, std::uint64_t count,
        const std::string& what) {
        const std::uint64_t span = count == 0 ? 0 : (count - 1) * element;
        for (const auto start : {destination, copy ? source : destination}) {
            const auto low = backward ? start - span : start;
            if (low < data_base || low + span + element > data_base + data_size)
                return;
        }
        const std::string label = std::string{name_of(machine.form)} + ", " +
            (copy ? "rep movs" : "rep stos") + std::to_string(element) +
            (backward ? " downwards, " : ", ") + what;
        std::memcpy(data, initial.data(), data_size);
        auto cpu = state_of(machine.form, destination, source, count);
        const auto result = machine.run(cpu);
        expect(result.reason == ExitReason::system_call, label, "reason");

        auto wanted = initial;
        elements(wanted, copy, element, backward, destination, source, count);
        std::size_t differs = 0;
        while (differs < data_size && data[differs] == wanted[differs])
            ++differs;
        expect(differs == data_size, label, "memory differs at", data_base + differs);

        const std::uint64_t moved = backward ? -(count * element) : count * element;
        const std::uint64_t mask = machine.form == Form::long64 ? ~0ULL : 0xffffffffULL;
        /* A count of zero moves nothing, and the prefixed form's upper
         * halves are then the processor's choice. */
        const std::uint64_t seen = count == 0 ? mask : ~0ULL;
        expect((cpu.gpr(Register::rcx) & seen) == 0, label, "RCX", cpu.gpr(Register::rcx), 0);
        expect((cpu.gpr(Register::rdi) & seen) == ((destination + moved) & mask), label, "RDI",
            cpu.gpr(Register::rdi), (destination + moved) & mask);
        if (copy)
            expect((cpu.gpr(Register::rsi) & seen) == ((source + moved) & mask), label, "RSI",
                cpu.gpr(Register::rsi), (source + moved) & mask);
    }
};

std::vector<std::uint8_t> one_string(Form form, bool copy, unsigned element, bool backward) {
    std::vector<std::uint8_t> program;
    string_instruction(program, form, copy, element, backward);
    end_program(program);
    return program;
}

constexpr std::uint64_t counts[] = {
    0, 1, 2, 3, 5, 7, 8, 9, 15, 16, 17, 31, 33, 63, 64, 65, 255, 1027, 2500};

/* Starts below the last page boundary the string meets, and well past it. */
void fills() {
    for (const auto form : forms)
        for (const unsigned element : {1U, 2U, 4U, 8U}) {
            if (element == 8 && form == Form::compat32)
                continue;
            for (const bool backward : {false, true}) {
                Strings strings{
                    form, false, element, backward, one_string(form, false, element, backward)};
                for (const auto count : counts)
                    for (const std::uint64_t skew : {0U, 1U, element - 1})
                        for (const std::uint64_t at : {std::uint64_t{0x40}, page - 3 * element,
                                 page + 2 * element, 6 * page - 3 * element})
                            strings.check(data_base + at + skew, 0, count,
                                "count " + std::to_string(count) + " at " +
                                    std::to_string(at + skew));
            }
        }
}

/* The destination at distances around the element's size and around what one
 * instruction of the host moves, in the string's direction and against it. */
void copies() {
    for (const auto form : forms)
        for (const unsigned element : {1U, 2U, 4U, 8U}) {
            if (element == 8 && form == Form::compat32)
                continue;
            for (const bool backward : {false, true}) {
                Strings strings{
                    form, true, element, backward, one_string(form, true, element, backward)};
                const std::int64_t width = element;
                for (const std::int64_t distance :
                    {-2 * width - 1, -width, -width + 1, std::int64_t{-1}, std::int64_t{0},
                        std::int64_t{1}, width - 1, width, width + 1, 2 * width + 1,
                        /* Around what a compiler moves at a time. */
                        std::int64_t{15}, std::int64_t{17}, std::int64_t{31}, std::int64_t{33},
                        std::int64_t{63}, std::int64_t{64}, std::int64_t{65}, std::int64_t{-15},
                        std::int64_t{-17}, std::int64_t{-33}, std::int64_t{-63}, std::int64_t{-64},
                        std::int64_t{-65}, std::int64_t{0x1800}})
                    for (const auto count :
                        {std::uint64_t{1}, std::uint64_t{2}, std::uint64_t{3}, std::uint64_t{9},
                            std::uint64_t{64}, std::uint64_t{700}, std::uint64_t{1500}})
                        for (const std::uint64_t at : {std::uint64_t{0x201},
                                 std::uint64_t{0x200} + element, 2 * page - 3 * element}) {
                            const auto source = data_base + at + (backward ? 3 * page : 0);
                            strings.check(source + static_cast<std::uint64_t>(distance), source,
                                count,
                                "count " + std::to_string(count) + " distance " +
                                    std::to_string(distance) + " at " + std::to_string(at));
                        }
            }
        }
}

/* Every start within 16 bytes against every short count, and with the host's
 * ordering of stores asked for, which puts barriers around the string. */
void sweeps() {
    for (const bool ordered : {false, true})
        for (const unsigned element : {1U, 2U, 4U, 8U})
            for (const bool backward : {false, true}) {
                Strings fill{Form::long64, false, element, backward,
                    one_string(Form::long64, false, element, backward)};
                Strings copy{Form::long64, true, element, backward,
                    one_string(Form::long64, true, element, backward)};
                fill.machine.orders_stores = ordered;
                copy.machine.orders_stores = ordered;
                for (std::uint64_t count = 0; count <= (ordered ? 12U : 40U); ++count)
                    for (std::uint64_t start = 0; start < 16; ++start) {
                        const auto at = data_base + page + 0x400 + start;
                        const std::string what = "count " + std::to_string(count) + " start " +
                            std::to_string(start) + (ordered ? ", ordered" : "");
                        fill.check(at, 0, count, what);
                        for (const std::uint64_t other : {0U, 1U, 8U, element})
                            copy.check(at, data_base + 4 * page + 0x400 + other, count,
                                what + " from " + std::to_string(other));
                    }
            }
}

/* A fill whose element number `before` (from 0) is the first that the pages
 * refuse, because they are absent or read-only, above an ascending fill or
 * below a descending one. `skew` bytes short of the boundary, that element
 * straddles it and none of it is stored. */
void fill_fault(Form form, unsigned element, bool backward, bool read_only, std::uint64_t before,
    std::uint64_t skew, std::uint64_t after) {
    constexpr std::size_t writable = 2 * page;
    const std::string label = std::string{name_of(form)} + ", rep stos" + std::to_string(element) +
        (backward ? " downwards" : "") + " into " + (read_only ? "read-only" : "nothing") +
        " after " + std::to_string(before) + " elements, skew " + std::to_string(skew) + ", " +
        std::to_string(after) + " left";
    Machine machine{form, one_string(form, false, element, backward)};
    auto* data = machine.memory.add_region(data_base, writable, false);
    seed(data, writable);
    std::byte* refused = nullptr;
    const std::uint64_t refused_base = backward ? data_base - page : data_base + writable;
    if (read_only) {
        refused = machine.memory.add_region(refused_base, page, false);
        seed(refused, page);
        machine.memory.refuse_stores(refused_base);
    }
    const std::uint64_t end = data_base + writable;
    /* Ascending, `before` whole elements end at the boundary less the skew;
     * descending, the last of them starts at the boundary plus it. */
    const std::uint64_t start =
        backward ? data_base + skew + (before - 1) * element : end - skew - before * element;
    const std::uint64_t stopped = backward ? start - before * element : start + before * element;
    auto cpu = state_of(form, start, 0, before + after);
    const auto result = machine.run(cpu);

    expect(result.reason == ExitReason::memory_fault, label, "reason");
    expect(result.fault.access == MemoryAccess::write, label, "access",
        static_cast<std::uint64_t>(result.fault.access),
        static_cast<std::uint64_t>(MemoryAccess::write));
    /* A straddling element's address is the memory's own to report. */
    if (skew == 0)
        expect(
            result.fault.address == stopped, label, "fault address", result.fault.address, stopped);
    const std::uint64_t instruction = code_base + (backward ? 1 : 0);
    expect(cpu.rip == instruction, label, "RIP", cpu.rip, instruction);
    expect(((cpu.rflags & 0x400) != 0) == backward, label, "DF", cpu.rflags);
    /* Before its first element the instruction has written no register, and
     * the prefixed form's upper halves are as they were. */
    const std::uint64_t seen = before == 0 ? 0xffffffffULL : ~0ULL;
    const std::uint64_t mask = form == Form::long64 ? ~0ULL : 0xffffffffULL;
    expect((cpu.gpr(Register::rcx) & seen) == after, label, "RCX", cpu.gpr(Register::rcx), after);
    expect((cpu.gpr(Register::rdi) & seen) == (stopped & mask), label, "RDI",
        cpu.gpr(Register::rdi), stopped & mask);

    std::vector<std::byte> wanted(writable);
    seed(wanted.data(), writable);
    elements(wanted, false, element, backward, start, 0, before);
    std::size_t differs = 0;
    while (differs < writable && data[differs] == wanted[differs])
        ++differs;
    expect(differs == writable, label, "memory differs at", data_base + differs);
    if (refused != nullptr) {
        std::vector<std::byte> kept(page);
        seed(kept.data(), page);
        expect(std::memcmp(refused, kept.data(), page) == 0, label, "refused page kept");
    }
}

void fill_faults() {
    for (const auto form : forms)
        for (const unsigned element : {1U, 2U, 4U, 8U}) {
            if (element == 8 && form == Form::compat32)
                continue;
            for (const bool backward : {false, true})
                for (const bool read_only : {false, true})
                    /* At the first element, after a few, and after a whole
                     * page that the fill reached from the one before. */
                    for (const std::uint64_t before : {std::uint64_t{0}, std::uint64_t{1},
                             std::uint64_t{3}, std::uint64_t{page / element + 3}})
                        for (const std::uint64_t after : {1U, 5U}) {
                            fill_fault(form, element, backward, read_only, before, 0, after);
                            if (element > 1)
                                fill_fault(form, element, backward, read_only, before, 1, after);
                        }
        }
}

/* A copy whose element number `source_refused` is the first that the source's
 * pages refuse, and `target_refused` the first that the destination's do; a
 * negative one is never refused. x86 loads an element before it stores it.
 * The source's refused page is absent, the destination's absent or read-only,
 * and an operand `skew` bytes into its refused page has the element straddle. */
struct CopyFaults {
    static constexpr std::size_t size = 2 * page;
    Machine machine;
    std::byte* target;
    std::byte* source;
    std::byte* guards[2]{};
    unsigned element;
    bool backward;
    bool read_only;

    CopyFaults(Form form, unsigned element_size, bool downwards, bool protected_target)
        : machine{form, one_string(form, true, element_size, downwards)},
          target{machine.memory.add_region(data_base, size, false)},
          source{machine.memory.add_region(source_base, size, false)}, element{element_size},
          backward{downwards}, read_only{protected_target} {
        if (!read_only)
            return;
        std::size_t guard = 0;
        for (const auto base : {data_base - page, data_base + size}) {
            guards[guard++] = machine.memory.add_region(base, page, false);
            machine.memory.refuse_stores(base);
        }
    }

    /* The first element's address of the operand whose refused element is
     * number `refused`. */
    std::uint64_t start_of(std::uint64_t base, int refused, std::uint64_t skew) const {
        if (refused < 0)
            return backward ? base + size - 0x800 : base + 0x800;
        const std::uint64_t distance = static_cast<std::uint64_t>(refused) * element;
        return backward ? base - element + skew + distance : base + size - skew - distance;
    }

    std::uint64_t moved(std::uint64_t start, std::uint64_t count) const {
        return backward ? start - count * element : start + count * element;
    }

    void check(int source_refused, int target_refused, std::uint64_t source_skew,
        std::uint64_t target_skew, std::uint64_t after = 2) {
        const bool load =
            source_refused >= 0 && (target_refused < 0 || source_refused <= target_refused);
        const auto done = static_cast<std::uint64_t>(load ? source_refused : target_refused);
        const auto count = done + 1 + after;
        const auto from = start_of(source_base, source_refused, source_skew);
        const auto to = start_of(data_base, target_refused, target_skew);
        const std::string label = std::string{name_of(machine.form)} + ", rep movs" +
            std::to_string(element) + (backward ? " downwards" : "") +
            (read_only ? " into read-only" : " into nothing") + ", source refused at " +
            std::to_string(source_refused) + " skew " + std::to_string(source_skew) + ", count " +
            std::to_string(count) + ", destination at " + std::to_string(target_refused) +
            " skew " + std::to_string(target_skew);

        seed(target, size);
        for (std::size_t index = 0; index < size; ++index)
            source[index] = static_cast<std::byte>(index * 37 + (index >> 8) + 101);
        for (auto* guard : guards)
            if (guard != nullptr)
                seed(guard, page);
        std::vector<std::byte> wanted(target, target + size);
        for (std::uint64_t index = 0; index < done; ++index) {
            const auto at = moved(to, index) - data_base;
            std::memcpy(wanted.data() + at, source + (moved(from, index) - source_base), element);
        }

        auto cpu = state_of(machine.form, to, from, count);
        const auto result = machine.run(cpu);

        expect(result.reason == ExitReason::memory_fault, label, "reason");
        const auto access = load ? MemoryAccess::read : MemoryAccess::write;
        expect(result.fault.access == access, label, "access",
            static_cast<std::uint64_t>(result.fault.access), static_cast<std::uint64_t>(access));
        /* A straddling element's address is the memory's own to report. */
        const auto skew = load ? source_skew : target_skew;
        const auto stopped = moved(load ? from : to, done);
        if (skew == 0)
            expect(result.fault.address == stopped, label, "fault address", result.fault.address,
                stopped);
        const std::uint64_t instruction = code_base + (backward ? 1 : 0);
        expect(cpu.rip == instruction, label, "RIP", cpu.rip, instruction);
        expect(((cpu.rflags & 0x400) != 0) == backward, label, "DF", cpu.rflags);
        const std::uint64_t seen = done == 0 ? 0xffffffffULL : ~0ULL;
        const std::uint64_t mask = machine.form == Form::long64 ? ~0ULL : 0xffffffffULL;
        expect((cpu.gpr(Register::rcx) & seen) == count - done, label, "RCX",
            cpu.gpr(Register::rcx), count - done);
        expect((cpu.gpr(Register::rdi) & seen) == (moved(to, done) & mask), label, "RDI",
            cpu.gpr(Register::rdi), moved(to, done) & mask);
        expect((cpu.gpr(Register::rsi) & seen) == (moved(from, done) & mask), label, "RSI",
            cpu.gpr(Register::rsi), moved(from, done) & mask);
        std::size_t differs = 0;
        while (differs < size && target[differs] == wanted[differs])
            ++differs;
        expect(differs == size, label, "memory differs at", data_base + differs);
        for (auto* guard : guards)
            if (guard != nullptr) {
                std::vector<std::byte> kept(page);
                seed(kept.data(), page);
                expect(std::memcmp(guard, kept.data(), page) == 0, label, "refused page kept");
            }
    }
};

void copy_faults() {
    for (const auto form : forms)
        for (const unsigned element : {1U, 2U, 4U, 8U}) {
            if (element == 8 && form == Form::compat32)
                continue;
            for (const bool backward : {false, true})
                for (const bool read_only : {false, true}) {
                    CopyFaults faults{form, element, backward, read_only};
                    for (const int before : {0, 1, 3, static_cast<int>(page / element + 3)}) {
                        /* Both at one element, one an element before the
                         * other, and each alone. */
                        const int pairs[][2] = {{before, before}, {before, before + 1},
                            {before + 1, before}, {before, -1}, {-1, before}};
                        for (const auto& pair : pairs) {
                            faults.check(pair[0], pair[1], 0, 0);
                            /* The refused element is the string's last. */
                            faults.check(pair[0], pair[1], 0, 0, 0);
                            if (element == 1)
                                continue;
                            faults.check(pair[0], pair[1], 1, 1, 0);
                            faults.check(pair[0], pair[1], 1, 0);
                            faults.check(pair[0], pair[1], 0, 1);
                            faults.check(pair[0], pair[1], 1, 1);
                        }
                    }
                }
        }
}

/* Compatibility mode's strings wrap at 4 GiB, within an element too, and so do
 * those under the address-size prefix between elements. */
void wraps() {
    constexpr std::uint64_t top = 1ULL << 32U;
    constexpr std::size_t half = 2 * page;
    for (const auto form : {Form::compat32, Form::long64_addr32})
        for (const unsigned element : {1U, 2U, 4U})
            for (const bool backward : {false, true})
                for (const bool copy : {false, true}) {
                    Machine machine{form, one_string(form, copy, element, backward)};
                    auto* high = machine.memory.add_region(top - half, half, false);
                    auto* low = machine.memory.add_region(0, half, false);
                    /* The two pages below 4 GiB, then the two above 0. */
                    const auto at = [](std::uint64_t address) {
                        return (address + half) & (top - 1);
                    };
                    for (const std::uint64_t count : {3U, 9U, 200U})
                        for (const std::uint64_t skew : {0U, element - 1})
                            /* The destination, the source, or both, overlapping one way and
                             * the other. */
                            for (const unsigned wrapping : {1U, 2U, 3U, 4U}) {
                                if ((!copy && wrapping != 1) ||
                                    (skew != 0 && form != Form::compat32))
                                    continue;
                                const std::uint64_t across = backward
                                    ? (2 * element + skew) & (top - 1)
                                    : top - 3 * element + skew;
                                const std::uint64_t plain = 0x1000 + skew;
                                const auto to = wrapping != 2 ? across : plain;
                                const std::uint64_t ahead = backward ? 64 : -64;
                                const auto from = !copy ? 0
                                    : wrapping == 1     ? plain + 0x400
                                    : wrapping == 2     ? across
                                    : wrapping == 3     ? (across + ahead) & (top - 1)
                                                        : (across - ahead) & (top - 1);
                                std::vector<std::byte> wanted(2 * half);
                                seed(wanted.data(), wanted.size());
                                std::memcpy(high, wanted.data(), half);
                                std::memcpy(low, wanted.data() + half, half);
                                for (std::uint64_t index = 0; index < count; ++index) {
                                    const auto step =
                                        backward ? -(index * element) : index * element;
                                    std::byte value[4];
                                    if (copy)
                                        for (unsigned byte = 0; byte < element; ++byte)
                                            value[byte] = wanted[at(from + step + byte)];
                                    else
                                        std::memcpy(value, &pattern, element);
                                    for (unsigned byte = 0; byte < element; ++byte)
                                        wanted[at(to + step + byte)] = value[byte];
                                }
                                const std::string label = std::string{name_of(form)} +
                                    (copy ? ", rep movs" : ", rep stos") + std::to_string(element) +
                                    (backward ? " downwards" : "") + " across 4 GiB, count " +
                                    std::to_string(count) + " skew " + std::to_string(skew) +
                                    " operands " + std::to_string(wrapping);
                                auto cpu = state_of(form, to, from, count);
                                const auto result = machine.run(cpu);
                                expect(result.reason == ExitReason::system_call, label, "reason");
                                const std::uint64_t moved =
                                    backward ? -(count * element) : count * element;
                                expect(cpu.gpr(Register::rcx) == 0, label, "RCX",
                                    cpu.gpr(Register::rcx), 0);
                                expect(cpu.gpr(Register::rdi) == ((to + moved) & (top - 1)), label,
                                    "RDI", cpu.gpr(Register::rdi), (to + moved) & (top - 1));
                                if (copy)
                                    expect(cpu.gpr(Register::rsi) == ((from + moved) & (top - 1)),
                                        label, "RSI", cpu.gpr(Register::rsi),
                                        (from + moved) & (top - 1));
                                expect(std::memcmp(high, wanted.data(), half) == 0 &&
                                        std::memcmp(low, wanted.data() + half, half) == 0,
                                    label, "memory differs");
                            }
                }
}

/* A count of zero stores nothing and faults on nothing. */
void empty_fill_of_nothing() {
    for (const auto form : forms)
        for (const unsigned element : {2U, 4U}) {
            Machine machine{form, one_string(form, false, element, false)};
            auto cpu = state_of(form, data_base, 0, 0);
            const auto result = machine.run(cpu);
            const std::string label =
                std::string{name_of(form)} + ", empty rep stos" + std::to_string(element);
            expect(result.reason == ExitReason::system_call, label, "reason");
            expect((cpu.gpr(Register::rdi) & 0xffffffffULL) == data_base, label, "RDI",
                cpu.gpr(Register::rdi), data_base);
        }
}

void put(std::vector<std::uint8_t>& program, std::initializer_list<std::uint8_t> bytes) {
    program.insert(program.end(), bytes);
}

void put32(std::vector<std::uint8_t>& program, std::uint32_t value) {
    for (unsigned byte = 0; byte < 4; ++byte)
        program.push_back(static_cast<std::uint8_t>(value >> (8 * byte)));
}

/* MOV of `value` to RAX, or to EAX in compatibility mode. */
void load_value(std::vector<std::uint8_t>& program, Form form, std::uint8_t value) {
    if (form != Form::compat32) {
        put(program, {0x48, 0xb8});
        program.insert(program.end(), 8, value);
    } else {
        program.push_back(0xb8);
        program.insert(program.end(), 4, value);
    }
}

/* Calls a function, fills or copies over the immediate it returns and calls it
 * again. */
void store_over_a_translated_function(Form form, bool copy, unsigned element, bool backward) {
    const unsigned immediate = form == Form::compat32 ? 4 : 8;
    const unsigned offset = form == Form::compat32 ? 1 : 2;
    std::vector<std::uint8_t> program;
    put(program, {0xbe});
    put32(program, function_base);
    put(program, {0xff, 0xd6}); /* call *%rsi */
    if (form == Form::compat32)
        put(program, {0x89, 0xc3}); /* mov %eax, %ebx */
    else
        put(program, {0x48, 0x89, 0xc3}); /* mov %rax, %rbx */
    put(program, {0xbf});
    put32(program, function_base + offset + (backward ? immediate - element : 0));
    load_value(program, form, 0x22);
    if (copy) {
        put(program, {0xbe});
        put32(program, data_base + (backward ? immediate - element : 0));
    }
    put(program, {0xb9});
    put32(program, immediate / element);
    string_instruction(program, form, copy, element, backward);
    put(program, {0xbe});
    put32(program, function_base);
    put(program, {0xff, 0xd6});
    end_program(program);

    Machine machine{form, program};
    auto* function = machine.memory.add_region(function_base, page, true, true);
    machine.memory.add_region(stack_base, page, false);
    std::memset(machine.memory.add_region(data_base, page, false), 0x22, immediate);
    std::vector<std::uint8_t> body;
    load_value(body, form, 0x11);
    body.push_back(0xc3);
    std::memcpy(function, body.data(), body.size());

    auto cpu = state_of(form, 0, 0, 0);
    const auto result = machine.run(cpu);
    const std::string label = std::string{name_of(form)} + (copy ? ", rep movs" : ", rep stos") +
        std::to_string(element) + (backward ? " downwards" : "") + " over a translated function";
    expect(result.reason == ExitReason::system_call, label, "reason");
    const std::uint64_t old_value = form == Form::compat32 ? 0x11111111 : 0x1111111111111111;
    const std::uint64_t new_value = form == Form::compat32 ? 0x22222222 : 0x2222222222222222;
    expect(cpu.gpr(Register::rbx) == old_value, label, "before", cpu.gpr(Register::rbx), old_value);
    expect(cpu.gpr(Register::rax) == new_value, label, "after", cpu.gpr(Register::rax), new_value);
}

/* Fills or copies NOPs over the HLTs that follow it, in the unit that is
 * running. */
void store_over_the_running_unit(Form form, bool copy, unsigned element) {
    const unsigned halts = form == Form::compat32 ? 4 : 8;
    std::vector<std::uint8_t> program;
    load_value(program, form, 0x90);
    put(program, {0xb9});
    put32(program, halts / element);
    put(program, {0xbf});
    const auto target_at = program.size();
    put32(program, 0);
    if (copy) {
        put(program, {0xbe});
        put32(program, data_base);
    }
    string_instruction(program, form, copy, element, false);
    const std::uint32_t target = static_cast<std::uint32_t>(code_base + program.size());
    std::memcpy(program.data() + target_at, &target, sizeof target);
    program.insert(program.end(), halts, 0xf4);
    end_program(program);

    Machine machine{form, program, true};
    std::memset(machine.memory.add_region(data_base, page, false), 0x90, halts);
    auto cpu = state_of(form, 0, 0, 0);
    const auto result = machine.run(cpu);
    const std::string label = std::string{name_of(form)} + (copy ? ", rep movs" : ", rep stos") +
        std::to_string(element) + " over the running unit";
    expect(result.reason == ExitReason::system_call, label, "reason");
    expect(cpu.gpr(Register::rcx) == 0, label, "RCX", cpu.gpr(Register::rcx), 0);
}

void stores_over_code() {
    for (const auto form : forms)
        for (const unsigned element : {1U, 2U, 4U, 8U}) {
            if (element == 8 && form == Form::compat32)
                continue;
            for (const bool copy : {false, true}) {
                store_over_a_translated_function(form, copy, element, false);
                store_over_a_translated_function(form, copy, element, true);
                store_over_the_running_unit(form, copy, element);
            }
        }
}

/* What another vCPU sees of the elements: this thread runs strings while a
 * second reads the destination or writes the source, each element in one
 * access. Every element of these strings is naturally aligned, or straddles a
 * page while the operand it is checked against is aligned, and the two values
 * differ in every byte, so an element with bytes of both was torn. */
constexpr std::uint64_t first_value = 0x1111111111111111;
constexpr std::uint64_t second_value = 0x2222222222222222;

std::uint64_t load_whole(const std::byte* at, unsigned element) {
    switch (element) {
    case 2:
        return __atomic_load_n(reinterpret_cast<const std::uint16_t*>(at), __ATOMIC_RELAXED);
    case 4:
        return __atomic_load_n(reinterpret_cast<const std::uint32_t*>(at), __ATOMIC_RELAXED);
    default:
        return __atomic_load_n(reinterpret_cast<const std::uint64_t*>(at), __ATOMIC_RELAXED);
    }
}

void store_whole(std::byte* at, unsigned element, std::uint64_t value) {
    switch (element) {
    case 2:
        __atomic_store_n(reinterpret_cast<std::uint16_t*>(at), static_cast<std::uint16_t>(value),
            __ATOMIC_RELAXED);
        break;
    case 4:
        __atomic_store_n(reinterpret_cast<std::uint32_t*>(at), static_cast<std::uint32_t>(value),
            __ATOMIC_RELAXED);
        break;
    default:
        __atomic_store_n(reinterpret_cast<std::uint64_t*>(at), value, __ATOMIC_RELAXED);
    }
}

/* Runs `program` while `other` repeats on a second thread, until that thread
 * has passed often enough while the program ran, or ten times. */
template <typename Pass>
void run_beside(
    Machine& machine, const std::string& label, x86_64::CpuState& cpu, const Pass& other) {
    std::atomic<bool> done{false};
    std::atomic<std::uint64_t> passes{0};
    std::thread thread{[&] {
        while (!done.load(std::memory_order_relaxed)) {
            other();
            passes.fetch_add(1, std::memory_order_relaxed);
        }
    }};
    while (passes.load(std::memory_order_relaxed) == 0)
        std::this_thread::yield();
    std::uint64_t beside = 0;
    for (unsigned round = 0; round < 10 && beside < 2000; ++round) {
        const auto before = passes.load(std::memory_order_relaxed);
        cpu = state_of(machine.form, 0, 0, 0);
        expect(machine.run(cpu).reason == ExitReason::system_call, label, "reason");
        beside += passes.load(std::memory_order_relaxed) - before;
    }
    done = true;
    thread.join();
}

/* The loop around a program's strings, `rounds` times. */
struct Loop {
    std::vector<std::uint8_t> program;
    std::size_t top;

    Loop() {
        put(program, {0xbb});
        put32(program, 20000);
        put(program, {0x31, 0xed}); /* xor %ebp, %ebp */
        top = program.size();
    }

    void string(Form form, bool copy, unsigned element, bool backward, std::uint64_t destination,
        std::uint64_t source, std::uint32_t count) {
        put(program, {0xbf});
        put32(program, destination);
        if (copy) {
            put(program, {0xbe});
            put32(program, source);
        }
        put(program, {0xb9});
        put32(program, count);
        string_instruction(program, form, copy, element, backward);
    }

    void end() {
        put(program, {0xff, 0xcb, 0x0f, 0x85}); /* dec %ebx; jnz */
        put32(program, static_cast<std::uint32_t>(top - (program.size() + 4)));
        end_program(program);
    }
};

/* The destination of a fill or a copy that alternates the two values, read by
 * the other thread. A source that straddles a page reaches the destination
 * through the other path. */
void stores_beside(Form form, bool copy, unsigned element, bool backward, std::uint32_t count,
    std::uint64_t offset, bool straddling_source) {
    const std::uint64_t span = (count - 1) * element;
    const std::uint64_t destination = data_base + 0x100 + offset + (backward ? span : 0);
    const std::uint64_t sources[] = {
        straddling_source ? source_base + page - element / 2 : source_base + 0x100,
        straddling_source ? source_base + 2 * page - element / 2 : source_base + 0x900};
    Loop loop;
    for (unsigned turn = 0; turn < 2; ++turn) {
        if (!copy)
            load_value(loop.program, form, turn == 0 ? 0x11 : 0x22);
        loop.string(form, copy, element, backward, destination,
            sources[turn] + (backward ? span : 0), count);
    }
    loop.end();
    Machine machine{form, loop.program};
    auto* data = machine.memory.add_region(data_base, page, false);
    auto* source = machine.memory.add_region(source_base, 3 * page, false);
    std::memset(source + (sources[0] - source_base), 0x11, count * element);
    std::memset(source + (sources[1] - source_base), 0x22, count * element);
    const std::byte* elements_at = data + 0x100 + offset;
    const std::string label = std::string{name_of(form)} + (copy ? ", rep movs" : ", rep stos") +
        std::to_string(element) + (backward ? " downwards" : "") + ", count " +
        std::to_string(count) + " at " + std::to_string(offset) +
        (straddling_source ? " from a straddling element" : "") + " beside a reader";
    const std::uint64_t mask = element == 8 ? ~0ULL : (1ULL << (8 * element)) - 1;
    std::atomic<std::uint64_t> torn{0};
    x86_64::CpuState cpu;
    run_beside(machine, label, cpu, [&] {
        for (std::uint32_t index = 0; index < count; ++index) {
            const auto seen = load_whole(elements_at + index * element, element);
            if (seen != 0 && seen != (first_value & mask) && seen != (second_value & mask))
                torn.fetch_add(1, std::memory_order_relaxed);
        }
    });
    expect(torn == 0, label, "torn stores", torn, 0);
}

/* A copy from a source that the other thread keeps rewriting: the program
 * looks at the last elements it copied. A destination that straddles a page
 * takes its source through the other path. */
void loads_beside(Form form, unsigned element, bool backward, std::uint32_t count,
    std::uint64_t offset, bool straddling_destination) {
    const std::uint64_t span = (count - 1) * element;
    const std::uint64_t source = source_base + 0x100 + offset;
    const std::uint64_t destination =
        straddling_destination ? data_base + page - element / 2 : data_base + 0x100 + offset;
    Loop loop;
    loop.string(form, true, element, backward, destination + (backward ? span : 0),
        source + (backward ? span : 0), count);
    /* The last three in the string's order. */
    for (std::uint32_t last = 0; last < std::min(count, 3U); ++last) {
        const std::uint32_t index = backward ? last : count - 1 - last;
        put(loop.program, {0xbf});
        put32(loop.program, destination + index * element);
        /* The element, the same rotated by a byte, and their difference. */
        if (element == 2)
            put(loop.program,
                {0x0f, 0xb7, 0x07, 0x89, 0xc2, 0x66, 0xc1, 0xc2, 0x08, 0x31, 0xc2, 0x09, 0xd5});
        else if (element == 4)
            put(loop.program, {0x8b, 0x07, 0x89, 0xc2, 0xc1, 0xc2, 0x08, 0x31, 0xc2, 0x09, 0xd5});
        else
            put(loop.program,
                {0x48, 0x8b, 0x07, 0x48, 0x89, 0xc2, 0x48, 0xc1, 0xc2, 0x08, 0x48, 0x31, 0xc2, 0x48,
                    0x09, 0xd5});
    }
    loop.end();
    Machine machine{form, loop.program};
    machine.memory.add_region(data_base, 2 * page, false);
    auto* written = machine.memory.add_region(source_base, page, false) + 0x100 + offset;
    std::memset(written, 0x11, count * element);
    const std::string label = std::string{name_of(form)} + ", rep movs" + std::to_string(element) +
        (backward ? " downwards" : "") + ", count " + std::to_string(count) + " at " +
        std::to_string(offset) + (straddling_destination ? " into a straddling element" : "") +
        " beside a writer";
    x86_64::CpuState cpu;
    run_beside(machine, label, cpu, [&] {
        for (const auto value : {first_value, second_value})
            for (std::uint32_t index = 0; index < count; ++index)
                store_whole(written + index * element, element, value);
    });
    expect(cpu.gpr(Register::rbp) == 0, label, "torn loads", cpu.gpr(Register::rbp), 0);
}

/* A destination one element behind its source, downwards: every element is the
 * first one read, the number of the round, which the program stores there
 * first. Where the space orders stores the string still stores from the top
 * down, so a reader that finds a round's number in the lowest element finds
 * that round or a later one in the highest. */
void stores_in_order(Form form, unsigned element, std::uint32_t count) {
    const std::uint32_t span = (count - 1) * element;
    const std::uint32_t lowest = data_base + 0x100;
    const std::uint32_t highest = lowest + span;
    Loop loop;
    /* The rounds count down in %ebx, from a number every element size holds. */
    constexpr std::uint32_t rounds = 60000;
    std::memcpy(loop.program.data() + 1, &rounds, sizeof(rounds));
    put(loop.program, {0xbf});
    put32(loop.program, highest + element);
    if (element == 2)
        put(loop.program, {0x66, 0x89, 0x1f});
    else if (element == 4)
        put(loop.program, {0x89, 0x1f});
    else
        put(loop.program, {0x48, 0x89, 0x1f});
    loop.string(form, true, element, true, highest, highest + element, count);
    loop.end();
    Machine machine{form, loop.program};
    machine.orders_stores = true;
    const std::byte* data = machine.memory.add_region(data_base, page, false);
    const std::string label = std::string{name_of(form)} + ", rep movs" + std::to_string(element) +
        " downwards, one element behind, beside a reader";
    std::atomic<bool> done{false};
    std::atomic<std::uint64_t> passes{0};
    std::atomic<std::uint64_t> overtaken{0};
    std::thread reader{[&] {
        while (!done.load(std::memory_order_relaxed)) {
            const auto low = load_whole(data + (lowest - data_base), element);
            std::atomic_thread_fence(std::memory_order_acquire);
            const auto high = load_whole(data + (highest - data_base), element);
            if (low != 0 && (high == 0 || high > low))
                overtaken.fetch_add(1, std::memory_order_relaxed);
            passes.fetch_add(1, std::memory_order_relaxed);
        }
    }};
    while (passes.load(std::memory_order_relaxed) == 0)
        std::this_thread::yield();
    auto cpu = state_of(form, 0, 0, 0);
    expect(machine.run(cpu).reason == ExitReason::system_call, label, "reason");
    done = true;
    reader.join();
    /* No barrier parts the elements, so the host may show one out of turn now
     * and then; a string stored from the bottom shows it a hundred times at
     * the least. */
    constexpr std::uint64_t host_reordering = 32;
    expect(overtaken <= host_reordering, label, "the lowest element before the highest", overtaken,
        host_reordering);
}

/* Counts and starts whose bytes end, or begin, short of what the host moves at
 * a time, and past it. */
void two_threads() {
    for (const auto form : {Form::long64, Form::compat32})
        for (const unsigned element : {2U, 4U, 8U}) {
            if (element == 8 && form == Form::compat32)
                continue;
            for (const bool backward : {false, true}) {
                for (const std::uint32_t count : {1U, 3U, 19U, 37U})
                    for (const std::uint64_t offset : {std::uint64_t{0}, std::uint64_t{element}}) {
                        stores_beside(form, false, element, backward, count, offset, false);
                        stores_beside(form, true, element, backward, count, offset, false);
                        loads_beside(form, element, backward, count, offset, false);
                    }
                stores_beside(form, true, element, backward, 1, 0, true);
                loads_beside(form, element, backward, 1, 0, true);
            }
            stores_in_order(form, element, 2000U / element);
        }
}

} // namespace

int main() {
    if (!x86_64::jit::fex_engine_available(uml::platform::apple::probed_host_capabilities())) {
        std::puts("SKIP the x86-64 JIT cannot run on this host");
        return 0;
    }
    fills();
    copies();
    sweeps();
    wraps();
    fill_faults();
    copy_faults();
    empty_fill_of_nothing();
    stores_over_code();
    two_threads();
    std::printf("%s: %d checks, %d failed\n", failures == 0 ? "PASS" : "FAIL", cases, failures);
    return failures == 0 ? 0 : 1;
}
